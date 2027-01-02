// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/vk_gbuf_mdi.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

#include <fmt/format.h>
#include <vk_mem_alloc.h>

#include "bbport_guest_hooks.h"
#include "bbport_settings.h"
#include "render/bb_draw_bisect.h"
#include "bbgpu/shaders/gbuf_cull_comp.h"
#include "bbgpu/shaders/gbuf_hiz_build_comp.h"
#include "bbgpu/shaders/gbuf_sort_comp.h"
#include "bbgpu/shaders/gbuf_mdi_1l_frag.h"
#include "bbgpu/shaders/gbuf_mdi_1l_vert.h"
#include "bbgpu/shaders/gbuf_mdi_2l_alb_frag.h"
#include "bbgpu/shaders/gbuf_mdi_2l_alb_vert.h"
#include "bbgpu/shaders/gbuf_mdi_2l_full_frag.h"
#include "bbgpu/shaders/gbuf_mdi_2l_full_vert.h"
#include "bbgpu/shaders/gbuf_mdi_cutout_1l_frag.h"
#include "bbgpu/shaders/gbuf_mdi_depth_vert.h"
#include "bbgpu/shaders/point_light_hiz_cull_comp.h"
#include "render/pipeline_cache.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_bindless_registry.h"
#include "render/vk_frame_capture.h"
#include "render/vk_gpu_profiler.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

struct GbufCullPushConstants {
    u32 instance_count;
    u32 max_draws_per_bucket;
    u32 bisect_min_inst; // 0xFFFFFFFFu = disabled
    u32 bisect_max_inst;
    u32 phase;            // 0 = Phase 1, 1 = Phase 2 (dispatched indirectly via lockless DispX)
    u32 max_candidates;   // Phase 2 candidate buffer capacity
    u32 bisect_pin_count; // 0 = no pinned (inst_id, mesh_id) skips
};
static_assert(sizeof(GbufCullPushConstants) == 28u);

struct GbufSortPushConstants {
    u32 max_draws_per_bucket;
    u32 num_buckets;
    u32 draw_count_base;
};
static_assert(sizeof(GbufSortPushConstants) == 12u);

constexpr u64 kBisectPinsSlotBytes = static_cast<u64>(kMaxGbufMdiPinnedDraws) * 2u * sizeof(u32);
static_assert(kBisectPinsSlotBytes == 512u);

struct GbufHiZBuildPushConstants {
    u32 src_w;
    u32 src_h;
    u32 dst0_w;
    u32 dst0_h;
    u32 gen_mips;
    u32 mode; // 0 = Pass A (non-PoT conservative box-max), 1 = Pass B (PoT 2x2 max)
    u32 pad0;
    u32 pad1;
};
static_assert(sizeof(GbufHiZBuildPushConstants) == 32u);

struct alignas(16) PointLightHiZSlotGpu {
    float vp_row0[4];
    float vp_row1[4];
    float vp_row2[4];
    float vp_row3[4];
    float eye_xyz_valid[4];
    u32 dims_mips_count_gen[4];
    float spheres[64][4];
    u32 vis_lo;
    u32 vis_hi;
    u32 out_gen;
    u32 out_count;
    u32 in_gen;
    u32 pad_in[3];
    float cam_fwd[4]; // .xyz = unit world-space camera forward (+cw dir), .w = 1.0 valid
    u8 pad_tail[2048u - 0x490u];
};
static_assert(sizeof(PointLightHiZSlotGpu) == 2048u, "PointLightHiZSlotGpu is 2048 B");
static_assert(offsetof(PointLightHiZSlotGpu, spheres) == 0x060u);
static_assert(offsetof(PointLightHiZSlotGpu, vis_lo) == 0x460u);
static_assert(offsetof(PointLightHiZSlotGpu, in_gen) == 0x470u);
static_assert(offsetof(PointLightHiZSlotGpu, cam_fwd) == 0x480u);

std::mutex g_gbuf_mdi_inst_mutex;
VkGbufMdiPass* g_gbuf_mdi_active = nullptr;

} // namespace

VkGbufMdiPass::VkGbufMdiPass(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                             StaticMeshRegistry& registry_, BindlessRegistry& bindless_,
                             PipelineCache* pipeline_cache,
                             VideoCore::TextureCache* texture_cache)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, registry{registry_},
      bindless{bindless_}, pipeline_cache_{pipeline_cache}, texture_cache_{texture_cache},
      mode_{GetGbufMdiMode()},
      depth_prepass_env_enabled_{GetGbufDepthPrepassEnvEnabled()},
      depth_prepass_locked_off_{GetGbufDepthPrepassEnvLockedOff()} {
    if (depth_prepass_env_enabled_) {
        BbSettings::Get().dbg_gbuf_mdi_depth_prepass_force_off.store(false,
                                                                     std::memory_order_relaxed);
    }
    std::scoped_lock lk{g_gbuf_mdi_inst_mutex};
    g_gbuf_mdi_active = this;
}

void VkGbufMdiPass::PrewarmPipelines(bool motion_mrt) {
    if (!IsEnabled()) {
        return;
    }
    if (!EnsurePipelines()) {
        return;
    }
    if (mode_ == GbufMdiMode::Active) {
        // Sealed Bloodborne Main Scene 6-MRT G-Buffer formats (RT4 aliases B10G11R11UfloatPack32
        // on R8G8B8A8Unorm backing; depth is D32SfloatS8Uint).
        static constexpr std::array<vk::Format, 6> kMainGbufFormats = {
            vk::Format::eR8G8B8A8Unorm,
            vk::Format::eR8G8B8A8Unorm,
            vk::Format::eR8G8B8A8Srgb,
            vk::Format::eR8G8B8A8Unorm,
            vk::Format::eB10G11R11UfloatPack32,
            vk::Format::eR16G16B16A16Sfloat,
        };
        (void)EnsureGraphicsPipelines(kMainGbufFormats, vk::Format::eD32SfloatS8Uint, motion_mrt,
                                      depth_prepass_env_enabled_);
        if (BbSettings::EffectiveDynamicShadowsMode() >= 2) {
            (void)EnsurePointLightHiZResources();
        }
    }
}

VkGbufMdiPass::~VkGbufMdiPass() {
    {
        std::scoped_lock lk{g_gbuf_mdi_inst_mutex};
        if (g_gbuf_mdi_active == this) {
            g_gbuf_mdi_active = nullptr;
        }
    }
    if (stats_.frames_culled > 0u || stats_.target_misses > 0u) {
        LogSummary("shutdown");
    }
    DestroyPointLightHiZResourcesImmediate();
    DestroyHiZResourcesImmediate();
    if (bisect_pins_buf_) {
        vmaDestroyBuffer(instance.GetAllocator(), bisect_pins_buf_, bisect_pins_alloc_);
        bisect_pins_buf_ = vk::Buffer{};
        bisect_pins_alloc_ = nullptr;
        bisect_pins_mapped_ = nullptr;
    }
}

void VkGbufMdiPass::DestroyPointLightHiZResourcesImmediate() {
    pl_hiz_pipeline_.reset();
    pl_hiz_pipe_layout_.reset();
    pl_hiz_dsl_.reset();
    if (pl_hiz_ring_buf_ && pl_hiz_ring_alloc_) {
        vmaDestroyBuffer(instance.GetAllocator(), static_cast<VkBuffer>(pl_hiz_ring_buf_),
                         pl_hiz_ring_alloc_);
    }
    pl_hiz_ring_buf_ = vk::Buffer{};
    pl_hiz_ring_alloc_ = nullptr;
    pl_hiz_ring_mapped_ = nullptr;
    pl_hiz_slots_ = {};
    pl_hiz_next_slot_ = 0u;
    pl_hiz_ready_ = false;
}

bool VkGbufMdiPass::EnsurePointLightHiZResources() {
    if (pl_hiz_ready_) {
        return true;
    }
    if (pl_hiz_failed_) {
        return false;
    }
    const vk::Device dev = instance.GetDevice();
    if (!dev || !instance.GetAllocator()) {
        pl_hiz_failed_ = true;
        return false;
    }

    const std::array<vk::DescriptorSetLayoutBinding, 2> bindings{{
        {
            .binding = 0u,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .descriptorCount = 1u,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        },
        {
            .binding = 1u,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .descriptorCount = 1u,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        },
    }};
    {
        auto [res, dsl] = dev.createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo{
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        });
        if (res != vk::Result::eSuccess) {
            pl_hiz_failed_ = true;
            return false;
        }
        pl_hiz_dsl_ = std::move(dsl);
    }
    {
        const vk::DescriptorSetLayout set0 = *pl_hiz_dsl_;
        auto [res, pl] = dev.createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1u,
            .pSetLayouts = &set0,
            .pushConstantRangeCount = 0u,
            .pPushConstantRanges = nullptr,
        });
        if (res != vk::Result::eSuccess) {
            DestroyPointLightHiZResourcesImmediate();
            pl_hiz_failed_ = true;
            return false;
        }
        pl_hiz_pipe_layout_ = std::move(pl);
    }
    {
        const vk::ShaderModule cs_mod = CompileSPV(POINT_LIGHT_HIZ_CULL_COMP, dev);
        if (!cs_mod) {
            DestroyPointLightHiZResourcesImmediate();
            pl_hiz_failed_ = true;
            return false;
        }
        const vk::PipelineCache vk_cache =
            pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};
        auto [res, pipe] = dev.createComputePipelineUnique(
            vk_cache, vk::ComputePipelineCreateInfo{
                          .stage =
                              {
                                  .stage = vk::ShaderStageFlagBits::eCompute,
                                  .module = cs_mod,
                                  .pName = "main",
                              },
                          .layout = *pl_hiz_pipe_layout_,
                      });
        dev.destroyShaderModule(cs_mod);
        if (res != vk::Result::eSuccess) {
            DestroyPointLightHiZResourcesImmediate();
            pl_hiz_failed_ = true;
            return false;
        }
        pl_hiz_pipeline_ = std::move(pipe);
        if (pipeline_cache_) {
            pipeline_cache_->NoteExternalPipelineCompiled();
        }
        Vulkan::SetObjectName(dev, *pl_hiz_pipeline_, "DynShadowPointLightHiZCullPipeline");
    }

    const VkBufferCreateInfo buf_ci{
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = sizeof(PointLightHiZSlotGpu) * kPointLightHiZRingSlots,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
    };
    const VmaAllocationCreateInfo alloc_ci{
        .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
        .usage = VMA_MEMORY_USAGE_AUTO,
        .requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
    };
    VkBuffer raw_buf{};
    VmaAllocationInfo alloc_info{};
    if (vmaCreateBuffer(instance.GetAllocator(), &buf_ci, &alloc_ci, &raw_buf, &pl_hiz_ring_alloc_,
                        &alloc_info) != VK_SUCCESS ||
        !alloc_info.pMappedData) {
        DestroyPointLightHiZResourcesImmediate();
        pl_hiz_failed_ = true;
        return false;
    }
    pl_hiz_ring_buf_ = vk::Buffer{raw_buf};
    pl_hiz_ring_mapped_ = static_cast<u8*>(alloc_info.pMappedData);
    std::memset(pl_hiz_ring_mapped_, 0, sizeof(PointLightHiZSlotGpu) * kPointLightHiZRingSlots);
    Vulkan::SetObjectName(dev, pl_hiz_ring_buf_, "DynShadowPointLightHiZRing");
    pl_hiz_ready_ = true;
    return true;
}

void VkGbufMdiPass::PollPointLightHiZReadbacks() {
    if (!pl_hiz_ready_ || !pl_hiz_ring_mapped_) {
        return;
    }
    int best_idx = -1;
    u64 best_gen = 0ull;
    u64 best_vis_mask = ~0ull;
    u32 best_count = 0u;
    for (u32 i = 0u; i < kPointLightHiZRingSlots; ++i) {
        auto& slot = pl_hiz_slots_[i];
        if (!slot.in_flight) {
            continue;
        }
        if (slot.submit_tick != 0ull && !scheduler.IsFree(slot.submit_tick)) {
            continue;
        }
        slot.in_flight = false;
        slot.submit_tick = 0ull;
        const auto* gpu_slot = reinterpret_cast<const PointLightHiZSlotGpu*>(
            pl_hiz_ring_mapped_ + static_cast<size_t>(i) * sizeof(PointLightHiZSlotGpu));
        const u32 out_gen = gpu_slot->out_gen;
        const u32 out_count = gpu_slot->out_count;
        if (slot.count > 0u && slot.count <= 64u &&
            out_gen == static_cast<u32>(slot.query_gen) && out_count == slot.count) {
            if (slot.query_gen > best_gen) {
                best_gen = slot.query_gen;
                best_idx = static_cast<int>(i);
                best_vis_mask =
                    static_cast<u64>(gpu_slot->vis_lo) | (static_cast<u64>(gpu_slot->vis_hi) << 32);
                best_count = slot.count;
            }
        }
    }
    if (best_idx >= 0 && best_gen > pl_hiz_last_published_gen_) {
        pl_hiz_last_published_gen_ = best_gen;
        const auto& best_slot = pl_hiz_slots_[static_cast<size_t>(best_idx)];
        BbGuestHooks::DynShadowHizResult res{};
        res.query_gen = best_gen;
        res.vis_mask = best_vis_mask;
        res.count = best_count;
        res.slot_ids = best_slot.slot_ids;
        BbGuestHooks::PublishDynShadowHizResult(res);

        // Cache completed GPU result for zero-dispatch reuse on stationary Hi-Z frames.
        pl_hiz_cache_.valid = true;
        pl_hiz_cache_.hiz_build_gen = best_slot.hiz_build_gen;
        pl_hiz_cache_.count = best_count;
        pl_hiz_cache_.vis_mask = best_vis_mask;
        pl_hiz_cache_.slot_ids = best_slot.slot_ids;
        pl_hiz_cache_.spheres = best_slot.spheres;
    }
}

void VkGbufMdiPass::RecordPointLightHiZCull(const GbufMdiFrameSubmit& frame,
                                            const std::array<float, 3>& cur_eye,
                                            bool hiz_rebuilt_this_frame) {
    PollPointLightHiZReadbacks();
    if (!hiz_pyramid_in_read_layout_ || !hiz_full_view_ || hiz_dims_.mip0_w == 0u ||
        hiz_dims_.mip0_h == 0u || hiz_dims_.mip_count == 0u) {
        return;
    }
    BbGuestHooks::DynShadowHizQueryBatch query{};
    if (!BbGuestHooks::ConsumeDynShadowHizQuery(query) || query.count == 0u) {
        return;
    }
    const u32 count = std::min<u32>(query.count, 64u);

    // W4-3 Stationary Point-Light Hi-Z Cache: when the camera & static Hi-Z pyramid did not change
    // AND every queried light `{slot_id, sphere_xyz_r}` matches within 1 mm, re-publish the exact
    // cached GPU visibility mask on CPU 3 (0 compute dispatch, 0 mid-GBuf eHost/eCompute barriers!).
    if (!hiz_rebuilt_this_frame && pl_hiz_cache_.valid &&
        pl_hiz_cache_.hiz_build_gen == hiz_build_gen_ && pl_hiz_cache_.count == count) {
        bool same_lights = true;
        for (u32 i = 0u; i < count; ++i) {
            if (query.slot_ids[i] != pl_hiz_cache_.slot_ids[i]) {
                same_lights = false;
                break;
            }
            const float* a = query.spheres.data() + static_cast<size_t>(i) * 4u;
            const auto& b = pl_hiz_cache_.spheres[i];
            if (std::fabs(a[0] - b[0]) > 1.0e-3f || std::fabs(a[1] - b[1]) > 1.0e-3f ||
                std::fabs(a[2] - b[2]) > 1.0e-3f || std::fabs(a[3] - b[3]) > 1.0e-3f) {
                same_lights = false;
                break;
            }
        }
        if (same_lights) {
            ++pl_hiz_cache_hits_;
            if (query.query_gen > pl_hiz_last_published_gen_) {
                pl_hiz_last_published_gen_ = query.query_gen;
                BbGuestHooks::DynShadowHizResult res{};
                res.query_gen = query.query_gen;
                res.vis_mask = pl_hiz_cache_.vis_mask;
                res.count = count;
                res.slot_ids = query.slot_ids;
                BbGuestHooks::PublishDynShadowHizResult(res);
            }
            return;
        }
    }

    if (!EnsurePointLightHiZResources()) {
        return;
    }
    u32 chosen = kPointLightHiZRingSlots;
    for (u32 step = 0u; step < kPointLightHiZRingSlots; ++step) {
        const u32 idx = (pl_hiz_next_slot_ + step) % kPointLightHiZRingSlots;
        if (!pl_hiz_slots_[idx].in_flight) {
            chosen = idx;
            break;
        }
    }
    if (chosen >= kPointLightHiZRingSlots) {
        return; // All 8 ring slots still in-flight -> skip cleanly without ever stalling CPU 3.
    }

    const vk::DeviceSize slot_offset =
        static_cast<vk::DeviceSize>(chosen) * sizeof(PointLightHiZSlotGpu);
    auto* gpu_slot = reinterpret_cast<PointLightHiZSlotGpu*>(pl_hiz_ring_mapped_ + slot_offset);
    std::memcpy(gpu_slot->vp_row0, frame.vp_row0, 16u);
    std::memcpy(gpu_slot->vp_row1, frame.vp_row1, 16u);
    std::memcpy(gpu_slot->vp_row2, frame.vp_row2, 16u);
    std::memcpy(gpu_slot->vp_row3, frame.vp_row3, 16u);
    gpu_slot->eye_xyz_valid[0] = cur_eye[0];
    gpu_slot->eye_xyz_valid[1] = cur_eye[1];
    gpu_slot->eye_xyz_valid[2] = cur_eye[2];
    gpu_slot->eye_xyz_valid[3] = 1.0f;
    gpu_slot->dims_mips_count_gen[0] = hiz_dims_.mip0_w;
    gpu_slot->dims_mips_count_gen[1] = hiz_dims_.mip0_h;
    gpu_slot->dims_mips_count_gen[2] = hiz_dims_.mip_count - 1u;
    gpu_slot->dims_mips_count_gen[3] = count;
    std::memcpy(gpu_slot->spheres, query.spheres.data(), static_cast<size_t>(count) * 16u);
    gpu_slot->vis_lo = 0u;
    gpu_slot->vis_hi = 0u;
    gpu_slot->out_gen = 0u;
    gpu_slot->out_count = 0u;
    gpu_slot->in_gen = static_cast<u32>(query.query_gen);
    const float fx = frame.vp_row3[0];
    const float fy = frame.vp_row3[1];
    const float fz = frame.vp_row3[2];
    const float flen = std::sqrt(fx * fx + fy * fy + fz * fz);
    if (std::isfinite(flen) && flen > 1.0e-4f) {
        const float inv_f = 1.0f / flen;
        gpu_slot->cam_fwd[0] = fx * inv_f;
        gpu_slot->cam_fwd[1] = fy * inv_f;
        gpu_slot->cam_fwd[2] = fz * inv_f;
        gpu_slot->cam_fwd[3] = 1.0f;
    } else {
        gpu_slot->cam_fwd[0] = 0.0f;
        gpu_slot->cam_fwd[1] = 0.0f;
        gpu_slot->cam_fwd[2] = 0.0f;
        gpu_slot->cam_fwd[3] = 0.0f;
    }

    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(0x9A720B06ULL,
                   [] { return std::string{"DynShadow:HiZPointCull [VULKAN-NATIVE]"}; });
    }

    const vk::Pipeline pl_pipe = *pl_hiz_pipeline_;
    const vk::PipelineLayout pl_layout = *pl_hiz_pipe_layout_;
    const vk::ImageView hiz_view = hiz_full_view_;
    const vk::Buffer ring_buf = pl_hiz_ring_buf_;

    scheduler.RecordCrumb({.name = "GbufMdi:PointLightHiZ"}, [=](vk::CommandBuffer cmdbuf) {
        const vk::MemoryBarrier2 host_to_cs{
            .srcStageMask = vk::PipelineStageFlagBits2::eHost,
            .srcAccessMask = vk::AccessFlagBits2::eHostWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                             vk::AccessFlagBits2::eShaderStorageWrite,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &host_to_cs,
        });

        const vk::DescriptorImageInfo hiz_info{
            VK_NULL_HANDLE, hiz_view, vk::ImageLayout::eShaderReadOnlyOptimal};
        const vk::DescriptorBufferInfo buf_info{
            ring_buf, slot_offset, sizeof(PointLightHiZSlotGpu)};
        const std::array<vk::WriteDescriptorSet, 2> writes{{
            {
                .dstBinding = 0u,
                .descriptorCount = 1u,
                .descriptorType = vk::DescriptorType::eSampledImage,
                .pImageInfo = &hiz_info,
            },
            {
                .dstBinding = 1u,
                .descriptorCount = 1u,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .pBufferInfo = &buf_info,
            },
        }};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pl_pipe);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, pl_layout, 0u, writes);
        cmdbuf.dispatch(1u, 1u, 1u);

        const vk::MemoryBarrier2 cs_to_host{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &cs_to_host,
        });
    });

    auto& slot = pl_hiz_slots_[chosen];
    slot.in_flight = true;
    slot.submit_tick = scheduler.CurrentTick();
    slot.query_gen = query.query_gen;
    slot.hiz_build_gen = hiz_build_gen_;
    slot.count = count;
    slot.slot_ids = query.slot_ids;
    std::memcpy(slot.spheres.data(), query.spheres.data(), static_cast<size_t>(count) * 16u);
    pl_hiz_next_slot_ = (chosen + 1u) % kPointLightHiZRingSlots;
}

void VkGbufMdiPass::DestroyHiZResourcesImmediate() {
    const vk::Device dev = instance.GetDevice();
    if (dev) {
        if (hiz_full_view_) {
            dev.destroyImageView(hiz_full_view_);
            hiz_full_view_ = vk::ImageView{};
        }
        for (vk::ImageView& v : hiz_mip_views_) {
            if (v) {
                dev.destroyImageView(v);
                v = vk::ImageView{};
            }
        }
    }
    hiz_dummy_view_.reset();
    hiz_pyramid_.Destroy();
    hiz_dummy_image_.Destroy();
    hiz_dims_ = {};
    hiz_pyramid_in_read_layout_ = false;
    hiz_dummy_initialized_ = false;
    prev_hiz_valid_ = false;
}

GbufMdiGlobalTelemetry VkGbufMdiPass::SnapshotTelemetryGlobal() noexcept {
    GbufMdiGlobalTelemetry out{};
    std::scoped_lock lk{g_gbuf_mdi_inst_mutex};
    if (!g_gbuf_mdi_active) {
        out.mode = GetGbufMdiMode();
        return out;
    }
    auto* self = g_gbuf_mdi_active;
    out.mode = self->mode_;
    out.available = self->IsEnabled();
    out.pass = self->stats_;
    out.rb = self->registry.SnapshotGbufCullReadbackStats();
    out.skip = StaticMeshRegistry::SnapshotGbufLegacySkipStatsGlobal();
    out.lset = self->last_lset_audit_;
    out.dup_entities_evicted = self->registry.DupEntitiesEvicted();
    return out;
}

bool VkGbufMdiPass::EnsurePipelines() {
    if (pipelines_ready_) {
        return true;
    }
    if (!IsEnabled()) {
        return false;
    }
    if (!bindless.IsAvailable()) {
        if (!bindless_warned_) {
            bindless_warned_ = true;
            std::fprintf(stderr,
                         "[VkGbufMdiPass] Disabled: Set 2 BindlessRegistry is unavailable "
                         "(check BB_GPU_BINDLESS and Vulkan 1.2 descriptor indexing)\n");
            std::fflush(stderr);
        }
        return false;
    }

    const vk::Device dev = instance.GetDevice();

    // 1. Compute culling pipeline (`gbuf_cull.comp`): Set 0 push descriptors
    //    (10 SSBOs [0..9] + 1 sampled Hi-Z texture [10] + EntityLod [11] + BisectPins [12] + SortPairs [13] + 28 B PC).
    std::array<vk::DescriptorSetLayoutBinding, 14> cull_bindings{};
    for (u32 i = 0; i < 10u; ++i) {
        cull_bindings[i] = {
            .binding = i,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .descriptorCount = 1u,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        };
    }
    cull_bindings[10] = {
        .binding = 10u,
        .descriptorType = vk::DescriptorType::eSampledImage,
        .descriptorCount = 1u,
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
    };
    cull_bindings[11] = {
        .binding = 11u,
        .descriptorType = vk::DescriptorType::eStorageBuffer,
        .descriptorCount = 1u,
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
    };
    cull_bindings[12] = {
        .binding = 12u,
        .descriptorType = vk::DescriptorType::eStorageBuffer,
        .descriptorCount = 1u,
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
    };
    cull_bindings[13] = {
        .binding = 13u,
        .descriptorType = vk::DescriptorType::eStorageBuffer,
        .descriptorCount = 1u,
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
    };
    if (!bisect_pins_buf_) {
        const VkBufferCreateInfo pin_ci{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = kBisectPinsSlotBytes * kGbufMdiCullRingSlots,
            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        const VmaAllocationCreateInfo pin_alloc_ci{
            .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                     VMA_ALLOCATION_CREATE_MAPPED_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO,
            .requiredFlags =
                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        };
        VkBuffer raw_pin_buf{};
        VmaAllocationInfo pin_ai{};
        if (vmaCreateBuffer(instance.GetAllocator(), &pin_ci, &pin_alloc_ci, &raw_pin_buf,
                            &bisect_pins_alloc_, &pin_ai) != VK_SUCCESS ||
            !pin_ai.pMappedData) {
            return false;
        }
        bisect_pins_buf_ = vk::Buffer{raw_pin_buf};
        bisect_pins_mapped_ = static_cast<u8*>(pin_ai.pMappedData);
        std::memset(bisect_pins_mapped_, 0, kBisectPinsSlotBytes * kGbufMdiCullRingSlots);
    }
    {
        auto [res, dsl] = dev.createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo{
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(cull_bindings.size()),
            .pBindings = cull_bindings.data(),
        });
        if (res != vk::Result::eSuccess) {
            return false;
        }
        cull_dsl_ = std::move(dsl);
    }
    {
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0u,
            .size = sizeof(GbufCullPushConstants),
        };
        const vk::DescriptorSetLayout set0 = *cull_dsl_;
        auto [res, pl] = dev.createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1u,
            .pSetLayouts = &set0,
            .pushConstantRangeCount = 1u,
            .pPushConstantRanges = &pc_range,
        });
        if (res != vk::Result::eSuccess) {
            return false;
        }
        cull_pipe_layout_ = std::move(pl);
    }
    {
        const vk::ShaderModule cs_mod = CompileSPV(GBUF_CULL_COMP, dev);
        if (!cs_mod) {
            return false;
        }
        const vk::ComputePipelineCreateInfo ci{
            .stage =
                {
                    .stage = vk::ShaderStageFlagBits::eCompute,
                    .module = cs_mod,
                    .pName = "main",
                },
            .layout = *cull_pipe_layout_,
        };
        const vk::PipelineCache vk_cache =
            pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};
        auto [res, pipe] = dev.createComputePipelineUnique(vk_cache, ci);
        dev.destroyShaderModule(cs_mod);
        if (res != vk::Result::eSuccess) {
            return false;
        }
        cull_pipeline_ = std::move(pipe);
        if (pipeline_cache_) {
            pipeline_cache_->NoteExternalPipelineCompiled();
        }
        Vulkan::SetObjectName(dev, *cull_pipeline_, "GbufMdiCullPipeline");
    }

    // 1a-ii. Wave 5 Front-to-Back LDS Bitonic Sort + MDI Emit pipeline (`gbuf_sort.comp`).
    {
        std::array<vk::DescriptorSetLayoutBinding, 6> sort_bindings{};
        for (u32 i = 0u; i < 6u; ++i) {
            sort_bindings[i] = {
                .binding = i,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .descriptorCount = 1u,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            };
        }
        auto [rdsl, sdsl] = dev.createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo{
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(sort_bindings.size()),
            .pBindings = sort_bindings.data(),
        });
        if (rdsl != vk::Result::eSuccess) {
            return false;
        }
        sort_dsl_ = std::move(sdsl);

        const vk::PushConstantRange spc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0u,
            .size = sizeof(GbufSortPushConstants),
        };
        const vk::DescriptorSetLayout sset0 = *sort_dsl_;
        auto [rpl, spl] = dev.createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1u,
            .pSetLayouts = &sset0,
            .pushConstantRangeCount = 1u,
            .pPushConstantRanges = &spc_range,
        });
        if (rpl != vk::Result::eSuccess) {
            return false;
        }
        sort_pipe_layout_ = std::move(spl);

        const vk::ShaderModule smod = CompileSPV(GBUF_SORT_COMP, dev);
        if (!smod) {
            return false;
        }
        const vk::PipelineCache vk_cache =
            pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};
        auto [rpipe, spipe] = dev.createComputePipelineUnique(
            vk_cache, vk::ComputePipelineCreateInfo{
                          .stage =
                              {
                                  .stage = vk::ShaderStageFlagBits::eCompute,
                                  .module = smod,
                                  .pName = "main",
                              },
                          .layout = *sort_pipe_layout_,
                      });
        dev.destroyShaderModule(smod);
        if (rpipe != vk::Result::eSuccess) {
            return false;
        }
        sort_pipeline_ = std::move(spipe);
        if (pipeline_cache_) {
            pipeline_cache_->NoteExternalPipelineCompiled();
        }
        Vulkan::SetObjectName(dev, *sort_pipeline_, "GbufMdiSortPipeline");
    }

    // 1b. Autonomous Forward-Z Max-Z Hi-Z pyramid builder (`gbuf_hiz_build.comp`) + 1x1 dummy
    //     fallback texture (keeps `gbuf_cull.comp` binding 10 valid even when Hi-Z is disabled
    //     or on Frame 0 before the first depth pyramid exists).
    {
        const auto r32f_props =
            instance.GetPhysicalDevice().getFormatProperties(vk::Format::eR32Sfloat);
        hiz_r32f_storage_supported_ =
            bool(r32f_props.optimalTilingFeatures & vk::FormatFeatureFlagBits::eStorageImage) &&
            bool(r32f_props.optimalTilingFeatures & vk::FormatFeatureFlagBits::eSampledImage);

        auto [rsmp, hsmp] = dev.createSamplerUnique(vk::SamplerCreateInfo{
            .magFilter = vk::Filter::eNearest,
            .minFilter = vk::Filter::eNearest,
            .mipmapMode = vk::SamplerMipmapMode::eNearest,
            .addressModeU = vk::SamplerAddressMode::eClampToEdge,
            .addressModeV = vk::SamplerAddressMode::eClampToEdge,
            .addressModeW = vk::SamplerAddressMode::eClampToEdge,
            .mipLodBias = 0.0f,
            .anisotropyEnable = VK_FALSE,
            .maxAnisotropy = 1.0f,
            .compareEnable = VK_FALSE,
            .minLod = 0.0f,
            .maxLod = 0.0f,
            .unnormalizedCoordinates = VK_FALSE,
        });
        if (rsmp != vk::Result::eSuccess) {
            return false;
        }
        hiz_nearest_sampler_ = std::move(hsmp);
        Vulkan::SetObjectName(dev, *hiz_nearest_sampler_, "GbufMdiHiZNearestSampler");

        std::array<vk::DescriptorSetLayoutBinding, 7> hiz_bindings{};
        hiz_bindings[0] = {
            .binding = 0u,
            .descriptorType = vk::DescriptorType::eCombinedImageSampler,
            .descriptorCount = 1u,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        };
        for (u32 i = 1u; i < 7u; ++i) {
            hiz_bindings[i] = {
                .binding = i,
                .descriptorType = vk::DescriptorType::eStorageImage,
                .descriptorCount = 1u,
                .stageFlags = vk::ShaderStageFlagBits::eCompute,
            };
        }
        auto [rdsl, hdsl] = dev.createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo{
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(hiz_bindings.size()),
            .pBindings = hiz_bindings.data(),
        });
        if (rdsl != vk::Result::eSuccess) {
            return false;
        }
        hiz_build_dsl_ = std::move(hdsl);

        const vk::PushConstantRange hpc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0u,
            .size = sizeof(GbufHiZBuildPushConstants),
        };
        const vk::DescriptorSetLayout hset0 = *hiz_build_dsl_;
        auto [rpl, hpl] = dev.createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = 1u,
            .pSetLayouts = &hset0,
            .pushConstantRangeCount = 1u,
            .pPushConstantRanges = &hpc_range,
        });
        if (rpl != vk::Result::eSuccess) {
            return false;
        }
        hiz_build_pipe_layout_ = std::move(hpl);

        const vk::ShaderModule hmod = CompileSPV(GBUF_HIZ_BUILD_COMP, dev);
        if (!hmod) {
            return false;
        }
        const vk::PipelineCache vk_cache =
            pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};
        auto [rpipe, hpipe] = dev.createComputePipelineUnique(
            vk_cache, vk::ComputePipelineCreateInfo{
                          .stage =
                              {
                                  .stage = vk::ShaderStageFlagBits::eCompute,
                                  .module = hmod,
                                  .pName = "main",
                              },
                          .layout = *hiz_build_pipe_layout_,
                      });
        dev.destroyShaderModule(hmod);
        if (rpipe != vk::Result::eSuccess) {
            return false;
        }
        hiz_build_pipeline_ = std::move(hpipe);
        if (pipeline_cache_) {
            pipeline_cache_->NoteExternalPipelineCompiled();
        }
        Vulkan::SetObjectName(dev, *hiz_build_pipeline_, "GbufMdiHiZBuildPipeline");

        hiz_dummy_image_ = VideoCore::HostImage(dev, instance.GetAllocator());
        hiz_dummy_image_.Create(vk::ImageCreateInfo{
            .imageType = vk::ImageType::e2D,
            .format = vk::Format::eR32Sfloat,
            .extent = vk::Extent3D{1u, 1u, 1u},
            .mipLevels = 1u,
            .arrayLayers = 1u,
            .samples = vk::SampleCountFlagBits::e1,
            .tiling = vk::ImageTiling::eOptimal,
            .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
            .sharingMode = vk::SharingMode::eExclusive,
            .initialLayout = vk::ImageLayout::eUndefined,
        });
        auto [rv, dview] = dev.createImageViewUnique(vk::ImageViewCreateInfo{
            .image = hiz_dummy_image_,
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR32Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
        });
        if (rv != vk::Result::eSuccess) {
            hiz_dummy_image_.Destroy();
            return false;
        }
        hiz_dummy_view_ = std::move(dview);
        hiz_dummy_initialized_ = false;
        Vulkan::SetObjectName(dev, *hiz_dummy_view_, "GbufMdiHiZDummy1x1View");
    }

    // 2. Seal Step 3.2 Graphics Pipeline Layout Contract:
    //    Set 0 = GbufMdi push descriptors (MeshesHot, MeshesCold, Instances, VisibleInstIds,
    //            EntityGbufCold, GbufMdiFrameUbo)
    //    Set 1 = Empty reserved layout (Character Motion Vectors 16 B UBO — never repurposed!)
    //    Set 2 = BindlessRegistry::SetLayout() (`texture2D[]`, `sampler[]`, `GpuMaterialEntry[]`)
    {
        std::array<vk::DescriptorSetLayoutBinding, 6> gfx_bindings{};
        for (u32 i = 0; i < 6u; ++i) {
            gfx_bindings[i] = {
                .binding = i,
                .descriptorType = (i == 5u) ? vk::DescriptorType::eUniformBuffer
                                            : vk::DescriptorType::eStorageBuffer,
                .descriptorCount = 1u,
                .stageFlags =
                    vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
            };
        }
        auto [r0, dsl0] = dev.createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo{
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(gfx_bindings.size()),
            .pBindings = gfx_bindings.data(),
        });
        auto [r1, dsl1] = dev.createDescriptorSetLayoutUnique(vk::DescriptorSetLayoutCreateInfo{
            .bindingCount = 0u,
            .pBindings = nullptr,
        });
        if (r0 != vk::Result::eSuccess || r1 != vk::Result::eSuccess) {
            return false;
        }
        gfx_set0_dsl_ = std::move(dsl0);
        gfx_set1_empty_dsl_ = std::move(dsl1);

        // Allocate one persistent empty Set 1 descriptor set (0 bindings, 0 bytes) so Set 0 ->
        // Set 1 -> Set 2 bind strictly in ascending order per Vulkan Spec §14.2.2 (zero disturb).
        // Minimal 1-descriptor pool size satisfies VUID-VkDescriptorPoolCreateInfo-poolSizeCount-arraylength.
        const vk::DescriptorPoolSize empty_pool_size{
            .type = vk::DescriptorType::eUniformBuffer,
            .descriptorCount = 1u,
        };
        auto [rpool, empty_pool] = dev.createDescriptorPoolUnique(vk::DescriptorPoolCreateInfo{
            .maxSets = 1u,
            .poolSizeCount = 1u,
            .pPoolSizes = &empty_pool_size,
        });
        if (rpool != vk::Result::eSuccess) {
            return false;
        }
        gfx_set1_empty_pool_ = std::move(empty_pool);
        const vk::DescriptorSetLayout set1_dsl = *gfx_set1_empty_dsl_;
        const vk::DescriptorSetAllocateInfo set1_alloc_info{
            .descriptorPool = *gfx_set1_empty_pool_,
            .descriptorSetCount = 1u,
            .pSetLayouts = &set1_dsl,
        };
        vk::DescriptorSet set1_handle{};
        const vk::Result ralloc = dev.allocateDescriptorSets(&set1_alloc_info, &set1_handle);
        if (ralloc != vk::Result::eSuccess || !set1_handle) {
            return false;
        }
        gfx_set1_empty_set_ = set1_handle;
        Vulkan::SetObjectName(dev, gfx_set1_empty_set_, "GbufMdiEmptySet1_ReservedCharMV");

        const std::array<vk::DescriptorSetLayout, 3> set_layouts = {
            *gfx_set0_dsl_,
            *gfx_set1_empty_dsl_,
            bindless.SetLayout(),
        };
        auto [rpl, pl] = dev.createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = static_cast<u32>(set_layouts.size()),
            .pSetLayouts = set_layouts.data(),
            .pushConstantRangeCount = 0u,
            .pPushConstantRanges = nullptr,
        });
        if (rpl != vk::Result::eSuccess) {
            return false;
        }
        gfx_pipe_layout_ = std::move(pl);
        Vulkan::SetObjectName(dev, *gfx_pipe_layout_, "GbufMdiGfxPipelineLayout_Set012");
    }

    pipelines_ready_ = true;
    std::fprintf(stderr,
                 "[VkGbufMdiPass] Initialized (mode=%u [1=Active(1L+2LAlb+2LFull+Cutout),2=DryRunAudit] | "
                 "buckets=%u [incl. NearEarlyZ<16m] | DepthPrePass=%s | TwoPhaseHiZ=%s | "
                 "Set0=PushDesc Set1=ReservedCharMV Set2=Bindless)\n",
                 static_cast<unsigned>(mode_), kNumGbufMdiBuckets,
                 depth_prepass_env_enabled_ ? "ON(eEqual)" : "OFF",
                 (GetGbufHiZEnvEnabled() && hiz_r32f_storage_supported_) ? "ON(MaxZ)" : "OFF");
    std::fflush(stderr);
    return true;
}

bool VkGbufMdiPass::EnsureHiZPyramid(u32 src_w, u32 src_h) {
    if (!hiz_r32f_storage_supported_ || !hiz_build_pipeline_ || src_w == 0u || src_h == 0u) {
        return false;
    }
    const HiZPyramidDims want = ComputeHiZMip0Size(src_w, src_h, instance.IsTightVramDevice());
    if (want.mip_count == 0u || want.mip_count > hiz_mip_views_.size()) {
        return false;
    }
    if (hiz_pyramid_ && hiz_full_view_ && hiz_dims_.mip0_w == want.mip0_w &&
        hiz_dims_.mip0_h == want.mip0_h && hiz_dims_.mip_count == want.mip_count) {
        return true;
    }

    const vk::Device dev = instance.GetDevice();
    // Build the new pyramid completely into local handles so any view-creation failure during a
    // live resize cleans up ONLY the partially constructed `new_*` resources without touching
    // `hiz_dummy_image_` / `hiz_dummy_view_` (zero UAF and clean fallback to `hiz_active = false`).
    VideoCore::HostImage new_pyramid(dev, instance.GetAllocator());
    new_pyramid.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR32Sfloat,
        .extent = vk::Extent3D{want.mip0_w, want.mip0_h, 1u},
        .mipLevels = want.mip_count,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eStorage,
        .sharingMode = vk::SharingMode::eExclusive,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    if (!new_pyramid) {
        return false;
    }

    auto destroy_new_partial = [&](vk::ImageView full_v,
                                   const std::array<vk::ImageView, 12>& mip_vs) {
        for (vk::ImageView v : mip_vs) {
            if (v) {
                dev.destroyImageView(v);
            }
        }
        if (full_v) {
            dev.destroyImageView(full_v);
        }
        new_pyramid.Destroy();
    };

    auto [rf, new_full_view] = dev.createImageView(vk::ImageViewCreateInfo{
        .image = new_pyramid,
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR32Sfloat,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, want.mip_count, 0u, 1u},
    });
    std::array<vk::ImageView, 12> new_mip_views{};
    if (rf != vk::Result::eSuccess || !new_full_view) {
        destroy_new_partial(vk::ImageView{}, new_mip_views);
        return false;
    }

    for (u32 m = 0u; m < want.mip_count; ++m) {
        auto [rm, mv] = dev.createImageView(vk::ImageViewCreateInfo{
            .image = new_pyramid,
            .viewType = vk::ImageViewType::e2D,
            .format = vk::Format::eR32Sfloat,
            .subresourceRange = {vk::ImageAspectFlagBits::eColor, m, 1u, 0u, 1u},
        });
        if (rm != vk::Result::eSuccess || !mv) {
            destroy_new_partial(new_full_view, new_mip_views);
            return false;
        }
        new_mip_views[m] = mv;
    }

    // All new views succeeded: defer-destroy any previous pyramid and atomically swap in `new_*`.
    if (hiz_pyramid_ || hiz_full_view_) {
        vk::ImageView old_full = std::exchange(hiz_full_view_, vk::ImageView{});
        auto old_mips = hiz_mip_views_;
        hiz_mip_views_.fill(vk::ImageView{});
        VideoCore::HostImage old_img = std::move(hiz_pyramid_);
        scheduler.DeferOperation([dev, old_full, old_mips, old_img = std::move(old_img)]() mutable {
            if (old_full) {
                dev.destroyImageView(old_full);
            }
            for (vk::ImageView v : old_mips) {
                if (v) {
                    dev.destroyImageView(v);
                }
            }
            old_img.Destroy();
        });
    }
    hiz_pyramid_ = std::move(new_pyramid);
    hiz_full_view_ = new_full_view;
    hiz_mip_views_ = new_mip_views;
    hiz_dims_ = want;
    hiz_pyramid_in_read_layout_ = false;
    prev_hiz_valid_ = false;
    Vulkan::SetObjectName(dev, vk::Image(hiz_pyramid_), "GbufMdiMaxZHiZPyramid");
    Vulkan::SetObjectName(dev, hiz_full_view_, "GbufMdiMaxZHiZFullView");

    std::fprintf(stderr,
                 "[VkGbufMdiPass] Allocated autonomous Max-Z Hi-Z pyramid %ux%u (%u mips, %.2f MiB "
                 "VRAM | src=%ux%u)\n",
                 want.mip0_w, want.mip0_h, want.mip_count,
                 static_cast<double>(hiz_pyramid_.size_bytes) / (1024.0 * 1024.0), src_w, src_h);
    std::fflush(stderr);
    return true;
}

void VkGbufMdiPass::RecordHiZBuild(vk::Image depth_image, vk::ImageView depth_sampled_view,
                                   vk::ImageLayout depth_layout,
                                   vk::ImageAspectFlags depth_aspect_mask, u32 depth_base_layer,
                                   u32 src_w, u32 src_h, u64 prof_key, const char* prof_label) {
    if (!hiz_pyramid_ || !hiz_build_pipeline_ || !depth_image || !depth_sampled_view) {
        return;
    }
    scheduler.EndRendering();
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_GBuf_WorldAndChr);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(prof_key, [prof_label] { return std::string{prof_label}; });
    }

    const vk::Pipeline build_pipe = *hiz_build_pipeline_;
    const vk::PipelineLayout build_layout = *hiz_build_pipe_layout_;
    const vk::Sampler hiz_sampler = *hiz_nearest_sampler_;
    const vk::Image hiz_img = hiz_pyramid_;
    const HiZPyramidDims dims = hiz_dims_;
    const auto mip_views = hiz_mip_views_;
    const bool was_in_read_layout = hiz_pyramid_in_read_layout_;
    const u32 max_mip = dims.mip_count - 1u;

    scheduler.RecordCrumb({.name = "GbufMdi:HiZBuild"}, [=](vk::CommandBuffer cmdbuf) {
        // 1. Transition live depth target (`depth_layout -> eShaderReadOnlyOptimal`, ALL aspects
        //    so D32S8 layout stays unified with zero VUID-09601/03319) and Hi-Z pyramid (`-> eGeneral`).
        const std::array<vk::ImageMemoryBarrier2, 2> pre_barriers{{
            {
                .srcStageMask = vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                vk::PipelineStageFlagBits2::eLateFragmentTests,
                .srcAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                 vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = depth_layout,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = depth_image,
                .subresourceRange = {depth_aspect_mask, 0u, 1u, depth_base_layer, 1u},
            },
            {
                .srcStageMask = was_in_read_layout ? vk::PipelineStageFlagBits2::eComputeShader
                                                   : vk::PipelineStageFlagBits2::eTopOfPipe,
                .srcAccessMask = was_in_read_layout ? vk::AccessFlagBits2::eShaderSampledRead
                                                    : vk::AccessFlags2{},
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .oldLayout = was_in_read_layout ? vk::ImageLayout::eShaderReadOnlyOptimal
                                                : vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eGeneral,
                .image = hiz_img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, dims.mip_count, 0u, 1u},
            },
        }};
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .imageMemoryBarrierCount = static_cast<u32>(pre_barriers.size()),
            .pImageMemoryBarriers = pre_barriers.data(),
        });

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, build_pipe);

        // 2. Pass A (`mode = 0`): Conservative non-PoT box-max (`textureGather` 2x2) into Mip 0 +
        //    LDS SPD Mips 1..5 (`6` mips in 1 dispatch: `2048x1024 -> 64x32` with `64x32` WGs).
        const u32 pass_a_mips = std::min<u32>(6u, dims.mip_count);
        const std::array<vk::DescriptorImageInfo, 7> img_a{{
            {hiz_sampler, depth_sampled_view, vk::ImageLayout::eShaderReadOnlyOptimal},
            {VK_NULL_HANDLE, mip_views[0], vk::ImageLayout::eGeneral},
            {VK_NULL_HANDLE, mip_views[std::min<u32>(1u, max_mip)], vk::ImageLayout::eGeneral},
            {VK_NULL_HANDLE, mip_views[std::min<u32>(2u, max_mip)], vk::ImageLayout::eGeneral},
            {VK_NULL_HANDLE, mip_views[std::min<u32>(3u, max_mip)], vk::ImageLayout::eGeneral},
            {VK_NULL_HANDLE, mip_views[std::min<u32>(4u, max_mip)], vk::ImageLayout::eGeneral},
            {VK_NULL_HANDLE, mip_views[std::min<u32>(5u, max_mip)], vk::ImageLayout::eGeneral},
        }};
        std::array<vk::WriteDescriptorSet, 7> writes_a{};
        for (u32 i = 0u; i < 7u; ++i) {
            writes_a[i] = {
                .dstBinding = i,
                .descriptorCount = 1u,
                .descriptorType = (i == 0u) ? vk::DescriptorType::eCombinedImageSampler
                                            : vk::DescriptorType::eStorageImage,
                .pImageInfo = &img_a[i],
            };
        }
        const GbufHiZBuildPushConstants pc_a{
            .src_w = src_w,
            .src_h = src_h,
            .dst0_w = dims.mip0_w,
            .dst0_h = dims.mip0_h,
            .gen_mips = pass_a_mips,
            .mode = 0u,
            .pad0 = 0u,
            .pad1 = 0u,
        };
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, build_layout, 0u, writes_a);
        cmdbuf.pushConstants(build_layout, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pc_a),
                             &pc_a);
        cmdbuf.dispatch((dims.mip0_w + 31u) / 32u, (dims.mip0_h + 31u) / 32u, 1u);

        // 3. Pass B (`mode = 1`): Single 1x1x1 workgroup reducing Mip 5 (<=64x32) through Mips 6..11 down to 1x1.
        if (dims.mip_count > 6u) {
            const vk::ImageMemoryBarrier2 mip5_barrier{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eGeneral,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = hiz_img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 5u, 1u, 0u, 1u},
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .imageMemoryBarrierCount = 1u,
                .pImageMemoryBarriers = &mip5_barrier,
            });

            const u32 pass_b_mips = dims.mip_count - 6u;
            const std::array<vk::DescriptorImageInfo, 7> img_b{{
                {hiz_sampler, mip_views[5], vk::ImageLayout::eShaderReadOnlyOptimal},
                {VK_NULL_HANDLE, mip_views[std::min<u32>(6u, max_mip)], vk::ImageLayout::eGeneral},
                {VK_NULL_HANDLE, mip_views[std::min<u32>(7u, max_mip)], vk::ImageLayout::eGeneral},
                {VK_NULL_HANDLE, mip_views[std::min<u32>(8u, max_mip)], vk::ImageLayout::eGeneral},
                {VK_NULL_HANDLE, mip_views[std::min<u32>(9u, max_mip)], vk::ImageLayout::eGeneral},
                {VK_NULL_HANDLE, mip_views[std::min<u32>(10u, max_mip)], vk::ImageLayout::eGeneral},
                {VK_NULL_HANDLE, mip_views[std::min<u32>(11u, max_mip)], vk::ImageLayout::eGeneral},
            }};
            std::array<vk::WriteDescriptorSet, 7> writes_b{};
            for (u32 i = 0u; i < 7u; ++i) {
                writes_b[i] = {
                    .dstBinding = i,
                    .descriptorCount = 1u,
                    .descriptorType = (i == 0u) ? vk::DescriptorType::eCombinedImageSampler
                                                : vk::DescriptorType::eStorageImage,
                    .pImageInfo = &img_b[i],
                };
            }
            const GbufHiZBuildPushConstants pc_b{
                .src_w = std::max<u32>(1u, dims.mip0_w >> 5u),
                .src_h = std::max<u32>(1u, dims.mip0_h >> 5u),
                .dst0_w = std::max<u32>(1u, dims.mip0_w >> 6u),
                .dst0_h = std::max<u32>(1u, dims.mip0_h >> 6u),
                .gen_mips = pass_b_mips,
                .mode = 1u,
                .pad0 = 0u,
                .pad1 = 0u,
            };
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, build_layout, 0u, writes_b);
            cmdbuf.pushConstants(build_layout, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pc_b),
                                 &pc_b);
            cmdbuf.dispatch(1u, 1u, 1u);

            // Transition remaining Hi-Z mips (0..4 and 6..max_mip; mip 5 already ReadOnly) + restore depth!
            const std::array<vk::ImageMemoryBarrier2, 3> post_barriers{{
                {
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .oldLayout = vk::ImageLayout::eGeneral,
                    .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .image = hiz_img,
                    .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 5u, 0u, 1u},
                },
                {
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .oldLayout = vk::ImageLayout::eGeneral,
                    .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .image = hiz_img,
                    .subresourceRange = {vk::ImageAspectFlagBits::eColor, 6u, pass_b_mips, 0u, 1u},
                },
                {
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .dstStageMask = vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                    vk::PipelineStageFlagBits2::eLateFragmentTests,
                    .dstAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                     vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
                    .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .newLayout = depth_layout,
                    .image = depth_image,
                    .subresourceRange = {depth_aspect_mask, 0u, 1u, depth_base_layer, 1u},
                },
            }};
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .imageMemoryBarrierCount = static_cast<u32>(post_barriers.size()),
                .pImageMemoryBarriers = post_barriers.data(),
            });
        } else {
            const std::array<vk::ImageMemoryBarrier2, 2> post_barriers{{
                {
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .oldLayout = vk::ImageLayout::eGeneral,
                    .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .image = hiz_img,
                    .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, dims.mip_count, 0u,
                                         1u},
                },
                {
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                    .dstStageMask = vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                    vk::PipelineStageFlagBits2::eLateFragmentTests,
                    .dstAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                     vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
                    .oldLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                    .newLayout = depth_layout,
                    .image = depth_image,
                    .subresourceRange = {depth_aspect_mask, 0u, 1u, depth_base_layer, 1u},
                },
            }};
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .imageMemoryBarrierCount = static_cast<u32>(post_barriers.size()),
                .pImageMemoryBarriers = post_barriers.data(),
            });
        }
    });
    hiz_pyramid_in_read_layout_ = true;
}

bool VkGbufMdiPass::EnsureGraphicsPipelines(const std::array<vk::Format, 6>& color_formats,
                                            vk::Format depth_format, bool motion_mrt,
                                            bool use_depth_prepass) {
    GfxPipeSet& slot = gfx_pipe_sets_[use_depth_prepass ? 1u : 0u];
    if (slot.ready && slot.color_formats == color_formats && slot.depth_format == depth_format &&
        slot.motion_mrt == motion_mrt) {
        return true;
    }
    if (!EnsurePipelines() || mode_ != GbufMdiMode::Active) {
        return false;
    }
    for (u32 i = 0; i < 6u; ++i) {
        if (color_formats[i] == vk::Format::eUndefined) {
            return false;
        }
    }
    if (depth_format == vk::Format::eUndefined) {
        return false;
    }

    const vk::Device dev = instance.GetDevice();
    const vk::ShaderModule vs_depth_mod =
        use_depth_prepass ? CompileSPV(GBUF_MDI_DEPTH_VERT, dev) : vk::ShaderModule{};
    const vk::ShaderModule vs_1l_mod = CompileSPV(GBUF_MDI_1L_VERT, dev);
    const vk::ShaderModule vs_2l_alb_mod = CompileSPV(GBUF_MDI_2L_ALB_VERT, dev);
    const vk::ShaderModule vs_2l_full_mod = CompileSPV(GBUF_MDI_2L_FULL_VERT, dev);
    const vk::ShaderModule fs_1l_mod = CompileSPV(GBUF_MDI_1L_FRAG, dev);
    const vk::ShaderModule fs_2l_alb_mod = CompileSPV(GBUF_MDI_2L_ALB_FRAG, dev);
    const vk::ShaderModule fs_2l_full_mod = CompileSPV(GBUF_MDI_2L_FULL_FRAG, dev);
    const vk::ShaderModule fs_cutout_1l_mod = CompileSPV(GBUF_MDI_CUTOUT_1L_FRAG, dev);
    if ((use_depth_prepass && !vs_depth_mod) || !vs_1l_mod || !vs_2l_alb_mod || !vs_2l_full_mod ||
        !fs_1l_mod || !fs_2l_alb_mod || !fs_2l_full_mod || !fs_cutout_1l_mod) {
        if (vs_depth_mod) dev.destroyShaderModule(vs_depth_mod);
        if (vs_1l_mod) dev.destroyShaderModule(vs_1l_mod);
        if (vs_2l_alb_mod) dev.destroyShaderModule(vs_2l_alb_mod);
        if (vs_2l_full_mod) dev.destroyShaderModule(vs_2l_full_mod);
        if (fs_1l_mod) dev.destroyShaderModule(fs_1l_mod);
        if (fs_2l_alb_mod) dev.destroyShaderModule(fs_2l_alb_mod);
        if (fs_2l_full_mod) dev.destroyShaderModule(fs_2l_full_mod);
        if (fs_cutout_1l_mod) dev.destroyShaderModule(fs_cutout_1l_mod);
        return false;
    }

    const bool has_stencil = (depth_format == vk::Format::eD32SfloatS8Uint ||
                              depth_format == vk::Format::eD24UnormS8Uint ||
                              depth_format == vk::Format::eD16UnormS8Uint);

    std::array<u32, 6> base_fmts_raw{};
    for (u32 i = 0u; i < 6u; ++i) {
        base_fmts_raw[i] = static_cast<u32>(color_formats[i]);
    }
    const auto layout_spec = BuildGbufMdiAttachmentLayout(
        base_fmts_raw, motion_mrt, static_cast<u32>(vk::Format::eR32G32Uint));
    std::array<vk::Format, 8> rendering_fmts{};
    for (u32 i = 0u; i < layout_spec.color_attachment_count; ++i) {
        rendering_fmts[i] = static_cast<vk::Format>(layout_spec.color_formats_raw[i]);
    }
    const vk::PipelineRenderingCreateInfo rendering_ci{
        .colorAttachmentCount = layout_spec.color_attachment_count,
        .pColorAttachmentFormats = rendering_fmts.data(),
        .depthAttachmentFormat = depth_format,
        .stencilAttachmentFormat = has_stencil ? depth_format : vk::Format::eUndefined,
    };

    const vk::PipelineVertexInputStateCreateInfo vi{}; // Pure BDA vertex pulling (0 bindings)
    const vk::PipelineInputAssemblyStateCreateInfo ia{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineViewportStateCreateInfo vp{
        .viewportCount = 1u,
        .scissorCount = 1u,
    };
    const vk::PipelineMultisampleStateCreateInfo ms{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::StencilOpState stencil_op{
        .failOp = vk::StencilOp::eKeep,
        .passOp = vk::StencilOp::eReplace,
        .depthFailOp = vk::StencilOp::eKeep,
        .compareOp = vk::CompareOp::eAlways,
        .compareMask = 0xFFu,
        .writeMask = 0xFFu,
        .reference = 0x09u,
    };
    const vk::PipelineDepthStencilStateCreateInfo ds_cutout{
        .depthTestEnable = VK_TRUE,
        .depthWriteEnable = VK_TRUE,
        // Bloodborne Main Scene Forward-Z (clear = 1.0, sky >= 0.99999). Strictly `eLess` ensures
        // first-drawn real-DOL geometry wins bit-exact coplanar overlaps against later unbaked
        // grass-carrier floor duplicates (with `invariant gl_Position` in `gbuf_mdi.vert`, refs #45).
        .depthCompareOp = vk::CompareOp::eLess,
        .depthBoundsTestEnable = VK_FALSE,
        .stencilTestEnable = has_stencil ? VK_TRUE : VK_FALSE,
        .front = stencil_op,
        .back = stencil_op,
    };
    // When `GbufMdi:DepthPrePass` is enabled, opaque buckets (`1L`, `2LAlb`, `2LFull`) shade strictly
    // on winning pre-pass depth (`eEqual`, `depthWrite = VK_FALSE`) with zero fragment overdraw,
    // while `Cutout1L` stays `eLess` + `depthWrite = VK_TRUE` because alpha-tested cutout
    // meshes do not participate in the opaque depth pre-pass.
    const vk::PipelineDepthStencilStateCreateInfo ds_opaque{
        .depthTestEnable = VK_TRUE,
        .depthWriteEnable = use_depth_prepass ? VK_FALSE : VK_TRUE,
        .depthCompareOp =
            use_depth_prepass ? vk::CompareOp::eEqual : vk::CompareOp::eLess,
        .depthBoundsTestEnable = VK_FALSE,
        .stencilTestEnable = has_stencil ? VK_TRUE : VK_FALSE,
        .front = stencil_op,
        .back = stencil_op,
    };
    std::array<vk::PipelineColorBlendAttachmentState, 8> blend_atts{};
    for (u32 i = 0u; i < layout_spec.color_attachment_count; ++i) {
        const u8 mask = layout_spec.color_write_masks[i];
        vk::ColorComponentFlags vk_mask{};
        if (mask & 1u) vk_mask |= vk::ColorComponentFlagBits::eR;
        if (mask & 2u) vk_mask |= vk::ColorComponentFlagBits::eG;
        if (mask & 4u) vk_mask |= vk::ColorComponentFlagBits::eB;
        if (mask & 8u) vk_mask |= vk::ColorComponentFlagBits::eA;
        blend_atts[i] = {
            .blendEnable = VK_FALSE,
            .colorWriteMask = vk_mask,
        };
    }
    const vk::PipelineColorBlendStateCreateInfo cb{
        .attachmentCount = layout_spec.color_attachment_count,
        .pAttachments = blend_atts.data(),
    };
    const std::array<vk::DynamicState, 5> dyn_states{
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor,
        vk::DynamicState::eStencilCompareMask,
        vk::DynamicState::eStencilWriteMask,
        vk::DynamicState::eStencilReference,
    };
    const vk::PipelineDynamicStateCreateInfo dyn{
        .dynamicStateCount = static_cast<u32>(dyn_states.size()),
        .pDynamicStates = dyn_states.data(),
    };

    auto build_one = [&](vk::ShaderModule vs_mod_variant, vk::ShaderModule fs_mod, bool cull_none,
                         const vk::PipelineDepthStencilStateCreateInfo& ds_state,
                         const char* dbg_name) -> vk::UniquePipeline {
        const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
            {
                .stage = vk::ShaderStageFlagBits::eVertex,
                .module = vs_mod_variant,
                .pName = "main",
            },
            {
                .stage = vk::ShaderStageFlagBits::eFragment,
                .module = fs_mod,
                .pName = "main",
            },
        }};
        const vk::PipelineRasterizationStateCreateInfo rs{
            .depthClampEnable = VK_FALSE,
            .rasterizerDiscardEnable = VK_FALSE,
            .polygonMode = vk::PolygonMode::eFill,
            .cullMode = cull_none ? vk::CullModeFlagBits::eNone : vk::CullModeFlagBits::eBack,
            .frontFace = vk::FrontFace::eCounterClockwise, // Sealed with Y-flipped viewport
            .depthBiasEnable = VK_FALSE,
            .lineWidth = 1.0f,
        };
        vk::GraphicsPipelineCreateInfo ci{
            .pNext = &rendering_ci,
            .stageCount = static_cast<u32>(stages.size()),
            .pStages = stages.data(),
            .pVertexInputState = &vi,
            .pInputAssemblyState = &ia,
            .pViewportState = &vp,
            .pRasterizationState = &rs,
            .pMultisampleState = &ms,
            .pDepthStencilState = &ds_state,
            .pColorBlendState = &cb,
            .pDynamicState = &dyn,
            .layout = *gfx_pipe_layout_,
        };
        const vk::PipelineCache vk_cache =
            pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};
        auto [res, pipe] = dev.createGraphicsPipelineUnique(vk_cache, ci);
        if (res != vk::Result::eSuccess) {
            return {};
        }
        Vulkan::SetObjectName(dev, *pipe, dbg_name);
        return std::move(pipe);
    };

    auto build_depth_only = [&](bool cull_none, const char* dbg_name) -> vk::UniquePipeline {
        if (!use_depth_prepass || !vs_depth_mod) {
            return {};
        }
        const vk::PipelineRenderingCreateInfo depth_rendering_ci{
            .colorAttachmentCount = 0u,
            .pColorAttachmentFormats = nullptr,
            .depthAttachmentFormat = depth_format,
            .stencilAttachmentFormat = has_stencil ? depth_format : vk::Format::eUndefined,
        };
        const vk::PipelineShaderStageCreateInfo depth_stage{
            .stage = vk::ShaderStageFlagBits::eVertex,
            .module = vs_depth_mod,
            .pName = "main",
        };
        const vk::PipelineRasterizationStateCreateInfo depth_rs{
            .depthClampEnable = VK_FALSE,
            .rasterizerDiscardEnable = VK_FALSE,
            .polygonMode = vk::PolygonMode::eFill,
            .cullMode = cull_none ? vk::CullModeFlagBits::eNone : vk::CullModeFlagBits::eBack,
            .frontFace = vk::FrontFace::eCounterClockwise,
            .depthBiasEnable = VK_FALSE,
            .lineWidth = 1.0f,
        };
        const vk::PipelineDepthStencilStateCreateInfo depth_ds{
            .depthTestEnable = VK_TRUE,
            .depthWriteEnable = VK_TRUE,
            .depthCompareOp = vk::CompareOp::eLess,
            .depthBoundsTestEnable = VK_FALSE,
            .stencilTestEnable = VK_FALSE,
        };
        const vk::PipelineColorBlendStateCreateInfo depth_cb{
            .attachmentCount = 0u,
            .pAttachments = nullptr,
        };
        const std::array<vk::DynamicState, 2> depth_dyn_states{
            vk::DynamicState::eViewport,
            vk::DynamicState::eScissor,
        };
        const vk::PipelineDynamicStateCreateInfo depth_dyn{
            .dynamicStateCount = static_cast<u32>(depth_dyn_states.size()),
            .pDynamicStates = depth_dyn_states.data(),
        };
        vk::GraphicsPipelineCreateInfo ci{
            .pNext = &depth_rendering_ci,
            .stageCount = 1u,
            .pStages = &depth_stage,
            .pVertexInputState = &vi,
            .pInputAssemblyState = &ia,
            .pViewportState = &vp,
            .pRasterizationState = &depth_rs,
            .pMultisampleState = &ms,
            .pDepthStencilState = &depth_ds,
            .pColorBlendState = &depth_cb,
            .pDynamicState = &depth_dyn,
            .layout = *gfx_pipe_layout_,
        };
        const vk::PipelineCache vk_cache =
            pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};
        auto [res, pipe] = dev.createGraphicsPipelineUnique(vk_cache, ci);
        if (res != vk::Result::eSuccess) {
            return {};
        }
        Vulkan::SetObjectName(dev, *pipe, dbg_name);
        return std::move(pipe);
    };

    auto pdb = build_depth_only(false, "GbufMdiPipe_DepthPrePass_CullBack");
    auto pdn = build_depth_only(true, "GbufMdiPipe_DepthPrePass_CullNone");
    auto p1b = build_one(vs_1l_mod, fs_1l_mod, false, ds_opaque, "GbufMdiPipe_1L_CullBack");
    auto p1n = build_one(vs_1l_mod, fs_1l_mod, true, ds_opaque, "GbufMdiPipe_1L_CullNone");
    auto p2ab = build_one(vs_2l_alb_mod, fs_2l_alb_mod, false, ds_opaque, "GbufMdiPipe_2LAlb_CullBack");
    auto p2an = build_one(vs_2l_alb_mod, fs_2l_alb_mod, true, ds_opaque, "GbufMdiPipe_2LAlb_CullNone");
    auto p2fb = build_one(vs_2l_full_mod, fs_2l_full_mod, false, ds_opaque, "GbufMdiPipe_2LFull_CullBack");
    auto p2fn = build_one(vs_2l_full_mod, fs_2l_full_mod, true, ds_opaque, "GbufMdiPipe_2LFull_CullNone");
    auto pcb = build_one(vs_1l_mod, fs_cutout_1l_mod, false, ds_cutout, "GbufMdiPipe_Cutout1L_CullBack");
    auto pcn = build_one(vs_1l_mod, fs_cutout_1l_mod, true, ds_cutout, "GbufMdiPipe_Cutout1L_CullNone");

    if (vs_depth_mod) dev.destroyShaderModule(vs_depth_mod);
    dev.destroyShaderModule(vs_1l_mod);
    dev.destroyShaderModule(vs_2l_alb_mod);
    dev.destroyShaderModule(vs_2l_full_mod);
    dev.destroyShaderModule(fs_1l_mod);
    dev.destroyShaderModule(fs_2l_alb_mod);
    dev.destroyShaderModule(fs_2l_full_mod);
    dev.destroyShaderModule(fs_cutout_1l_mod);

    if ((use_depth_prepass && (!pdb || !pdn)) || !p1b || !p1n || !p2ab || !p2an || !p2fb ||
        !p2fn || !pcb || !pcn) {
        std::fprintf(stderr,
                     "[VkGbufMdiPass][ERR] Failed to compile native G-Buffer MDI PSOs!\n");
        std::fflush(stderr);
        return false;
    }

    // P0-3: Defer destruction of all replaced pipelines in this slot until in-flight frames retire
    // (closes VUID-vkDestroyPipeline-pipeline-00765 on format/target transitions).
    const std::array<vk::Pipeline, 10> old_pipes = {
        slot.depth_back.release(),
        slot.depth_none.release(),
        slot.p1l_back.release(),
        slot.p1l_none.release(),
        slot.p2l_alb_back.release(),
        slot.p2l_alb_none.release(),
        slot.p2l_full_back.release(),
        slot.p2l_full_none.release(),
        slot.cutout_1l_back.release(),
        slot.cutout_1l_none.release(),
    };
    bool any_old = false;
    for (vk::Pipeline p : old_pipes) {
        if (p) {
            any_old = true;
            break;
        }
    }
    if (any_old) {
        scheduler.DeferOperation([dev, old_pipes]() {
            for (vk::Pipeline p : old_pipes) {
                if (p) {
                    dev.destroyPipeline(p);
                }
            }
        });
    }
    slot.depth_back = std::move(pdb);
    slot.depth_none = std::move(pdn);
    slot.p1l_back = std::move(p1b);
    slot.p1l_none = std::move(p1n);
    slot.p2l_alb_back = std::move(p2ab);
    slot.p2l_alb_none = std::move(p2an);
    slot.p2l_full_back = std::move(p2fb);
    slot.p2l_full_none = std::move(p2fn);
    slot.cutout_1l_back = std::move(pcb);
    slot.cutout_1l_none = std::move(pcn);
    slot.color_formats = color_formats;
    slot.depth_format = depth_format;
    slot.motion_mrt = motion_mrt;
    slot.ready = true;
    if (pipeline_cache_) {
        pipeline_cache_->NoteExternalPipelineCompiled();
    }

    std::fprintf(stderr,
                 "[VkGbufMdiPass] Compiled %u native %s G-Buffer MDI PSOs "
                 "(1L/2LAlb/2LFull/Cutout1L x CullBack/CullNone | depth_fmt=%u stencil=%u | "
                 "DepthPrePass=%s | Early-Z <16m)\n",
                 use_depth_prepass ? 10u : 8u,
                 motion_mrt ? "7-MRT Motion (0xBF)" : "6-MRT (0x3F)",
                 static_cast<unsigned>(depth_format), has_stencil ? 1u : 0u,
                 use_depth_prepass ? "ON(eEqual)" : "OFF(eLess)");
    std::fflush(stderr);
    return true;
}

bool VkGbufMdiPass::ExecuteFrame(u32 frame_id, const GbufMdiTargetAudit& target_audit,
                                 const GbufMdiRenderTargets* render_targets,
                                 GbufMdiInlineOverlay* inline_overlay) {
    PollPointLightHiZReadbacks();
    if (!IsEnabled()) {
        return false;
    }
    // Step 4.1b: Always advance `last_executed_gbuf_frame_id_` on scope exit (including ForceLegacy
    // early returns) — NEVER before `ExecuteFrame(frame_id)` finishes recording (e.g. during
    // `SyncImmutableSamplersAf`'s `Finish()`), so deferred releases from CPU 1 frame F+1 never
    // deactivate entities still needed by frame F and still drain promptly in ForceLegacy.
    struct GbufFrameExecGuard {
        StaticMeshRegistry& reg;
        u32 fid;
        ~GbufFrameExecGuard() noexcept {
            if (fid != 0u) {
                reg.NoteGbufFrameExecuted(fid);
            }
        }
    } frame_exec_guard{registry, frame_id};

    if (!EnsurePipelines()) {
        return false;
    }

    const bool bisect_on =
        BbSettings::Get().dbg_gbuf_mdi_bisect_enable.load(std::memory_order_relaxed);
    if (!scratch_live_mat_ids_) {
        scratch_live_mat_ids_ = std::make_unique<u8[]>(kMaxStaticMeshEntities);
    }
    if (!scratch_entity_states_) {
        scratch_entity_states_ = std::make_unique<u32[]>(kMaxStaticMeshEntities);
    }
    if (bisect_on && !scratch_live_mat_srcs_) {
        scratch_live_mat_srcs_ = std::make_unique<u8[]>(kMaxStaticMeshEntities);
    }
    GbufMdiFrameSubmit frame{};
    u32 live_mat_count = 0u;
    u32 entity_states_hw = 0u;
    bool entity_states_valid = false;
    GbufLiveMatIdAudit lset_audit{};
    if (!registry.TryFetchGbufFrame(frame_id, frame, scratch_live_mat_ids_.get(),
                                    kMaxStaticMeshEntities, &live_mat_count, &lset_audit,
                                    bisect_on ? scratch_live_mat_srcs_.get() : nullptr,
                                    scratch_entity_states_.get(), kMaxStaticMeshEntities,
                                    &entity_states_hw, &entity_states_valid)) {
        ++stats_.frame_fetch_misses;
        MaybeLogPeriodicStats();
        return false;
    }
    last_lset_audit_ = lset_audit;

    if (registry.LiveInstanceCount() == 0u) {
        MaybeLogPeriodicStats();
        return false;
    }

    // Zero-lag reactive sync before culling/drawing: drain any DOL1/DOL2 or material texture
    // evictions/rebinds (e.g., from TextureCache GC or MaterializePendingTextures since last submit)
    // so `entity_gbuf_cold_ssbo_` and `material_ssbo_` never sample a reclaimed slot, and safely
    // sync live player AF on immutable samplers [0..3] strictly outside PreSubmitCallback/RenderPass.
    registry.SyncEntityDolSlots(&bindless, /*flush_dirty_ssbo=*/true);
    bindless.FlushPendingMaterialPatches();
    bindless.SyncImmutableSamplersAf();

    stats_.last_mrt_mask = target_audit.mrt_mask;
    stats_.last_width = target_audit.target_width;
    stats_.last_height = target_audit.target_height;
    stats_.last_proxy_active = target_audit.proxy_active;
    stats_.last_motion_mrt = target_audit.motion_mrt_active;
    if (target_audit.trig_stencil_bad) {
        ++stats_.trig_st_bad;
        if (target_audit.trig_ps_hash != 0u) {
            stats_.last_trig_st_bad_ps_hash = target_audit.trig_ps_hash;
        }
    }

    const bool target_ok_now =
        target_audit.valid && target_audit.color_count >= 6u && target_audit.has_depth;
    const bool want_render_active =
        (mode_ == GbufMdiMode::Active) &&
        ((frame.flags & kGbufFrameFlagActiveRender) != 0u) &&
        render_targets != nullptr && render_targets->ready &&
        target_ok_now;

    const bool want_depth_prepass = IsGbufDepthPrepassEffective(
        !depth_prepass_locked_off_,
        BbSettings::Get().dbg_gbuf_mdi_depth_prepass_force_off.load(std::memory_order_relaxed));
    bool can_render_active = false;
    if (want_render_active) {
        can_render_active = EnsureGraphicsPipelines(render_targets->color_formats,
                                                    render_targets->depth_format,
                                                    render_targets->motion_mrt, want_depth_prepass);
        if (can_render_active && want_depth_prepass) {
            // Also warm up standard `eLessOrEqual` + `depthWrite=true` PSOs so Phase-2
            // disoccluded draws render in 1 single pass without `GbufMdi:DepthPrePassP2` (DC-6).
            (void)EnsureGraphicsPipelines(render_targets->color_formats,
                                          render_targets->depth_format,
                                          render_targets->motion_mrt, /*use_depth_prepass=*/false);
        }
    }
    stats_.last_rendered_active = can_render_active;
    stats_.last_depth_prepass_active = can_render_active && want_depth_prepass;
    registry.NoteMainSceneDrawGroup(frame.cull.active_draw_group,
                                    (frame.cull.view_flags & kGbufCullFlagHasDrawGroup) != 0u,
                                    frame.cull.vis_mask64);

    // Wave 1 Step 3.3b: In Active mode, when ForceLegacy A/B or an unexpected target fallback
    // blocks rendering, skip `AcquireGbufCullRingSlot` + `gbuf_cull.comp` + readback completely
    // (0 idle GPU work). Keep `DryRunAudit` (`=2`) culling and readback intact.
    if (mode_ == GbufMdiMode::Active && !can_render_active) {
        prev_hiz_valid_ = false;
        stats_.last_hiz_active = false;
        if (!target_ok_now && ((frame.flags & kGbufFrameFlagActiveRender) != 0u)) {
            ++stats_.target_misses;
        }
        MaybeLogPeriodicStats();
        return false;
    }

    // Account target audit strictly on live culled frames (skipping title/loading screens with 0
    // static instances and ForceLegacy/blocked Active frames so `tgt_ok + tgt_miss == frames_culled`).
    if (target_ok_now) {
        ++stats_.target_ok;
    } else {
        ++stats_.target_misses;
    }

    GbufMdiRingSlot ring{};
    u32 inst_count = 0u;
    if (!registry.AcquireGbufCullRingSlot(
            ring, inst_count, scratch_live_mat_ids_.get(), live_mat_count,
            entity_states_valid ? scratch_entity_states_.get() : nullptr, entity_states_hw) ||
        inst_count == 0u || !ring.cull_view_mapped || !ring.phase2_candidates_buf ||
        !hiz_dummy_view_) {
        prev_hiz_valid_ = false;
        stats_.last_hiz_active = false;
        MaybeLogPeriodicStats();
        return false;
    }

    // Wave 2 Step 4.1: Two-Phase Forward-Z Max-Z Hi-Z Occlusion Culling eligibility & lazy alloc.
    auto& settings = BbSettings::Get();
    const bool hiz_eligible =
        GetGbufHiZEnvEnabled() &&
        settings.dbg_gbuf_mdi_hiz_enable.load(std::memory_order_relaxed) &&
        can_render_active && !bisect_on && render_targets != nullptr &&
        static_cast<bool>(render_targets->depth_image) &&
        static_cast<bool>(render_targets->depth_sampled_view) &&
        render_targets->depth_layout != vk::ImageLayout::eUndefined &&
        render_targets->width > 0u && render_targets->height > 0u;

    bool hiz_active = false;
    if (hiz_eligible) {
        hiz_active = EnsureHiZPyramid(render_targets->width, render_targets->height);
    } else {
        prev_hiz_valid_ = false;
    }
    stats_.last_hiz_active = hiz_active;
    stats_.last_hiz_mip0_w = hiz_active ? hiz_dims_.mip0_w : 0u;
    stats_.last_hiz_mip0_h = hiz_active ? hiz_dims_.mip0_h : 0u;

    const std::array<float, 3> cur_eye = {
        frame.cull.eye_xyz_near_sq[0],
        frame.cull.eye_xyz_near_sq[1],
        frame.cull.eye_xyz_near_sq[2],
    };
    const u64 cur_flip = FrameCapture::Flips();
    if (hiz_active && prev_hiz_valid_) {
        const float dx = cur_eye[0] - prev_eye_xyz_[0];
        const float dy = cur_eye[1] - prev_eye_xyz_[1];
        const float dz = cur_eye[2] - prev_eye_xyz_[2];
        const float dist_sq = dx * dx + dy * dy + dz * dz;
        const bool flip_gap = (cur_flip > prev_hiz_flip_) && ((cur_flip - prev_hiz_flip_) > 4u);
        if (render_targets->width != prev_hiz_src_w_ ||
            render_targets->height != prev_hiz_src_h_ ||
            target_audit.proxy_active != prev_hiz_proxy_active_ || !(dist_sq <= 2500.0f) ||
            flip_gap) {
            prev_hiz_valid_ = false;
        }
    }
    const bool use_prev_hiz =
        hiz_active && prev_hiz_valid_ && hiz_pyramid_in_read_layout_ &&
        static_cast<bool>(hiz_full_view_) && ring.cull_view_p2_mapped != nullptr;

    // B2-4 + W4-3: Stationary-camera Hi-Z & Phase-2 skip (jitter-invariant + translation-safe).
    // Compare both camera position `eye_xyz` AND un-jittered ViewProj (orthogonalizing `vp_row0/1`
    // against `cam_fwd = normalize(vp_row3.xyz)` strips subpixel projection jitter cleanly, which
    // `gbuf_cull.comp`'s ±0.5 mip0-texel margin already absorbs conservatively) plus static entity
    // active/resolved-LOD/gen bits (ignoring `raw_lod` hysteresis bits 3..5). Refresh every 32
    // stationary frames (~10x/s at 300 FPS) to guarantee zero stale occluders.
    bool eye_same = false;
    bool vp_same = false;
    if (use_prev_hiz) {
        eye_same = std::fabs(cur_eye[0] - prev_eye_xyz_[0]) <= 1.0e-4f &&
                   std::fabs(cur_eye[1] - prev_eye_xyz_[1]) <= 1.0e-4f &&
                   std::fabs(cur_eye[2] - prev_eye_xyz_[2]) <= 1.0e-4f;
        auto rows_eq = [](const float a[4], const std::array<float, 4>& b, float eps) noexcept {
            return std::fabs(a[0] - b[0]) <= eps && std::fabs(a[1] - b[1]) <= eps &&
                   std::fabs(a[2] - b[2]) <= eps && std::fabs(a[3] - b[3]) <= eps;
        };
        if (rows_eq(frame.vp_row2, prev_vp_row2_, 1.0e-5f) &&
            rows_eq(frame.vp_row3, prev_vp_row3_, 1.0e-5f)) {
            const float fx = frame.vp_row3[0];
            const float fy = frame.vp_row3[1];
            const float fz = frame.vp_row3[2];
            const float flen_sq = fx * fx + fy * fy + fz * fz;
            if (flen_sq > 1.0e-8f) {
                const float inv_f2 = 1.0f / flen_sq;
                auto orth_eq = [&](const float a[4], const std::array<float, 4>& b) noexcept {
                    const float ja = (a[0] * fx + a[1] * fy + a[2] * fz) * inv_f2;
                    const float jb = (b[0] * fx + b[1] * fy + b[2] * fz) * inv_f2;
                    const float ax = a[0] - ja * fx, ay = a[1] - ja * fy, az = a[2] - ja * fz;
                    const float bx = b[0] - jb * fx, by = b[1] - jb * fy, bz = b[2] - jb * fz;
                    return std::fabs(ax - bx) <= 1.0e-5f && std::fabs(ay - by) <= 1.0e-5f &&
                           std::fabs(az - bz) <= 1.0e-5f && std::fabs(a[3] - b[3]) <= 1.0e-5f;
                };
                vp_same = orth_eq(frame.vp_row0, prev_vp_row0_) &&
                          orth_eq(frame.vp_row1, prev_vp_row1_);
            } else {
                vp_same = rows_eq(frame.vp_row0, prev_vp_row0_, 1.0e-5f) &&
                          rows_eq(frame.vp_row1, prev_vp_row1_, 1.0e-5f);
            }
        }
    }
    u64 cur_state_hash = static_cast<u64>(inst_count) * 0x9e3779b97f4a7c15ULL;
    if (entity_states_valid && scratch_entity_states_ && entity_states_hw > 0u) {
        const u32* es = scratch_entity_states_.get();
        for (u32 ei = 0u; ei < entity_states_hw; ++ei) {
            const u32 masked_es = es[ei] & ~0x38u; // Mask out raw_lod hysteresis bits [3..5]
            cur_state_hash ^= static_cast<u64>(masked_es) + 0x9e3779b97f4a7c15ULL +
                              (cur_state_hash << 6u) + (cur_state_hash >> 2u);
        }
    }
    const bool inst_same = (inst_count == prev_hiz_inst_count_);
    const bool state_same = (cur_state_hash == prev_hiz_state_hash_);
    const bool streak_ok = (prev_hiz_stationary_streak_ < 31u);
    const bool skip_stationary_hiz_and_p2 =
        use_prev_hiz && eye_same && vp_same && inst_same && state_same && streak_ok;
    if (use_prev_hiz) {
        if (skip_stationary_hiz_and_p2) {
            ++hiz_skip_hits_;
        } else if (!eye_same) {
            ++hiz_skip_fail_eye_;
        } else if (!vp_same) {
            ++hiz_skip_fail_vp_;
        } else if (!inst_same) {
            ++hiz_skip_fail_inst_;
        } else if (!state_same) {
            ++hiz_skip_fail_state_;
        } else {
            ++hiz_skip_fail_streak_;
        }
    }
    const bool run_phase2_hiz = use_prev_hiz && !skip_stationary_hiz_and_p2;

    // Throttle GPU->Host stats readback copies (DC-4) AND gate telemetry-only atomics in
    // `gbuf_cull.comp` (`kGbufCullFlagWriteStats`): always in DryRunAudit, on first frame,
    // every 100 ms during `[AB-SNAPSHOT]`, or every 500 ms in Active mode (0 PCIe copies and
    // 0 telemetry L2 atomic contention on >98% of steady frames!).
    const u64 rb_now_ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    const bool ab_snap_active =
        settings.dbg_ab_snapshot_active.load(std::memory_order_relaxed);
    const bool need_rb_copy =
        static_cast<bool>(ring.draw_count_readback_buf) &&
        ((mode_ == GbufMdiMode::DryRunAudit) || (last_rb_copy_ns_ == 0u) ||
         (ab_snap_active && (rb_now_ns - last_rb_copy_ns_ >= 100'000'000ULL)) ||
         (rb_now_ns - last_rb_copy_ns_ >= 500'000'000ULL));
    if (need_rb_copy) {
        last_rb_copy_ns_ = rb_now_ns;
    }

    const bool gpu_lod_active =
        GetGbufLodEnvEnabled() &&
        settings.dbg_gbuf_mdi_gpu_lod_enable.load(std::memory_order_relaxed) &&
        ((frame.cull.view_flags & kGbufCullFlagGpuLod) != 0u);
    stats_.last_gpu_lod_active = gpu_lod_active;

    GpuGbufCullView cv = frame.cull;
    if (!gpu_lod_active) {
        cv.view_flags &= ~kGbufCullFlagGpuLod;
    }
    if (need_rb_copy) {
        cv.view_flags |= kGbufCullFlagWriteStats;
    } else {
        cv.view_flags &= ~kGbufCullFlagWriteStats;
    }
    if (skip_stationary_hiz_and_p2) {
        cv.view_flags |= kGbufCullFlagSkipPhase2;
    } else {
        cv.view_flags &= ~kGbufCullFlagSkipPhase2;
    }
    cv.max_draws_per_bucket = ring.max_draws_per_bucket;
    // Wave 1 Step 3.3a: all 4 static G-Buffer MDI buckets `{1L, 2LAlb, 2LFull, Cutout1L}` active.
    cv.bucket_enable_mask = kGbufMdiActiveBucketMask;
    if (use_prev_hiz) {
        std::memcpy(cv.hiz_vp_row0, prev_vp_row0_.data(), 16u);
        std::memcpy(cv.hiz_vp_row1, prev_vp_row1_.data(), 16u);
        std::memcpy(cv.hiz_vp_row2, prev_vp_row2_.data(), 16u);
        std::memcpy(cv.hiz_vp_row3, prev_vp_row3_.data(), 16u);
        cv.hiz_eye_xyz_valid[0] = prev_eye_xyz_[0];
        cv.hiz_eye_xyz_valid[1] = prev_eye_xyz_[1];
        cv.hiz_eye_xyz_valid[2] = prev_eye_xyz_[2];
        cv.hiz_eye_xyz_valid[3] = 1.0f;
        cv.hiz_dims_mips[0] = hiz_dims_.mip0_w;
        cv.hiz_dims_mips[1] = hiz_dims_.mip0_h;
        cv.hiz_dims_mips[2] = hiz_dims_.mip_count - 1u;
        cv.hiz_dims_mips[3] = 0u;
    } else {
        std::memset(cv.hiz_vp_row0, 0, 64u);
        std::memset(cv.hiz_eye_xyz_valid, 0, 16u);
        std::memset(cv.hiz_dims_mips, 0, 16u);
    }
    *ring.cull_view_mapped = cv;

    if (run_phase2_hiz && ring.cull_view_p2_mapped) {
        GpuGbufCullView cv_p2 = frame.cull;
        if (!gpu_lod_active) {
            cv_p2.view_flags &= ~kGbufCullFlagGpuLod;
        }
        if (need_rb_copy) {
            cv_p2.view_flags |= kGbufCullFlagWriteStats;
        } else {
            cv_p2.view_flags &= ~kGbufCullFlagWriteStats;
        }
        cv_p2.view_flags &= ~kGbufCullFlagSkipPhase2;
        cv_p2.max_draws_per_bucket = ring.max_draws_per_bucket;
        cv_p2.bucket_enable_mask = kGbufMdiActiveBucketMask;
        std::memcpy(cv_p2.hiz_vp_row0, frame.vp_row0, 16u);
        std::memcpy(cv_p2.hiz_vp_row1, frame.vp_row1, 16u);
        std::memcpy(cv_p2.hiz_vp_row2, frame.vp_row2, 16u);
        std::memcpy(cv_p2.hiz_vp_row3, frame.vp_row3, 16u);
        cv_p2.hiz_eye_xyz_valid[0] = cur_eye[0];
        cv_p2.hiz_eye_xyz_valid[1] = cur_eye[1];
        cv_p2.hiz_eye_xyz_valid[2] = cur_eye[2];
        cv_p2.hiz_eye_xyz_valid[3] = 1.0f;
        cv_p2.hiz_dims_mips[0] = hiz_dims_.mip0_w;
        cv_p2.hiz_dims_mips[1] = hiz_dims_.mip0_h;
        cv_p2.hiz_dims_mips[2] = hiz_dims_.mip_count - 1u;
        cv_p2.hiz_dims_mips[3] = 1u;
        *ring.cull_view_p2_mapped = cv_p2;
    }
    registry.FlushGbufCullViewBuffer(ring.ring_idx);

    if (can_render_active && ring.frame_ubo_mapped) {
        GpuGbufFrameUbo ubo{};
        std::memcpy(ubo.vp_row0, frame.vp_row0, 16u);
        std::memcpy(ubo.vp_row1, frame.vp_row1, 16u);
        std::memcpy(ubo.vp_row2, frame.vp_row2, 16u);
        std::memcpy(ubo.vp_row3, frame.vp_row3, 16u);
        ubo.eye_xyz_pad[0] = frame.cull.eye_xyz_near_sq[0];
        ubo.eye_xyz_pad[1] = frame.cull.eye_xyz_near_sq[1];
        ubo.eye_xyz_pad[2] = frame.cull.eye_xyz_near_sq[2];
        ubo.eye_xyz_pad[3] = 0.0f;
        std::memcpy(ubo.gparam_lm, frame.gparam_lm, 16u);
        std::memcpy(ubo.default_lm_tint_spec, frame.default_lm_tint_spec, 16u);
        // Raw `mip_lod_bias` in `.z` and `exp2(mip_lod_bias)` gradient scale in `.w` (`1.0f` at
        // native, `< 1.0f` when DLSS/FSR/XeSS is active) for uniform-CF `textureGrad` (#105).
        const float mip_bias = render_targets ? render_targets->mip_lod_bias : 0.0f;
        const float lod_scale =
            (std::isfinite(mip_bias) && mip_bias != 0.0f) ? std::exp2(mip_bias) : 1.0f;
        ubo.screen_size_pad[0] =
            render_targets ? static_cast<float>(render_targets->width) : frame.screen_size[0];
        ubo.screen_size_pad[1] =
            render_targets ? static_cast<float>(render_targets->height) : frame.screen_size[1];
        ubo.screen_size_pad[2] = mip_bias;
        ubo.screen_size_pad[3] = lod_scale;
        *ring.frame_ubo_mapped = ubo;
        registry.FlushGbufFrameUboBuffer(ring.ring_idx);
    }

    const vk::Buffer mesh_hot_buf = registry.MeshHotBuffer();
    const vk::Buffer mesh_cold_buf = registry.MeshColdBuffer();
    const vk::Buffer inst_buf = registry.InstanceBuffer();
    const vk::Buffer dg_buf = registry.DrawGroupBuffer();
    const vk::Buffer entity_cold_buf = registry.EntityGbufColdBuffer();
    const vk::Buffer entity_lod_buf = registry.EntityLodBuffer();
    if (!mesh_hot_buf || !mesh_cold_buf || !inst_buf || !dg_buf || !entity_lod_buf) {
        return false;
    }

    u32 bisect_min_inst = 0xFFFFFFFFu;
    u32 bisect_max_inst = 0u;
    u32 bisect_pin_count = 0u;
    const u64 bisect_pins_slot_off =
        static_cast<u64>(ring.ring_idx % kGbufMdiCullRingSlots) * kBisectPinsSlotBytes;
    if (settings.dbg_gbuf_mdi_bisect_enable.load(std::memory_order_relaxed)) [[unlikely]] {
        const bool want_refresh =
            !bisect_was_enabled_ ||
            settings.dbg_gbuf_mdi_bisect_refresh.exchange(false, std::memory_order_acq_rel);
        bisect_was_enabled_ = true;
        if (want_refresh) {
            registry.SnapshotVisibleGbufInstances(cv, ring.entity_state_mapped, inst_count,
                                                  bisect_snapshot_insts_);
            bisect_published_total_ = static_cast<u32>(bisect_snapshot_insts_.size());
            bisect_published_lo_ = 0u;
            bisect_published_hi_ = 0u;
            bisect_range_refresh_ticks_ = 0u;
            bisect_published_valid_ = false;
            GbufMdiBisectInfo hdr{};
            hdr.total_visible = bisect_published_total_;
            StaticMeshRegistry::PublishGbufMdiBisectInfoGlobal(hdr);
            GbufMdiBisectRangeSnapshot empty_rng{};
            empty_rng.total_visible = bisect_published_total_;
            StaticMeshRegistry::PublishGbufMdiBisectRangeGlobal(std::move(empty_rng));
        }
        const u32 total_vis = static_cast<u32>(bisect_snapshot_insts_.size());
        const int raw_min = settings.dbg_gbuf_mdi_bisect_min.load(std::memory_order_relaxed);
        const int raw_max = settings.dbg_gbuf_mdi_bisect_max.load(std::memory_order_relaxed);
        if (total_vis > 0u && raw_min >= 1 && raw_max >= raw_min) {
            const u32 lo = std::clamp<u32>(static_cast<u32>(raw_min), 1u, total_vis);
            const u32 hi = std::clamp<u32>(static_cast<u32>(raw_max), lo, total_vis);
            bisect_min_inst = bisect_snapshot_insts_[lo - 1u];
            bisect_max_inst = bisect_snapshot_insts_[hi - 1u];
            if (lo == hi) {
                const auto info = registry.BuildGbufMdiBisectInfo(
                    lo, bisect_snapshot_insts_[lo - 1u], total_vis, ring.entity_state_mapped,
                    scratch_live_mat_srcs_.get(), live_mat_count, lset_audit.unique_cnt, bindless,
                    texture_cache_);
                StaticMeshRegistry::PublishGbufMdiBisectInfoGlobal(info);
                GbufMdiBisectRangeSnapshot rng{};
                rng.total_visible = total_vis;
                rng.range_min = lo;
                rng.range_max = hi;
                rng.draws.push_back(info);
                StaticMeshRegistry::PublishGbufMdiBisectRangeGlobal(std::move(rng));
                bisect_published_lo_ = lo;
                bisect_published_hi_ = hi;
                bisect_published_valid_ = true;
            } else {
                if (bisect_published_valid_) {
                    GbufMdiBisectInfo hdr{};
                    hdr.total_visible = total_vis;
                    StaticMeshRegistry::PublishGbufMdiBisectInfoGlobal(hdr);
                    bisect_published_valid_ = false;
                }
                const bool range_changed =
                    (lo != bisect_published_lo_ || hi != bisect_published_hi_);
                if (range_changed || (++bisect_range_refresh_ticks_ >= 30u)) {
                    bisect_range_refresh_ticks_ = 0u;
                    bisect_published_lo_ = lo;
                    bisect_published_hi_ = hi;
                    const u32 span = (hi - lo) + 1u;
                    const u32 take = std::min<u32>(span, kMaxGbufMdiBisectRangeDraws);
                    GbufMdiBisectRangeSnapshot rng{};
                    rng.total_visible = total_vis;
                    rng.range_min = lo;
                    rng.range_max = hi;
                    rng.truncated = (span > kMaxGbufMdiBisectRangeDraws);
                    rng.draws.reserve(take);
                    for (u32 off = 0u; off < take; ++off) {
                        const u32 ord = lo + off;
                        rng.draws.push_back(registry.BuildGbufMdiBisectInfo(
                            ord, bisect_snapshot_insts_[ord - 1u], total_vis,
                            ring.entity_state_mapped, scratch_live_mat_srcs_.get(), live_mat_count,
                            lset_audit.unique_cnt, bindless, texture_cache_));
                    }
                    StaticMeshRegistry::PublishGbufMdiBisectRangeGlobal(std::move(rng));
                }
            }
        } else if (bisect_published_valid_ || bisect_published_lo_ != 0u ||
                   bisect_published_hi_ != 0u) {
            GbufMdiBisectInfo hdr{};
            hdr.total_visible = total_vis;
            StaticMeshRegistry::PublishGbufMdiBisectInfoGlobal(hdr);
            GbufMdiBisectRangeSnapshot empty_rng{};
            empty_rng.total_visible = total_vis;
            StaticMeshRegistry::PublishGbufMdiBisectRangeGlobal(std::move(empty_rng));
            bisect_published_lo_ = 0u;
            bisect_published_hi_ = 0u;
            bisect_range_refresh_ticks_ = 0u;
            bisect_published_valid_ = false;
        }
        if (bisect_pins_mapped_ && StaticMeshRegistry::GetGbufMdiPinCountGlobal() > 0u) {
            const auto pins = StaticMeshRegistry::SnapshotGbufMdiPinsGlobal();
            bisect_pin_count =
                static_cast<u32>(std::min<std::size_t>(pins.size(), kMaxGbufMdiPinnedDraws));
            auto* dst_pins = reinterpret_cast<u32*>(bisect_pins_mapped_ + bisect_pins_slot_off);
            for (u32 p = 0u; p < bisect_pin_count; ++p) {
                dst_pins[p * 2u + 0u] = pins[p].inst_id;
                dst_pins[p * 2u + 1u] = pins[p].mesh_id;
            }
            vmaFlushAllocation(instance.GetAllocator(), bisect_pins_alloc_, bisect_pins_slot_off,
                               static_cast<VkDeviceSize>(bisect_pin_count) * 8u);
        }
    } else if (bisect_was_enabled_) [[unlikely]] {
        bisect_was_enabled_ = false;
        bisect_snapshot_insts_.clear();
        bisect_published_total_ = 0u;
        bisect_published_lo_ = 0u;
        bisect_published_hi_ = 0u;
        bisect_range_refresh_ticks_ = 0u;
        bisect_published_valid_ = false;
        StaticMeshRegistry::ClearGbufMdiPinsGlobal();
        StaticMeshRegistry::PublishGbufMdiBisectInfoGlobal(GbufMdiBisectInfo{});
        StaticMeshRegistry::PublishGbufMdiBisectRangeGlobal(GbufMdiBisectRangeSnapshot{});
    }

    if (BbDrawBisect::g_frame_pass_dump_active.load(std::memory_order_relaxed)) [[unlikely]] {
        char buf[160];
        std::snprintf(buf, sizeof(buf), "inst_count=%u", inst_count);
        BbDrawBisect::RecordFramePassEvent("STATIC_GBUF_MDI", buf);
    }

    if (BbDrawBisect::g_mismatch_scan_active.load(std::memory_order_relaxed)) [[unlikely]] {
        std::vector<u32> scan_insts;
        registry.SnapshotVisibleGbufInstances(cv, ring.entity_state_mapped, inst_count, scan_insts);
        std::vector<std::string> real_lines;
        std::vector<std::string> info_lines;
        static constexpr const char* kStaticTexNames[9] = {
            "Diff0", "Norm0", "Spec0", "Shin0", "Diff1", "Norm1", "Spec1", "Shin1", "Blend"};
        for (u32 si = 0u; si < static_cast<u32>(scan_insts.size()); ++si) {
            const auto info = registry.BuildGbufMdiBisectInfo(
                si + 1u, scan_insts[si], static_cast<u32>(scan_insts.size()),
                ring.entity_state_mapped, scratch_live_mat_srcs_.get(), live_mat_count,
                lset_audit.unique_cnt, bindless, texture_cache_);
            if (!info.valid) {
                continue;
            }
            if (!info.mat_live) {
                char line[256];
                std::snprintf(
                    line, sizeof(line),
                    "[StaticMDI REAL] #%u inst=%u mesh=%u eslot=%u idx=%u mat=%u NOT_LIVE (st=%u ref=%u)",
                    info.selected_ordinal, info.inst_id, info.mesh_id, info.entity_slot,
                    info.index_count, info.mat_id, unsigned(info.mat_slot_state),
                    info.mat_ref_count);
                real_lines.emplace_back(line);
                continue;
            }
            auto check_tex = [&](const char* tname, const GbufMdiBisectTexInfo& t) {
                if (t.slot == 0xFFFFu || (t.slot < kBindlessReservedTextureSlots && t.guest_va == 0u)) {
                    return;
                }
                const bool bad_live = (t.live == 0u);
                const bool bad_rt = (t.is_gpu_rt != 0u);
                const bool bad_lk = (t.lookup_slot != 0xFFFFu && t.lookup_slot != t.slot);
                const bool bad_view = (t.view_match == 0u);
                if (!bad_live && !bad_rt && !bad_lk && !bad_view) {
                    return;
                }
                char line[384];
                const bool is_info_only = (!bad_live && !bad_rt && !bad_lk && bad_view &&
                                           t.same_backing != 0u);
                std::snprintf(
                    line, sizeof(line),
                    "[StaticMDI %s] #%u inst=%u mesh=%u eslot=%u idx=%u mat=%u %s "
                    "slot=%u va=0x%llx %ux%u fmt=%u srgb=%u live=%u rt=%u lk=%u(d=%u) "
                    "tc_n=%u view=%s same_img=%u",
                    is_info_only ? "INFO" : "REAL", info.selected_ordinal, info.inst_id,
                    info.mesh_id, info.entity_slot, info.index_count, info.mat_id, tname,
                    unsigned(t.slot), static_cast<unsigned long long>(t.guest_va), t.width,
                    t.height, t.vk_format, unsigned(t.is_srgb), unsigned(t.live),
                    unsigned(t.is_gpu_rt), unsigned(t.lookup_slot), unsigned(t.lookup_depth),
                    unsigned(t.cache_overlaps),
                    (t.view_match == 0u) ? "MISMATCH" : ((t.view_match == 1u) ? "EQ" : "NA"),
                    unsigned(t.same_backing));
                if (is_info_only) {
                    info_lines.emplace_back(line);
                } else {
                    real_lines.emplace_back(line);
                }
            };
            for (u32 ti = 0u; ti < 9u; ++ti) {
                check_tex(kStaticTexNames[ti], info.mat_tex[ti]);
            }
            check_tex("DOL1", info.dol1_tex);
            check_tex("DOL2", info.dol2_tex);
        }
        BbDrawBisect::RecordMismatchScanStaticMdi(static_cast<u32>(scan_insts.size()),
                                                  std::move(real_lines), std::move(info_lines));
    }

    const GbufCullPushConstants pc_p1{
        .instance_count = inst_count,
        .max_draws_per_bucket = ring.max_draws_per_bucket,
        .bisect_min_inst = bisect_min_inst,
        .bisect_max_inst = bisect_max_inst,
        .phase = 0u,
        .max_candidates = ring.max_phase2_candidates,
        .bisect_pin_count = bisect_pin_count,
    };
    const u32 groups_x = (inst_count + 63u) / 64u;
    const u64 count_bytes = static_cast<u64>(kGbufMdiDrawCountWords) * sizeof(u32);

    // Phase A compute cull strictly outside any RenderPass.
    scheduler.EndRendering();
    if (!hiz_dummy_initialized_) {
        const vk::Image dummy_img = hiz_dummy_image_;
        scheduler.Record([dummy_img](vk::CommandBuffer cmdbuf) {
            const vk::ImageMemoryBarrier2 to_dst{
                .srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                .srcAccessMask = {},
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .image = dummy_img,
                .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .imageMemoryBarrierCount = 1u,
                .pImageMemoryBarriers = &to_dst,
            });
            const vk::ClearColorValue one{std::array<float, 4>{1.0f, 1.0f, 1.0f, 1.0f}};
            const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
            cmdbuf.clearColorImage(dummy_img, vk::ImageLayout::eTransferDstOptimal, &one, 1u, &rng);
            const vk::ImageMemoryBarrier2 to_ro{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = dummy_img,
                .subresourceRange = rng,
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .imageMemoryBarrierCount = 1u,
                .pImageMemoryBarriers = &to_ro,
            });
        });
        hiz_dummy_initialized_ = true;
    }

    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_GBuf_WorldAndChr);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(0x9A720B01ULL, [] { return std::string{"GbufMdi:Cull [VULKAN-NATIVE]"}; });
    }

    const vk::Pipeline cull_pipe = *cull_pipeline_;
    const vk::PipelineLayout cull_layout = *cull_pipe_layout_;
    const vk::Pipeline sort_pipe = *sort_pipeline_;
    const vk::PipelineLayout sort_layout = *sort_pipe_layout_;
    const vk::ImageView p1_hiz_view = use_prev_hiz ? hiz_full_view_ : *hiz_dummy_view_;

    const vk::Buffer bisect_pins_buf = bisect_pins_buf_;
    const bool p1_needs_transfer = need_rb_copy && (!run_phase2_hiz || !can_render_active);

    scheduler.RecordCrumb({.name = "GbufMdi:CullP1"}, [=](vk::CommandBuffer cmdbuf) {
        // Step 4.1c + B2-3 + W4-3: On stationary no-readback frames only zero Phase-1 draw counts
        // `[0..45]` (184 B, skipping `updateBuffer`); otherwise zero full draw_counts + Phase-2 init.
        if (skip_stationary_hiz_and_p2 && !need_rb_copy) {
            cmdbuf.fillBuffer(ring.draw_count_buf, 0u, kNumGbufMdiBuckets * sizeof(u32), 0u);
        } else {
            cmdbuf.fillBuffer(ring.draw_count_buf, 0u, kGbufMdiOffP2DispX * sizeof(u32), 0u);
            std::array<u32, kGbufMdiDrawCountWords - kGbufMdiOffP2DispX> p2_init{};
            p2_init[1] = 1u;
            p2_init[2] = 1u;
            cmdbuf.updateBuffer(ring.draw_count_buf, kGbufMdiOffP2DispX * sizeof(u32),
                                sizeof(p2_init), p2_init.data());
        }
        const vk::BufferMemoryBarrier2 fill_to_comp{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eDrawIndirect,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                             vk::AccessFlagBits2::eShaderStorageWrite |
                             vk::AccessFlagBits2::eIndirectCommandRead,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = ring.draw_count_buf,
            .offset = 0u,
            .size = VK_WHOLE_SIZE,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .bufferMemoryBarrierCount = 1u,
            .pBufferMemoryBarriers = &fill_to_comp,
        });

        const std::array<vk::DescriptorBufferInfo, 13> buf_infos{{
            {mesh_hot_buf, 0u, VK_WHOLE_SIZE},
            {mesh_cold_buf, 0u, VK_WHOLE_SIZE},
            {inst_buf, 0u, VK_WHOLE_SIZE},
            {dg_buf, 0u, VK_WHOLE_SIZE},
            {ring.entity_state_buf, 0u, VK_WHOLE_SIZE},
            {ring.cull_view_buf, 0u, sizeof(GpuGbufCullView)},
            {ring.indirect_cmd_buf, 0u, VK_WHOLE_SIZE},
            {ring.visible_inst_buf, 0u, VK_WHOLE_SIZE},
            {ring.draw_count_buf, 0u, VK_WHOLE_SIZE},
            {ring.phase2_candidates_buf, 0u, VK_WHOLE_SIZE},
            {entity_lod_buf, 0u, VK_WHOLE_SIZE},
            {bisect_pins_buf, bisect_pins_slot_off, kBisectPinsSlotBytes},
            {ring.sort_pairs_buf, 0u, VK_WHOLE_SIZE},
        }};
        const vk::DescriptorImageInfo hiz_info{
            VK_NULL_HANDLE, p1_hiz_view, vk::ImageLayout::eShaderReadOnlyOptimal};
        std::array<vk::WriteDescriptorSet, 14> writes{};
        for (u32 i = 0; i < 10u; ++i) {
            writes[i] = {
                .dstBinding = i,
                .descriptorCount = 1u,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .pBufferInfo = &buf_infos[i],
            };
        }
        writes[10] = {
            .dstBinding = 10u,
            .descriptorCount = 1u,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .pImageInfo = &hiz_info,
        };
        writes[11] = {
            .dstBinding = 11u,
            .descriptorCount = 1u,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .pBufferInfo = &buf_infos[10],
        };
        writes[12] = {
            .dstBinding = 12u,
            .descriptorCount = 1u,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .pBufferInfo = &buf_infos[11],
        };
        writes[13] = {
            .dstBinding = 13u,
            .descriptorCount = 1u,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .pBufferInfo = &buf_infos[12],
        };

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, cull_pipe);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, cull_layout, 0u, writes);
        cmdbuf.pushConstants(cull_layout, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pc_p1),
                             &pc_p1);
        cmdbuf.dispatch(groups_x, 1u, 1u);

        if (can_render_active) {
            // Wave 5: Make Phase-1 `sort_pairs` and `draw_counts` visible to `GbufMdi:Sort`
            // (and make `draw_counts` visible to DrawIndirect / optional readback copy).
            const std::array<vk::BufferMemoryBarrier2, 2> cull_to_sort{{
                {
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .buffer = ring.sort_pairs_buf,
                    .offset = 0u,
                    .size = VK_WHOLE_SIZE,
                },
                {
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                    vk::PipelineStageFlagBits2::eDrawIndirect |
                                    (p1_needs_transfer ? vk::PipelineStageFlagBits2::eTransfer
                                                       : vk::PipelineStageFlagBits2{}),
                    .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                                     vk::AccessFlagBits2::eIndirectCommandRead |
                                     (p1_needs_transfer ? vk::AccessFlagBits2::eTransferRead
                                                        : vk::AccessFlagBits2{}),
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .buffer = ring.draw_count_buf,
                    .offset = 0u,
                    .size = VK_WHOLE_SIZE,
                },
            }};
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .bufferMemoryBarrierCount = static_cast<u32>(cull_to_sort.size()),
                .pBufferMemoryBarriers = cull_to_sort.data(),
            });
        } else if (p1_needs_transfer) {
            const vk::BufferMemoryBarrier2 cull_to_rb{
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = ring.draw_count_buf,
                .offset = 0u,
                .size = VK_WHOLE_SIZE,
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .bufferMemoryBarrierCount = 1u,
                .pBufferMemoryBarriers = &cull_to_rb,
            });
            const vk::BufferCopy rb_copy{
                .srcOffset = 0u,
                .dstOffset = ring.draw_count_readback_offset,
                .size = count_bytes,
            };
            cmdbuf.copyBuffer(ring.draw_count_buf, ring.draw_count_readback_buf, 1u, &rb_copy);
            const vk::BufferMemoryBarrier2 rb_to_host{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                .dstAccessMask = vk::AccessFlagBits2::eHostRead,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = ring.draw_count_readback_buf,
                .offset = ring.draw_count_readback_offset,
                .size = count_bytes,
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .bufferMemoryBarrierCount = 1u,
                .pBufferMemoryBarriers = &rb_to_host,
            });
        }
    });

    if (can_render_active) {
        GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_GBuf_WorldAndChr);
        if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
            prof->Mark(0x9A720B09ULL, [] { return std::string{"GbufMdi:Sort [VULKAN-NATIVE]"}; });
        }
        const GbufSortPushConstants pc_sort{
            .max_draws_per_bucket = ring.max_draws_per_bucket,
            .num_buckets = kNumGbufMdiBuckets,
            .draw_count_base = 0u,
        };
        scheduler.RecordCrumb({.name = "GbufMdi:SortP1"}, [=](vk::CommandBuffer cmdbuf) {
            const std::array<vk::DescriptorBufferInfo, 6> sort_bufs{{
                {mesh_hot_buf, 0u, VK_WHOLE_SIZE},
                {inst_buf, 0u, VK_WHOLE_SIZE},
                {ring.draw_count_buf, 0u, VK_WHOLE_SIZE},
                {ring.sort_pairs_buf, 0u, VK_WHOLE_SIZE},
                {ring.indirect_cmd_buf, 0u, VK_WHOLE_SIZE},
                {ring.visible_inst_buf, 0u, VK_WHOLE_SIZE},
            }};
            std::array<vk::WriteDescriptorSet, 6> sort_writes{};
            for (u32 i = 0u; i < 6u; ++i) {
                sort_writes[i] = {
                    .dstBinding = i,
                    .descriptorCount = 1u,
                    .descriptorType = vk::DescriptorType::eStorageBuffer,
                    .pBufferInfo = &sort_bufs[i],
                };
            }
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, sort_pipe);
            cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, sort_layout, 0u,
                                        sort_writes);
            cmdbuf.pushConstants(sort_layout, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pc_sort),
                                 &pc_sort);
            cmdbuf.dispatch(kNumGbufMdiBuckets, 1u, 1u);

            const std::array<vk::BufferMemoryBarrier2, 2> sort_to_draw{{
                {
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eDrawIndirect,
                    .dstAccessMask = vk::AccessFlagBits2::eIndirectCommandRead,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .buffer = ring.indirect_cmd_buf,
                    .offset = 0u,
                    .size = VK_WHOLE_SIZE,
                },
                {
                    .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                    .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eVertexShader,
                    .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .buffer = ring.visible_inst_buf,
                    .offset = 0u,
                    .size = VK_WHOLE_SIZE,
                },
            }};
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .bufferMemoryBarrierCount = static_cast<u32>(sort_to_draw.size()),
                .pBufferMemoryBarriers = sort_to_draw.data(),
            });
            if (!run_phase2_hiz && need_rb_copy) {
                const vk::BufferCopy rb_copy{
                    .srcOffset = 0u,
                    .dstOffset = ring.draw_count_readback_offset,
                    .size = count_bytes,
                };
                cmdbuf.copyBuffer(ring.draw_count_buf, ring.draw_count_readback_buf, 1u, &rb_copy);
                const vk::BufferMemoryBarrier2 rb_to_host{
                    .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                    .dstAccessMask = vk::AccessFlagBits2::eHostRead,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .buffer = ring.draw_count_readback_buf,
                    .offset = ring.draw_count_readback_offset,
                    .size = count_bytes,
                };
                cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                    .bufferMemoryBarrierCount = 1u,
                    .pBufferMemoryBarriers = &rb_to_host,
                });
            }
        });
    }

    // Phase B: Active 6-MRT / 7-MRT G-Buffer MDI Rendering (`1L` + `2LAlb` + `2LFull` + `Cutout1L`
    // + Near < 16 m) with optional Two-Phase Forward-Z Max-Z Hi-Z Occlusion Culling.
    bool did_render_active = false;
    if (can_render_active && entity_cold_buf && ring.frame_ubo_buf && bindless.DescriptorSet() &&
        gfx_set1_empty_set_) {
        const vk::Buffer mega_u16 = registry.IndexMegaBufferU16();
        const vk::Buffer mega_u32 = registry.IndexMegaBufferU32();
        const bool has_u32 = registry.HasU32Meshes() && static_cast<bool>(mega_u32);
        const vk::PipelineLayout gfx_layout = *gfx_pipe_layout_;
        const vk::DescriptorSet gfx_set1_empty_set = gfx_set1_empty_set_;
        const vk::DescriptorSet bindless_set2 = bindless.DescriptorSet();
        const GfxPipeSet& gset = gfx_pipe_sets_[want_depth_prepass ? 1u : 0u];
        const GfxPipeSet& gset_direct = gfx_pipe_sets_[0u];
        const vk::Pipeline p_depth_back = gset.depth_back ? *gset.depth_back : vk::Pipeline{};
        const vk::Pipeline p_depth_none = gset.depth_none ? *gset.depth_none : vk::Pipeline{};
        const bool use_depth_prepass =
            want_depth_prepass && static_cast<bool>(p_depth_back) &&
            static_cast<bool>(p_depth_none);
        const bool p2_direct_ready =
            gset_direct.ready && gset_direct.p1l_back && gset_direct.p1l_none &&
            gset_direct.p2l_alb_back && gset_direct.p2l_alb_none &&
            gset_direct.p2l_full_back && gset_direct.p2l_full_none &&
            gset_direct.cutout_1l_back && gset_direct.cutout_1l_none;
        const vk::Image depth_img = render_targets->depth_image;
        const vk::ImageLayout depth_layout = render_targets->depth_layout;
        const vk::ImageAspectFlags depth_aspect_mask = render_targets->depth_aspect_mask;
        const u32 depth_base_layer = render_targets->depth_base_layer;
        const u32 w = render_targets->width;
        const u32 h = render_targets->height;
        const float jitter_x = render_targets->jitter[0];
        const float jitter_y = render_targets->jitter[1];
        const u32 s_ref = render_targets->stencil_ref;
        const u32 s_cmask = render_targets->stencil_compare_mask;
        const u32 s_wmask = render_targets->stencil_write_mask;
        const u32 max_draws = ring.max_draws_per_bucket;

        auto emit_gbuf_depth_prepass = [&](const RenderState& depth_rs, u64 count_base_bytes,
                                           u64 prof_key, const char* prof_label) {
            GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_GBuf_WorldAndChr);
            if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
                prof->Mark(prof_key, [prof_label] { return std::string{prof_label}; });
            }

            scheduler.BeginRendering(depth_rs);
            scheduler.RecordCrumb({.name = prof_label}, [=](vk::CommandBuffer cmdbuf) {
                const vk::Viewport vp{jitter_x, static_cast<float>(h) + jitter_y,
                                      static_cast<float>(w), -static_cast<float>(h), 0.0f, 1.0f};
                const vk::Rect2D sc{{0, 0}, {w, h}};
                cmdbuf.setViewport(0u, 1u, &vp);
                cmdbuf.setScissor(0u, 1u, &sc);

                const std::array<vk::DescriptorBufferInfo, 6> gfx_bufs{{
                    {mesh_hot_buf, 0u, VK_WHOLE_SIZE},
                    {mesh_cold_buf, 0u, VK_WHOLE_SIZE},
                    {inst_buf, 0u, VK_WHOLE_SIZE},
                    {ring.visible_inst_buf, 0u, VK_WHOLE_SIZE},
                    {entity_cold_buf, 0u, VK_WHOLE_SIZE},
                    {ring.frame_ubo_buf, 0u, sizeof(GpuGbufFrameUbo)},
                }};
                std::array<vk::WriteDescriptorSet, 6> gfx_writes{};
                for (u32 i = 0; i < 6u; ++i) {
                    gfx_writes[i] = {
                        .dstBinding = i,
                        .descriptorCount = 1u,
                        .descriptorType = (i == 5u) ? vk::DescriptorType::eUniformBuffer
                                                    : vk::DescriptorType::eStorageBuffer,
                        .pBufferInfo = &gfx_bufs[i],
                    };
                }
                cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, gfx_layout, 0u,
                                            gfx_writes);

                auto issue_bucket = [&](u32 bucket_id) {
                    const u64 cmd_off =
                        static_cast<u64>(bucket_id) * max_draws * sizeof(GpuIndirectDrawCmd);
                    const u64 cnt_off = count_base_bytes + static_cast<u64>(bucket_id) * sizeof(u32);
                    cmdbuf.drawIndexedIndirectCount(ring.indirect_cmd_buf, cmd_off,
                                                    ring.draw_count_buf, cnt_off, max_draws,
                                                    sizeof(GpuIndirectDrawCmd));
                };

                // Opaque buckets ONLY (Cutout1L alpha-test runs in the color pass with eLessOrEqual).
                // Wave 5: Issue all 6 logarithmic Front-to-Back bands (<10, 10..18, 18..30, 30..50,
                // 50..90, >=90 m), each internally sorted Front-to-Back by `gbuf_sort.comp`.
                constexpr std::array<u32, 6> kOpaqueBandBases = {16u, 22u, 28u, 34u, 40u, 0u};
                if (!has_u32) {
                    if (mega_u16) {
                        cmdbuf.bindIndexBuffer(mega_u16, 0u, vk::IndexType::eUint16);
                        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_depth_back);
                        for (u32 base : kOpaqueBandBases) {
                            issue_bucket(base + 0u);
                            issue_bucket(base + 2u);
                            issue_bucket(base + 4u);
                        }
                        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_depth_none);
                        for (u32 base : kOpaqueBandBases) {
                            issue_bucket(base + 1u);
                            issue_bucket(base + 3u);
                            issue_bucket(base + 5u);
                        }
                    }
                } else {
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_depth_back);
                    if (mega_u16) {
                        cmdbuf.bindIndexBuffer(mega_u16, 0u, vk::IndexType::eUint16);
                        for (u32 base : kOpaqueBandBases) {
                            issue_bucket(base + 0u);
                            issue_bucket(base + 2u);
                            issue_bucket(base + 4u);
                        }
                    }
                    cmdbuf.bindIndexBuffer(mega_u32, 0u, vk::IndexType::eUint32);
                    issue_bucket(8u);
                    issue_bucket(10u);
                    issue_bucket(12u);

                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_depth_none);
                    if (mega_u16) {
                        cmdbuf.bindIndexBuffer(mega_u16, 0u, vk::IndexType::eUint16);
                        for (u32 base : kOpaqueBandBases) {
                            issue_bucket(base + 1u);
                            issue_bucket(base + 3u);
                            issue_bucket(base + 5u);
                        }
                    }
                    cmdbuf.bindIndexBuffer(mega_u32, 0u, vk::IndexType::eUint32);
                    issue_bucket(9u);
                    issue_bucket(11u);
                    issue_bucket(13u);
                }
            });
            scheduler.EndRendering();

            // Explicit Sync2 depth write -> depth read/write barrier before Color G-Buffer pass
            // (`eEqual` opaque shading + `eLessOrEqual` cutout shading).
            scheduler.Record([depth_img, depth_layout, depth_aspect_mask,
                              depth_base_layer](vk::CommandBuffer cmdbuf) {
                if (depth_img && depth_layout != vk::ImageLayout::eUndefined) {
                    const vk::ImageMemoryBarrier2 depth_barrier{
                        .srcStageMask = vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                        vk::PipelineStageFlagBits2::eLateFragmentTests,
                        .srcAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
                        .dstStageMask = vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                        vk::PipelineStageFlagBits2::eLateFragmentTests,
                        .dstAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                         vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
                        .oldLayout = depth_layout,
                        .newLayout = depth_layout,
                        .image = depth_img,
                        .subresourceRange = {depth_aspect_mask, 0u, 1u, depth_base_layer, 1u},
                    };
                    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                        .imageMemoryBarrierCount = 1u,
                        .pImageMemoryBarriers = &depth_barrier,
                    });
                } else {
                    const vk::MemoryBarrier2 depth_barrier{
                        .srcStageMask = vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                        vk::PipelineStageFlagBits2::eLateFragmentTests,
                        .srcAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
                        .dstStageMask = vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                        vk::PipelineStageFlagBits2::eLateFragmentTests,
                        .dstAccessMask = vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                         vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
                    };
                    cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                        .memoryBarrierCount = 1u,
                        .pMemoryBarriers = &depth_barrier,
                    });
                }
            });
        };

        auto emit_gbuf_draw_pass = [&](const RenderState& rs, u64 count_base_bytes, u64 prof_key,
                                       const char* prof_label, const GfxPipeSet& draw_gset,
                                       GbufMdiInlineOverlay* overlay) {
            const vk::Pipeline p_1l_back = *draw_gset.p1l_back;
            const vk::Pipeline p_1l_none = *draw_gset.p1l_none;
            const vk::Pipeline p_2l_alb_back = *draw_gset.p2l_alb_back;
            const vk::Pipeline p_2l_alb_none = *draw_gset.p2l_alb_none;
            const vk::Pipeline p_2l_full_back = *draw_gset.p2l_full_back;
            const vk::Pipeline p_2l_full_none = *draw_gset.p2l_full_none;
            const vk::Pipeline p_cutout_1l_back = *draw_gset.cutout_1l_back;
            const vk::Pipeline p_cutout_1l_none = *draw_gset.cutout_1l_none;

            GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_GBuf_WorldAndChr);
            if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
                prof->Mark(prof_key, [prof_label] { return std::string{prof_label}; });
            }

            scheduler.BeginRendering(rs);
            scheduler.RecordCrumb({.name = prof_label}, [=](vk::CommandBuffer cmdbuf) {
                // Exact PS4 GCN Y-flipped viewport (`height = -h`, paired with `FrontFace::eCounterClockwise`)
                // plus exact temporal-upscaler sub-pixel jitter (matches `raster_state.cpp:285-288`).
                const vk::Viewport vp{jitter_x, static_cast<float>(h) + jitter_y,
                                      static_cast<float>(w), -static_cast<float>(h), 0.0f, 1.0f};
                const vk::Rect2D sc{{0, 0}, {w, h}};
                cmdbuf.setViewport(0u, 1u, &vp);
                cmdbuf.setScissor(0u, 1u, &sc);
                cmdbuf.setStencilCompareMask(vk::StencilFaceFlagBits::eFrontAndBack, s_cmask);
                cmdbuf.setStencilWriteMask(vk::StencilFaceFlagBits::eFrontAndBack, s_wmask);
                cmdbuf.setStencilReference(vk::StencilFaceFlagBits::eFrontAndBack, s_ref);

                // Strictly bind descriptors in ascending set order 0 -> 1 -> 2 per Vulkan Spec §14.2.2:
                // pushing Set 0 with a new incompatible `gfx_layout` disturbs higher sets, so Set 0
                // MUST be pushed BEFORE binding Set 1 (reserved empty CharMV) + Set 2 (Bindless).
                const std::array<vk::DescriptorBufferInfo, 6> gfx_bufs{{
                    {mesh_hot_buf, 0u, VK_WHOLE_SIZE},
                    {mesh_cold_buf, 0u, VK_WHOLE_SIZE},
                    {inst_buf, 0u, VK_WHOLE_SIZE},
                    {ring.visible_inst_buf, 0u, VK_WHOLE_SIZE},
                    {entity_cold_buf, 0u, VK_WHOLE_SIZE},
                    {ring.frame_ubo_buf, 0u, sizeof(GpuGbufFrameUbo)},
                }};
                std::array<vk::WriteDescriptorSet, 6> gfx_writes{};
                for (u32 i = 0; i < 6u; ++i) {
                    gfx_writes[i] = {
                        .dstBinding = i,
                        .descriptorCount = 1u,
                        .descriptorType = (i == 5u) ? vk::DescriptorType::eUniformBuffer
                                                    : vk::DescriptorType::eStorageBuffer,
                        .pBufferInfo = &gfx_bufs[i],
                    };
                }
                cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, gfx_layout, 0u,
                                            gfx_writes);
                const std::array<vk::DescriptorSet, 2> sets12 = {gfx_set1_empty_set, bindless_set2};
                cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, gfx_layout, 1u, sets12,
                                          {});

                auto issue_bucket = [&](u32 bucket_id) {
                    const u64 cmd_off =
                        static_cast<u64>(bucket_id) * max_draws * sizeof(GpuIndirectDrawCmd);
                    const u64 cnt_off = count_base_bytes + static_cast<u64>(bucket_id) * sizeof(u32);
                    cmdbuf.drawIndexedIndirectCount(ring.indirect_cmd_buf, cmd_off,
                                                    ring.draw_count_buf, cnt_off, max_draws,
                                                    sizeof(GpuIndirectDrawCmd));
                };

                // Wave 5: Global 6-Band Logarithmic Front-to-Back Early-Z across ALL opaque PSOs
                // (<10m, 10..18m, 18..30m, 30..50m, 50..90m, >=90m), with every bucket internally
                // sorted Front-to-Back in LDS by `gbuf_sort.comp` -> Cutout1L STRICTLY LAST!
                auto emit_u16_opaque_band = [&](u32 base) {
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_1l_back);
                    issue_bucket(base + 0u);
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_1l_none);
                    issue_bucket(base + 1u);
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_2l_alb_back);
                    issue_bucket(base + 2u);
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_2l_alb_none);
                    issue_bucket(base + 3u);
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_2l_full_back);
                    issue_bucket(base + 4u);
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_2l_full_none);
                    issue_bucket(base + 5u);
                };

                if (mega_u16) {
                    cmdbuf.bindIndexBuffer(mega_u16, 0u, vk::IndexType::eUint16);
                    emit_u16_opaque_band(16u); // Band 0: < 10 m
                    emit_u16_opaque_band(22u); // Band 1: 10..18 m
                    emit_u16_opaque_band(28u); // Band 2: 18..30 m
                    emit_u16_opaque_band(34u); // Band 3: 30..50 m
                    emit_u16_opaque_band(40u); // Band 4: 50..90 m
                    emit_u16_opaque_band(0u);  // Band 5: >= 90 m
                }
                if (has_u32) {
                    cmdbuf.bindIndexBuffer(mega_u32, 0u, vk::IndexType::eUint32);
                    emit_u16_opaque_band(8u);  // u32 opaque (typically ~8 draws/f)
                }
                // Cutout1L strictly LAST so all opaque bands reject occluded foliage/grate pixels.
                if (mega_u16) {
                    cmdbuf.bindIndexBuffer(mega_u16, 0u, vk::IndexType::eUint16);
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_cutout_1l_back);
                    issue_bucket(6u);
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_cutout_1l_none);
                    issue_bucket(7u);
                }
                if (has_u32) {
                    cmdbuf.bindIndexBuffer(mega_u32, 0u, vk::IndexType::eUint32);
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_cutout_1l_back);
                    issue_bucket(14u);
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_cutout_1l_none);
                    issue_bucket(15u);
                }
            });
            // B6-3: Record Skinned G-Buffer MDI inline inside the SAME open Dynamic Rendering
            // pass (zero EndRendering/BeginRendering break, zero ROP flush)!
            if (overlay && overlay->record_fn) {
                overlay->record_fn(overlay->ctx);
                overlay->executed = true;
            }
            scheduler.EndRendering();
        };

        // Only attach `inline_overlay` directly onto Phase 1 when `RecordHiZBuild` will NOT run
        // right after Phase 1 (so moving skinned characters never pollute the static Hi-Z pyramid).
        GbufMdiInlineOverlay* p1_overlay =
            (!hiz_active || skip_stationary_hiz_and_p2) ? inline_overlay : nullptr;

        // 1. Phase 1 Draw (all frustum-visible geometry not occluded by prev-frame Hi-Z).
        if (use_depth_prepass) {
            const RenderState p1_depth_rs =
                MakeGbufMdiDepthPrepassRenderState(render_targets->render_state);
            const RenderState p1_color_rs =
                MakeGbufMdiColorAfterDepthPrepassRenderState(render_targets->render_state);
            emit_gbuf_depth_prepass(p1_depth_rs, 0u, 0x9A720B07ULL,
                                    "GbufMdi:DepthPrePass [VULKAN-NATIVE]");
            emit_gbuf_draw_pass(p1_color_rs, 0u, 0x9A720B02ULL,
                                "GbufMdi:Draw (1L+2LAlb+2LFull+Cutout) [VULKAN-NATIVE]", gset,
                                p1_overlay);
        } else {
            emit_gbuf_draw_pass(render_targets->render_state, 0u, 0x9A720B02ULL,
                                "GbufMdi:Draw (1L+2LAlb+2LFull+Cutout) [VULKAN-NATIVE]", gset,
                                p1_overlay);
        }
        did_render_active = true;

        // 2. Two-Phase Hi-Z: on stationary camera frames (`skip_stationary_hiz_and_p2`), reuse
        //    existing `hiz_pyramid_` directly (0 mid-GBuf D32S8 transition, 0 HiZBuild, 0 CullP2,
        //    0 empty DrawP2!) while still running `RecordPointLightHiZCull` on the valid pyramid.
        if (hiz_active) {
            if (skip_stationary_hiz_and_p2) {
                RecordPointLightHiZCull(frame, cur_eye, /*hiz_rebuilt_this_frame=*/false);
                ++prev_hiz_stationary_streak_;
            } else {
                ++hiz_build_gen_;
                RecordHiZBuild(render_targets->depth_image, render_targets->depth_sampled_view,
                               render_targets->depth_layout, render_targets->depth_aspect_mask,
                               render_targets->depth_base_layer, w, h, 0x9A720B03ULL,
                               "GbufMdi:HiZBuild [VULKAN-NATIVE]");
                RecordPointLightHiZCull(frame, cur_eye, /*hiz_rebuilt_this_frame=*/true);

                if (use_prev_hiz) {
                    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_GBuf_WorldAndChr);
                    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
                        prof->Mark(0x9A720B04ULL,
                                   [] { return std::string{"GbufMdi:CullP2 [VULKAN-NATIVE]"}; });
                    }

                    const vk::ImageView p2_hiz_view = hiz_full_view_;
                    const GbufCullPushConstants pc_p2{
                        .instance_count = inst_count,
                        .max_draws_per_bucket = ring.max_draws_per_bucket,
                        .bisect_min_inst = bisect_min_inst,
                        .bisect_max_inst = bisect_max_inst,
                        .phase = 1u,
                        .max_candidates = ring.max_phase2_candidates,
                        .bisect_pin_count = 0u,
                    };

                    scheduler.RecordCrumb({.name = "GbufMdi:CullP2"}, [=](vk::CommandBuffer cmdbuf) {
                        const std::array<vk::MemoryBarrier2, 2> pre_p2_barriers{{
                            {
                                .srcStageMask = vk::PipelineStageFlagBits2::eDrawIndirect |
                                                vk::PipelineStageFlagBits2::eVertexShader,
                                .srcAccessMask = {},
                                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                            },
                            {
                                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                                .dstStageMask = vk::PipelineStageFlagBits2::eDrawIndirect |
                                                vk::PipelineStageFlagBits2::eComputeShader,
                                .dstAccessMask = vk::AccessFlagBits2::eIndirectCommandRead |
                                                 vk::AccessFlagBits2::eShaderStorageRead |
                                                 vk::AccessFlagBits2::eShaderStorageWrite,
                            },
                        }};
                        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                            .memoryBarrierCount = static_cast<u32>(pre_p2_barriers.size()),
                            .pMemoryBarriers = pre_p2_barriers.data(),
                        });

                        const std::array<vk::DescriptorBufferInfo, 13> p2_bufs{{
                            {mesh_hot_buf, 0u, VK_WHOLE_SIZE},
                            {mesh_cold_buf, 0u, VK_WHOLE_SIZE},
                            {inst_buf, 0u, VK_WHOLE_SIZE},
                            {dg_buf, 0u, VK_WHOLE_SIZE},
                            {ring.entity_state_buf, 0u, VK_WHOLE_SIZE},
                            {ring.cull_view_buf, ring.cull_view_p2_offset, sizeof(GpuGbufCullView)},
                            {ring.indirect_cmd_buf, 0u, VK_WHOLE_SIZE},
                            {ring.visible_inst_buf, 0u, VK_WHOLE_SIZE},
                            {ring.draw_count_buf, 0u, VK_WHOLE_SIZE},
                            {ring.phase2_candidates_buf, 0u, VK_WHOLE_SIZE},
                            {entity_lod_buf, 0u, VK_WHOLE_SIZE},
                            {bisect_pins_buf, bisect_pins_slot_off, kBisectPinsSlotBytes},
                            {ring.sort_pairs_buf, 0u, VK_WHOLE_SIZE},
                        }};
                        const vk::DescriptorImageInfo p2_hiz_info{
                            VK_NULL_HANDLE, p2_hiz_view, vk::ImageLayout::eShaderReadOnlyOptimal};
                        std::array<vk::WriteDescriptorSet, 14> p2_writes{};
                        for (u32 i = 0; i < 10u; ++i) {
                            p2_writes[i] = {
                                .dstBinding = i,
                                .descriptorCount = 1u,
                                .descriptorType = vk::DescriptorType::eStorageBuffer,
                                .pBufferInfo = &p2_bufs[i],
                            };
                        }
                        p2_writes[10] = {
                            .dstBinding = 10u,
                            .descriptorCount = 1u,
                            .descriptorType = vk::DescriptorType::eSampledImage,
                            .pImageInfo = &p2_hiz_info,
                        };
                        p2_writes[11] = {
                            .dstBinding = 11u,
                            .descriptorCount = 1u,
                            .descriptorType = vk::DescriptorType::eStorageBuffer,
                            .pBufferInfo = &p2_bufs[10],
                        };
                        p2_writes[12] = {
                            .dstBinding = 12u,
                            .descriptorCount = 1u,
                            .descriptorType = vk::DescriptorType::eStorageBuffer,
                            .pBufferInfo = &p2_bufs[11],
                        };
                        p2_writes[13] = {
                            .dstBinding = 13u,
                            .descriptorCount = 1u,
                            .descriptorType = vk::DescriptorType::eStorageBuffer,
                            .pBufferInfo = &p2_bufs[12],
                        };

                        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, cull_pipe);
                        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, cull_layout, 0u,
                                                    p2_writes);
                        cmdbuf.pushConstants(cull_layout, vk::ShaderStageFlagBits::eCompute, 0u,
                                             sizeof(pc_p2), &pc_p2);
                        cmdbuf.dispatchIndirect(ring.draw_count_buf,
                                                kGbufMdiOffP2DispX * sizeof(u32));

                        const std::array<vk::BufferMemoryBarrier2, 2> cull2_to_sort2{{
                            {
                                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .buffer = ring.sort_pairs_buf,
                                .offset = 0u,
                                .size = VK_WHOLE_SIZE,
                            },
                            {
                                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader |
                                                vk::PipelineStageFlagBits2::eDrawIndirect |
                                                (need_rb_copy ? vk::PipelineStageFlagBits2::eTransfer
                                                              : vk::PipelineStageFlagBits2{}),
                                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                                                 vk::AccessFlagBits2::eIndirectCommandRead |
                                                 (need_rb_copy ? vk::AccessFlagBits2::eTransferRead
                                                               : vk::AccessFlagBits2{}),
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .buffer = ring.draw_count_buf,
                                .offset = 0u,
                                .size = VK_WHOLE_SIZE,
                            },
                        }};
                        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                            .bufferMemoryBarrierCount = static_cast<u32>(cull2_to_sort2.size()),
                            .pBufferMemoryBarriers = cull2_to_sort2.data(),
                        });

                        const GbufSortPushConstants pc_sort_p2{
                            .max_draws_per_bucket = ring.max_draws_per_bucket,
                            .num_buckets = kNumGbufMdiBuckets,
                            .draw_count_base = kGbufMdiOffP2Draws,
                        };
                        const std::array<vk::DescriptorBufferInfo, 6> sort2_bufs{{
                            {mesh_hot_buf, 0u, VK_WHOLE_SIZE},
                            {inst_buf, 0u, VK_WHOLE_SIZE},
                            {ring.draw_count_buf, 0u, VK_WHOLE_SIZE},
                            {ring.sort_pairs_buf, 0u, VK_WHOLE_SIZE},
                            {ring.indirect_cmd_buf, 0u, VK_WHOLE_SIZE},
                            {ring.visible_inst_buf, 0u, VK_WHOLE_SIZE},
                        }};
                        std::array<vk::WriteDescriptorSet, 6> sort2_writes{};
                        for (u32 i = 0u; i < 6u; ++i) {
                            sort2_writes[i] = {
                                .dstBinding = i,
                                .descriptorCount = 1u,
                                .descriptorType = vk::DescriptorType::eStorageBuffer,
                                .pBufferInfo = &sort2_bufs[i],
                            };
                        }
                        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, sort_pipe);
                        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, sort_layout, 0u,
                                                    sort2_writes);
                        cmdbuf.pushConstants(sort_layout, vk::ShaderStageFlagBits::eCompute, 0u,
                                             sizeof(pc_sort_p2), &pc_sort_p2);
                        cmdbuf.dispatch(kNumGbufMdiBuckets, 1u, 1u);

                        const std::array<vk::BufferMemoryBarrier2, 2> p2_to_draw{{
                            {
                                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                                .dstStageMask = vk::PipelineStageFlagBits2::eDrawIndirect,
                                .dstAccessMask = vk::AccessFlagBits2::eIndirectCommandRead,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .buffer = ring.indirect_cmd_buf,
                                .offset = 0u,
                                .size = VK_WHOLE_SIZE,
                            },
                            {
                                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                                .dstStageMask = vk::PipelineStageFlagBits2::eVertexShader,
                                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .buffer = ring.visible_inst_buf,
                                .offset = 0u,
                                .size = VK_WHOLE_SIZE,
                            },
                        }};
                        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                            .bufferMemoryBarrierCount = static_cast<u32>(p2_to_draw.size()),
                            .pBufferMemoryBarriers = p2_to_draw.data(),
                        });

                        if (need_rb_copy) {
                            const vk::BufferCopy rb_copy{
                                .srcOffset = 0u,
                                .dstOffset = ring.draw_count_readback_offset,
                                .size = count_bytes,
                            };
                            cmdbuf.copyBuffer(ring.draw_count_buf, ring.draw_count_readback_buf, 1u,
                                              &rb_copy);
                            const vk::BufferMemoryBarrier2 rb_to_host{
                                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                                .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                                .dstAccessMask = vk::AccessFlagBits2::eHostRead,
                                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                                .buffer = ring.draw_count_readback_buf,
                                .offset = ring.draw_count_readback_offset,
                                .size = count_bytes,
                            };
                            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                                .bufferMemoryBarrierCount = 1u,
                                .pBufferMemoryBarriers = &rb_to_host,
                            });
                        }
                    });

                    // B6-3: Merge Phase 2 disoccluded static draws + Skinned G-Buffer MDI into ONE
                    // single Dynamic Rendering pass even while actively turning the camera!
                    const RenderState phase2_rs =
                        MakeGbufMdiPhase2RenderState(render_targets->render_state);
                    constexpr u64 kP2CountBaseBytes = kGbufMdiOffP2Draws * sizeof(u32);
                    if (use_depth_prepass && !p2_direct_ready) {
                        const RenderState p2_depth_rs =
                            MakeGbufMdiDepthPrepassRenderState(phase2_rs);
                        const RenderState p2_color_rs =
                            MakeGbufMdiColorAfterDepthPrepassRenderState(phase2_rs);
                        emit_gbuf_depth_prepass(p2_depth_rs, kP2CountBaseBytes, 0x9A720B08ULL,
                                                "GbufMdi:DepthPrePassP2 [VULKAN-NATIVE]");
                        emit_gbuf_draw_pass(p2_color_rs, kP2CountBaseBytes, 0x9A720B05ULL,
                                            "GbufMdi:DrawP2 (Disoccluded) [VULKAN-NATIVE]", gset,
                                            inline_overlay);
                    } else {
                        emit_gbuf_draw_pass(phase2_rs, kP2CountBaseBytes, 0x9A720B05ULL,
                                            "GbufMdi:DrawP2 (Disoccluded) [VULKAN-NATIVE]",
                                            p2_direct_ready ? gset_direct : gset, inline_overlay);
                    }
                }

                std::memcpy(prev_vp_row0_.data(), frame.vp_row0, 16u);
                std::memcpy(prev_vp_row1_.data(), frame.vp_row1, 16u);
                std::memcpy(prev_vp_row2_.data(), frame.vp_row2, 16u);
                std::memcpy(prev_vp_row3_.data(), frame.vp_row3, 16u);
                prev_eye_xyz_ = cur_eye;
                prev_hiz_src_w_ = w;
                prev_hiz_src_h_ = h;
                prev_hiz_proxy_active_ = target_audit.proxy_active;
                prev_hiz_inst_count_ = inst_count;
                prev_hiz_state_hash_ = cur_state_hash;
                prev_hiz_flip_ = cur_flip;
                prev_hiz_stationary_streak_ = 0u;
                prev_hiz_valid_ = true;
            }
        }

        ++stats_.frames_rendered;
    }

    if (!did_render_active) {
        prev_hiz_valid_ = false;
        stats_.last_hiz_active = false;
        if (use_prev_hiz && need_rb_copy) {
            scheduler.Record([=](vk::CommandBuffer cmdbuf) {
                const vk::BufferCopy rb_copy{
                    .srcOffset = 0u,
                    .dstOffset = ring.draw_count_readback_offset,
                    .size = count_bytes,
                };
                cmdbuf.copyBuffer(ring.draw_count_buf, ring.draw_count_readback_buf, 1u, &rb_copy);
                const vk::BufferMemoryBarrier2 rb_to_host{
                    .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                    .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                    .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                    .dstAccessMask = vk::AccessFlagBits2::eHostRead,
                    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                    .buffer = ring.draw_count_readback_buf,
                    .offset = ring.draw_count_readback_offset,
                    .size = count_bytes,
                };
                cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                    .bufferMemoryBarrierCount = 1u,
                    .pBufferMemoryBarriers = &rb_to_host,
                });
            });
        }
    }

    registry.MarkGbufCullRingSlotUsed(ring.ring_idx, scheduler.CurrentTick(),
                                      did_render_active && use_prev_hiz, need_rb_copy);
    ++stats_.frames_culled;

    MaybeLogCbAuditOnce(frame, target_audit);
    MaybeLogLegacyTexProbeOnce();
    MaybeLogPeriodicStats();
    return true;
}

void VkGbufMdiPass::LogCbAuditLine(const char* tag, const GbufMdiFrameSubmit& frame,
                                   const GbufMdiTargetAudit& target_audit,
                                   const EntityGbufColdAuditSample* pre_ec,
                                   const BindlessMaterialCbAuditSample* pre_mc) {
    const auto ec = pre_ec ? *pre_ec : registry.SnapshotEntityGbufColdAudit();
    const auto mc = pre_mc ? *pre_mc : bindless.SnapshotMaterialCbAudit();
    const auto skip_stats = StaticMeshRegistry::SnapshotGbufLegacySkipStatsGlobal();
    const auto tex_probe = StaticMeshRegistry::SnapshotLegacyGbufTexProbeGlobal();

    const auto& sc = ec.sample_cold;
    const auto& s1 = mc.sample_1l;
    const auto& s2 = mc.sample_2l_alb;
    const auto& k1 = mc.sample_1l_key;
    const auto& k2 = mc.sample_2l_alb_key;
    const auto& m1 = mc.sample_1l_slot0_meta;
    const auto& m2 = mc.sample_2l_slot0_meta;
    std::fprintf(
        stderr,
        "[VkGbufMdiPass][%s] pass=0x%x view=%u eye=(%.2f,%.2f,%.2f) screen=%.0fx%.0f "
        "tgt=%ux%u(base=%ux%u proxy=%u mrt=0x%x motion=%u depth=%d stencil=%d) "
        "z_func=%u(en=%u) stencil(fsub=0x%02x live_op=0x%02x mask=0x%02x wmask=0x%02x en=%u) | "
        "gparam: spec_scale=%.3f lm=(powMin=%.3f dirBias=%.3f powExp=%.3f intScale=%.3f) "
        "def_tint=(%.3f,%.3f,%.3f) lset_live(active=%u resolved=%u fb_exact=%u fb_k0=%u miss=%u ucnt=%u sample_id=%u) | "
        "placeholder_ents=%llu(tot=%llu) resynced_ents=%llu legacy_gbuf_ovr_vs_plain=(%llu/%llu) | "
        "entity_cold(valid=%u dol1=%u/%u dol2=%u/%u pending_dol=%u tint=%u nonid_lmuv=%u "
        "mat_id_nz=%u) sample{lmuv=(%.3f,%.3f,%.3f,%.3f) tint=(%.2f,%.2f,%.2f) amb_w=%.2f "
        "alpha=%.2f mat_id=%u dol=(%u,%u)} | "
        "lod_reg(valid=%u param=%u finite_b01=%u multi_mask=%u inst_l0=%u inst_l1=%u inst_l2=%u "
        "cam_scale=%.3f bias=%d) | "
        "materials(tot=%u [1L=%u 2LAlb=%u 2LFull=%u Cut=%u] dol1=%u dol2=%u cb_nz=%u msk_nz=%u "
        "zero_diff=%u same_dn=%u) "
        "sample_1L(ok=%u){tex=(%u,%u,%u,%u) va=(0x%llx,0x%llx,0x%llx,0x%llx) srgb=0x%x "
        "slot0_info(va=0x%llx %ux%u fmt=%u srgb=%u rt=%u) smp=(%u,%u,%u,%u) "
        "diff=(%.2f,%.2f,%.2f,ap=%.1f) spec=(%.2f,%.2f,%.2f,gloss=%.4f) "
        "uv01=(%.2f,%.2f,%.2f,%.2f) uv23=(%.2f,%.2f,%.2f,%.2f) "
        "extra=(ss=%.2f msk=%.2f/%.2f dth=%.2f) aref=%.2f} "
        "sample_2LAlb(ok=%u){tex=(%u,%u,%u,%u) l2=(%u,%u) va=(0x%llx,0x%llx,0x%llx,0x%llx) "
        "l2_va=(0x%llx,0x%llx) srgb=0x%x slot0_info(va=0x%llx %ux%u fmt=%u srgb=%u rt=%u) "
        "smp=(%u,%u,%u,%u) diff=(%.2f,%.2f,%.2f,ap=%.1f) spec=(%.2f,%.2f,%.2f,gloss=%.4f) "
        "uv01=(%.2f,%.2f,%.2f,%.2f) uv23=(%.2f,%.2f,%.2f,%.2f) extra=(ss=%.2f msk=%.2f/%.2f dth=%.2f) aref=%.2f}\n",
        tag ? tag : "cb_audit", frame.pass_id, frame.view_idx, frame.cull.eye_xyz_near_sq[0],
        frame.cull.eye_xyz_near_sq[1], frame.cull.eye_xyz_near_sq[2], frame.screen_size[0],
        frame.screen_size[1], target_audit.target_width, target_audit.target_height,
        target_audit.base_width, target_audit.base_height, target_audit.proxy_active ? 1u : 0u,
        target_audit.mrt_mask, target_audit.motion_mrt_active ? 1u : 0u,
        target_audit.has_depth ? 1 : 0, target_audit.has_stencil ? 1 : 0,
        target_audit.live_depth_func, target_audit.live_depth_enable ? 1u : 0u, frame.stencil_ref,
        target_audit.live_stencil_op_val, target_audit.live_stencil_mask,
        target_audit.live_stencil_write_mask, target_audit.live_stencil_enable ? 1u : 0u,
        frame.default_lm_tint_spec[3], frame.gparam_lm[0], frame.gparam_lm[1], frame.gparam_lm[2],
        frame.gparam_lm[3], frame.default_lm_tint_spec[0], frame.default_lm_tint_spec[1],
        frame.default_lm_tint_spec[2], last_lset_audit_.active, last_lset_audit_.resolved,
        last_lset_audit_.fb_exact, last_lset_audit_.fb_k0, last_lset_audit_.miss,
        last_lset_audit_.unique_cnt, last_lset_audit_.sample_id,
        static_cast<unsigned long long>(skip_stats.placeholder_active),
        static_cast<unsigned long long>(skip_stats.placeholder_total),
        static_cast<unsigned long long>(skip_stats.placeholder_resynced),
        static_cast<unsigned long long>(tex_probe.ovr_calls),
        static_cast<unsigned long long>(tex_probe.plain_calls),
        ec.valid_entities, ec.with_resolved_dol1, ec.with_entity_dol1,
        ec.with_resolved_dol2, ec.with_entity_dol2, ec.pending_dol_entities, ec.with_entity_tint,
        ec.with_nonid_lmuv, ec.with_nonzero_mat_id, sc.lm_uv_scale_off[0], sc.lm_uv_scale_off[1],
        sc.lm_uv_scale_off[2], sc.lm_uv_scale_off[3], sc.lm_tint_amb[0], sc.lm_tint_amb[1],
        sc.lm_tint_amb[2], sc.lm_tint_amb[3], sc.inst_alpha, sc.mat_id_u8,
        static_cast<unsigned>(sc.dol1_slot), static_cast<unsigned>(sc.dol2_slot),
        ec.lod_valid_entities, ec.lod_param_entities, ec.lod_finite_b01_entities,
        ec.lod_multi_mask_entities, ec.inst_l0, ec.inst_l1, ec.inst_l2, frame.cull.cam_dist_scale,
        frame.cull.global_lod_bias,
        mc.total_materials, mc.mats_1l, mc.mats_2l_alb, mc.mats_2l_full, mc.mats_cutout,
        mc.mats_with_dol1, mc.mats_with_dol2, mc.mats_with_nontrivial_cb, mc.mats_with_mask_scale_nz,
        mc.zero_diff_mats, mc.mats_same_diff_norm,
        mc.has_sample_1l ? 1u : 0u,
        static_cast<unsigned>(s1.tex_slots[0]), static_cast<unsigned>(s1.tex_slots[1]),
        static_cast<unsigned>(s1.tex_slots[2]), static_cast<unsigned>(s1.tex_slots[3]),
        static_cast<unsigned long long>(k1.tex_guest_addrs[0]),
        static_cast<unsigned long long>(k1.tex_guest_addrs[1]),
        static_cast<unsigned long long>(k1.tex_guest_addrs[2]),
        static_cast<unsigned long long>(k1.tex_guest_addrs[3]),
        static_cast<unsigned>(k1.tex_srgb_mask),
        static_cast<unsigned long long>(m1.guest_addr), m1.width, m1.height, m1.vk_format,
        static_cast<unsigned>(m1.is_srgb), static_cast<unsigned>(m1.is_gpu_rt),
        static_cast<unsigned>(s1.sampler_slots[0]), static_cast<unsigned>(s1.sampler_slots[1]),
        static_cast<unsigned>(s1.sampler_slots[2]), static_cast<unsigned>(s1.sampler_slots[3]),
        s1.albedo_scale[0], s1.albedo_scale[1], s1.albedo_scale[2], s1.albedo_scale[3],
        s1.spec_rough_params[0], s1.spec_rough_params[1], s1.spec_rough_params[2],
        s1.spec_rough_params[3], s1.uv_scale01[0], s1.uv_scale01[1], s1.uv_scale01[2],
        s1.uv_scale01[3], s1.uv_scale23[0], s1.uv_scale23[1], s1.uv_scale23[2], s1.uv_scale23[3],
        s1.extra_params[0], s1.extra_params[1], s1.extra_params[2], s1.extra_params[3],
        s1.alpha_cutoff,
        mc.has_sample_2l_alb ? 1u : 0u,
        static_cast<unsigned>(s2.tex_slots[0]), static_cast<unsigned>(s2.tex_slots[1]),
        static_cast<unsigned>(s2.tex_slots[2]), static_cast<unsigned>(s2.tex_slots[3]),
        static_cast<unsigned>(s2.tex_slots[4]), static_cast<unsigned>(s2.tex_slots[8]),
        static_cast<unsigned long long>(k2.tex_guest_addrs[0]),
        static_cast<unsigned long long>(k2.tex_guest_addrs[1]),
        static_cast<unsigned long long>(k2.tex_guest_addrs[2]),
        static_cast<unsigned long long>(k2.tex_guest_addrs[3]),
        static_cast<unsigned long long>(k2.tex_guest_addrs[4]),
        static_cast<unsigned long long>(k2.tex_guest_addrs[8]),
        static_cast<unsigned>(k2.tex_srgb_mask),
        static_cast<unsigned long long>(m2.guest_addr), m2.width, m2.height, m2.vk_format,
        static_cast<unsigned>(m2.is_srgb), static_cast<unsigned>(m2.is_gpu_rt),
        static_cast<unsigned>(s2.sampler_slots[0]), static_cast<unsigned>(s2.sampler_slots[1]),
        static_cast<unsigned>(s2.sampler_slots[2]), static_cast<unsigned>(s2.sampler_slots[3]),
        s2.albedo_scale[0], s2.albedo_scale[1], s2.albedo_scale[2], s2.albedo_scale[3],
        s2.spec_rough_params[0], s2.spec_rough_params[1], s2.spec_rough_params[2],
        s2.spec_rough_params[3], s2.uv_scale01[0], s2.uv_scale01[1], s2.uv_scale01[2],
        s2.uv_scale01[3], s2.uv_scale23[0], s2.uv_scale23[1], s2.uv_scale23[2], s2.uv_scale23[3],
        s2.extra_params[0], s2.extra_params[1], s2.extra_params[2], s2.extra_params[3],
        s2.alpha_cutoff);
    if (mc.has_sample_2l_full || mc.has_sample_cutout) {
        const auto& s3 = mc.sample_2l_full;
        const auto& s4 = mc.sample_cutout;
        const auto& k3 = mc.sample_2l_full_key;
        const auto& k4 = mc.sample_cutout_key;
        std::fprintf(
            stderr,
            "[VkGbufMdiPass][%s_ext] sample_2LFull(ok=%u){tex=(%u,%u,%u,%u) "
            "l2=(d1=%u,n1=%u,s1=%u,sh1=%u,msk=%u) l2_va=(0x%llx,0x%llx,0x%llx,0x%llx,0x%llx) "
            "smp=(%u,%u,%u,%u) uv01=(%.2f,%.2f,%.2f,%.2f) uv23=(%.2f,%.2f,%.2f,%.2f) "
            "msk=%.2f/%.2f gloss=%.4f} "
            "sample_Cut(ok=%u){tex=(%u,%u,%u,%u) va=(0x%llx,0x%llx,0x%llx,0x%llx) "
            "smp=(%u,%u,%u,%u) diff=(%.2f,%.2f,%.2f,ap=%.1f) gloss=%.4f ss=%.2f aref=%.3f dth=%.3f}\n",
            tag ? tag : "cb_audit", mc.has_sample_2l_full ? 1u : 0u,
            static_cast<unsigned>(s3.tex_slots[0]), static_cast<unsigned>(s3.tex_slots[1]),
            static_cast<unsigned>(s3.tex_slots[2]), static_cast<unsigned>(s3.tex_slots[3]),
            static_cast<unsigned>(s3.tex_slots[4]), static_cast<unsigned>(s3.tex_slots[5]),
            static_cast<unsigned>(s3.tex_slots[6]), static_cast<unsigned>(s3.tex_slots[7]),
            static_cast<unsigned>(s3.tex_slots[8]),
            static_cast<unsigned long long>(k3.tex_guest_addrs[4]),
            static_cast<unsigned long long>(k3.tex_guest_addrs[5]),
            static_cast<unsigned long long>(k3.tex_guest_addrs[6]),
            static_cast<unsigned long long>(k3.tex_guest_addrs[7]),
            static_cast<unsigned long long>(k3.tex_guest_addrs[8]),
            static_cast<unsigned>(s3.sampler_slots[0]), static_cast<unsigned>(s3.sampler_slots[1]),
            static_cast<unsigned>(s3.sampler_slots[2]), static_cast<unsigned>(s3.sampler_slots[3]),
            s3.uv_scale01[0], s3.uv_scale01[1], s3.uv_scale01[2], s3.uv_scale01[3],
            s3.uv_scale23[0], s3.uv_scale23[1], s3.uv_scale23[2], s3.uv_scale23[3],
            s3.extra_params[1], s3.extra_params[2], s3.spec_rough_params[3],
            mc.has_sample_cutout ? 1u : 0u,
            static_cast<unsigned>(s4.tex_slots[0]), static_cast<unsigned>(s4.tex_slots[1]),
            static_cast<unsigned>(s4.tex_slots[2]), static_cast<unsigned>(s4.tex_slots[3]),
            static_cast<unsigned long long>(k4.tex_guest_addrs[0]),
            static_cast<unsigned long long>(k4.tex_guest_addrs[1]),
            static_cast<unsigned long long>(k4.tex_guest_addrs[2]),
            static_cast<unsigned long long>(k4.tex_guest_addrs[3]),
            static_cast<unsigned>(s4.sampler_slots[0]), static_cast<unsigned>(s4.sampler_slots[1]),
            static_cast<unsigned>(s4.sampler_slots[2]), static_cast<unsigned>(s4.sampler_slots[3]),
            s4.albedo_scale[0], s4.albedo_scale[1], s4.albedo_scale[2], s4.albedo_scale[3],
            s4.spec_rough_params[3], s4.extra_params[0], s4.alpha_cutoff, s4.extra_params[3]);
    }
    std::fflush(stderr);
}

void VkGbufMdiPass::MaybeLogCbAuditOnce(const GbufMdiFrameSubmit& frame,
                                        const GbufMdiTargetAudit& target_audit) {
    if (!cb_audit_logged_) {
        if (stats_.frames_culled < 30u) {
            return;
        }
        const auto ec = registry.SnapshotEntityGbufColdAudit();
        const auto mc = bindless.SnapshotMaterialCbAudit();
        if (ec.valid_entities == 0u || (mc.total_materials == 0u && stats_.frames_culled < 90u)) {
            return;
        }
        cb_audit_logged_ = true;
        LogCbAuditLine("cb_audit", frame, target_audit, &ec, &mc);
        return;
    }

    if (!cb_audit_post_resync_logged_) {
        const auto skip_stats = StaticMeshRegistry::SnapshotGbufLegacySkipStatsGlobal();
        if (skip_stats.placeholder_resynced == 0u) {
            return;
        }
        if (first_resync_seen_frame_ == 0u) {
            first_resync_seen_frame_ = stats_.frames_culled;
        }
        if (skip_stats.placeholder_active == 0u ||
            (stats_.frames_culled - first_resync_seen_frame_) >= 45u) {
            cb_audit_post_resync_logged_ = true;
            LogCbAuditLine("cb_audit_post_resync", frame, target_audit);
        }
    }
}

void VkGbufMdiPass::MaybeLogLegacyTexProbeOnce() {
    if (tex_probe_logged_ || stats_.frames_culled < 45u) {
        return;
    }
    const auto p = StaticMeshRegistry::SnapshotLegacyGbufTexProbeGlobal();
    if (!p.has_plain_probe && !p.has_ovr_probe && stats_.frames_culled < 120u) {
        return;
    }
    tex_probe_logged_ = true;
    std::fprintf(
        stderr,
        "[VkGbufMdiPass][tex_probe] legacy_gbuf_ovr_vs_plain=(%llu/%llu) | "
        "plain(ok=%u diff0=0x%llx norm0=0x%llx flags=0x%x) | "
        "ovr(ok=%u ovr_diff0=0x%llx ovr_norm0=0x%llx slot_diff0=0x%llx slot_norm0=0x%llx "
        "flags=0x%x)\n",
        static_cast<unsigned long long>(p.ovr_calls),
        static_cast<unsigned long long>(p.plain_calls),
        p.has_plain_probe ? 1u : 0u,
        static_cast<unsigned long long>(p.plain_diff0_va),
        static_cast<unsigned long long>(p.plain_norm0_va), p.plain_flags,
        p.has_ovr_probe ? 1u : 0u,
        static_cast<unsigned long long>(p.ovr_diff0_va),
        static_cast<unsigned long long>(p.ovr_norm0_va),
        static_cast<unsigned long long>(p.ovr_slot_diff0_va),
        static_cast<unsigned long long>(p.ovr_slot_norm0_va), p.ovr_flags);
    std::fflush(stderr);
}

void VkGbufMdiPass::LogSummary(const char* reason) {
    const auto rb = registry.SnapshotGbufCullReadbackStats();
    const double f = static_cast<double>(std::max<u64>(1u, rb.frames_readback));
    const double f_tot = static_cast<double>(std::max<u64>(1u, stats_.frames_culled));

    u64 tot_draws = 0u, tot_idx = 0u;
    u64 b1l_draws = 0u, b1l_idx = 0u;
    u64 b2a_draws = 0u, b2a_idx = 0u;
    u64 b2f_draws = 0u, b2f_idx = 0u;
    u64 bcut_draws = 0u, bcut_idx = 0u;
    u64 u16_draws = 0u, u32_draws = 0u;
    u64 near_draws = 0u, near_idx = 0u;

    for (u32 b = 0; b < kNumGbufMdiBuckets; ++b) {
        const u64 d = rb.bucket_draws_sum[b];
        const u64 idx = rb.bucket_indices_sum[b];
        tot_draws += d;
        tot_idx += idx;
        if (IsGbufMdiBucketNear(b)) {
            near_draws += d;
            near_idx += idx;
        }
        switch (ClassifyGbufMdiBucketPso(b)) {
        case 1u: b1l_draws += d; b1l_idx += idx; break;
        case 2u: b2a_draws += d; b2a_idx += idx; break;
        case 3u: b2f_draws += d; b2f_idx += idx; break;
        case 4u: bcut_draws += d; bcut_idx += idx; break;
        default: break;
        }
        if (IsGbufMdiBucketU16(b)) {
            u16_draws += d;
        } else {
            u32_draws += d;
        }
    }

    const u64 rendered_draws = b1l_draws + b2a_draws + b2f_draws + bcut_draws;
    const auto skip_stats = StaticMeshRegistry::SnapshotGbufLegacySkipStatsGlobal();
    const u64 skipped_tot = skip_stats.cpu1_skipped + skip_stats.rt_skipped;

    const double f_hiz = static_cast<double>(std::max<u64>(1u, rb.hiz_frames_readback));
    const double hiz_p1_f =
        (rb.hiz_frames_readback > 0u) ? (static_cast<double>(rb.p1_draws_sum) / f_hiz) : 0.0;
    const double hiz_p2_f =
        (rb.hiz_frames_readback > 0u) ? (static_cast<double>(rb.p2_draws_sum) / f_hiz) : 0.0;
    const u64 hiz_occ_net = (rb.p1_occluded_draws_sum > rb.p2_rescued_draws_sum)
                                ? (rb.p1_occluded_draws_sum - rb.p2_rescued_draws_sum)
                                : 0u;
    const u64 hiz_idx_net = (rb.p1_occluded_indices_sum > rb.p2_rescued_indices_sum)
                                ? (rb.p1_occluded_indices_sum - rb.p2_rescued_indices_sum)
                                : 0u;
    const u64 hiz_total_d = rb.p1_draws_sum + rb.p2_draws_sum + hiz_occ_net;
    const double hiz_occ_f =
        (rb.hiz_frames_readback > 0u) ? (static_cast<double>(hiz_occ_net) / f_hiz) : 0.0;
    const double hiz_occ_pct =
        (hiz_total_d > 0u) ? (100.0 * static_cast<double>(hiz_occ_net) / static_cast<double>(hiz_total_d))
                           : 0.0;
    const double hiz_saved_kidx =
        (rb.hiz_frames_readback > 0u) ? (static_cast<double>(hiz_idx_net) / (f_hiz * 1000.0)) : 0.0;

    std::fprintf(
        stderr,
        "[VkGbufMdiPass][%s] frames=%llu (rend=%llu rb=%llu active=%u) tgt_ok=%llu tgt_miss=%llu "
        "fetch_miss=%llu trig_st_bad=%llu(ps=0x%08x) | proxy=%ux%u(on=%u) mrt=0x%x(mv=%u) | "
        "culled/f=%.1fd (%.1fkIdx) rendered_draws/f=%.1f skip_cpu1/f=%.1f skip_rt/f=%.1f "
        "(skip_tot=%.1f) [1L=%.1f(near=%.1f/%.0fkIdx) 2LAlb=%.1f 2LFull=%.1f Cutout=%.1f | "
        "u16=%.1f u32=%.1f] | hiz(on=%u %ux%u p1=%.1fd p2=%.1fd occ=%.1fd/%.1f%% saved=%.1fkIdx "
        "skip=%llu[eye=%llu vp=%llu inst=%llu st=%llu strk=%llu] pl_cache=%llu) | "
        "lod(on=%u 0=%.1f 1=%.1f 2=%.1f dist_cull=%.1f) | "
        "lset(res=%u ex=%u k0=%u miss=%u ucnt=%u) | "
        "rt_diag(hit=%llu miss=%llu pois=%llu nrdy=%llu stl=%llu pm=%llu "
        "msk=%llu ptr=%llu) | ph_ents=%llu(tot=%llu resync=%llu dup_evicted=%llu) | max_bkt=%u ovf=%llu ring_waits=%llu\n",
        reason ? reason : "5s", static_cast<unsigned long long>(stats_.frames_culled),
        static_cast<unsigned long long>(stats_.frames_rendered),
        static_cast<unsigned long long>(rb.frames_readback),
        stats_.last_rendered_active ? 1u : 0u,
        static_cast<unsigned long long>(stats_.target_ok),
        static_cast<unsigned long long>(stats_.target_misses),
        static_cast<unsigned long long>(stats_.frame_fetch_misses),
        static_cast<unsigned long long>(stats_.trig_st_bad), stats_.last_trig_st_bad_ps_hash,
        stats_.last_width, stats_.last_height, stats_.last_proxy_active ? 1u : 0u,
        stats_.last_mrt_mask, stats_.last_motion_mrt ? 1u : 0u, static_cast<double>(tot_draws) / f,
        static_cast<double>(tot_idx) / (f * 1000.0),
        (stats_.frames_rendered > 0u) ? (static_cast<double>(rendered_draws) / f) : 0.0,
        static_cast<double>(skip_stats.cpu1_skipped) / f_tot,
        static_cast<double>(skip_stats.rt_skipped) / f_tot,
        static_cast<double>(skipped_tot) / f_tot, static_cast<double>(b1l_draws) / f,
        static_cast<double>(near_draws) / f, static_cast<double>(near_idx) / (f * 1000.0),
        static_cast<double>(b2a_draws) / f, static_cast<double>(b2f_draws) / f,
        static_cast<double>(bcut_draws) / f, static_cast<double>(u16_draws) / f,
        static_cast<double>(u32_draws) / f, stats_.last_hiz_active ? 1u : 0u,
        stats_.last_hiz_mip0_w, stats_.last_hiz_mip0_h, hiz_p1_f, hiz_p2_f, hiz_occ_f, hiz_occ_pct,
        hiz_saved_kidx, static_cast<unsigned long long>(hiz_skip_hits_),
        static_cast<unsigned long long>(hiz_skip_fail_eye_),
        static_cast<unsigned long long>(hiz_skip_fail_vp_),
        static_cast<unsigned long long>(hiz_skip_fail_inst_),
        static_cast<unsigned long long>(hiz_skip_fail_state_),
        static_cast<unsigned long long>(hiz_skip_fail_streak_),
        static_cast<unsigned long long>(pl_hiz_cache_hits_), stats_.last_gpu_lod_active ? 1u : 0u,
        static_cast<double>(rb.lod_draws_sum[0]) / f, static_cast<double>(rb.lod_draws_sum[1]) / f,
        static_cast<double>(rb.lod_draws_sum[2]) / f,
        static_cast<double>(rb.dist_culled_draws_sum) / f, last_lset_audit_.resolved, last_lset_audit_.fb_exact,
        last_lset_audit_.fb_k0, last_lset_audit_.miss, last_lset_audit_.unique_cnt,
        static_cast<unsigned long long>(skip_stats.rt_diag[0]),
        static_cast<unsigned long long>(skip_stats.rt_diag[1]),
        static_cast<unsigned long long>(skip_stats.rt_diag[2]),
        static_cast<unsigned long long>(skip_stats.rt_diag[3]),
        static_cast<unsigned long long>(skip_stats.rt_diag[4]),
        static_cast<unsigned long long>(skip_stats.rt_diag[5]),
        static_cast<unsigned long long>(skip_stats.rt_diag[6]),
        static_cast<unsigned long long>(skip_stats.rt_diag[7]),
        static_cast<unsigned long long>(skip_stats.placeholder_active),
        static_cast<unsigned long long>(skip_stats.placeholder_total),
        static_cast<unsigned long long>(skip_stats.placeholder_resynced),
        static_cast<unsigned long long>(registry.DupEntitiesEvicted()), rb.max_bucket_draws,
        static_cast<unsigned long long>(rb.bucket_overflows),
        static_cast<unsigned long long>(rb.cull_ring_waits));
    std::fflush(stderr);
}

void VkGbufMdiPass::MaybeLogPeriodicStats() {
    const auto now_ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    if (last_log_ns_ == 0u) {
        last_log_ns_ = now_ns;
        return;
    }
    if (now_ns - last_log_ns_ >= 5'000'000'000ULL) {
        last_log_ns_ = now_ns;
        LogSummary("5s");
    }
}

} // namespace Vulkan

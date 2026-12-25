// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/vk_gbuf_mdi.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>

#include <fmt/format.h>

#include "bbgpu/shaders/gbuf_cull_comp.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_bindless_registry.h"
#include "render/vk_gpu_profiler.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

struct GbufCullPushConstants {
    u32 instance_count;
    u32 max_draws_per_bucket;
    u32 pad0;
    u32 pad1;
};
static_assert(sizeof(GbufCullPushConstants) == 16u);

} // namespace

VkGbufMdiPass::VkGbufMdiPass(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                             StaticMeshRegistry& registry_, BindlessRegistry& bindless_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, registry{registry_},
      bindless{bindless_}, mode_{GetGbufMdiMode()} {}

VkGbufMdiPass::~VkGbufMdiPass() {
    if (stats_.frames_culled > 0u || stats_.target_misses > 0u) {
        LogSummary("shutdown");
    }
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

    // 1. Compute culling pipeline (`gbuf_cull.comp`): Set 0 push descriptors (9 SSBOs).
    std::array<vk::DescriptorSetLayoutBinding, 9> cull_bindings{};
    for (u32 i = 0; i < 9u; ++i) {
        cull_bindings[i] = {
            .binding = i,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .descriptorCount = 1u,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        };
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
        auto [res, pipe] = dev.createComputePipelineUnique({}, ci);
        dev.destroyShaderModule(cs_mod);
        if (res != vk::Result::eSuccess) {
            return false;
        }
        cull_pipeline_ = std::move(pipe);
        Vulkan::SetObjectName(dev, *cull_pipeline_, "GbufMdiCullPipeline");
    }

    // 2. Seal Step 3.2 Graphics Pipeline Layout Contract:
    //    Set 0 = GbufMdi push descriptors (MeshesHot, MeshesCold, Instances, VisibleInstIds,
    //            EntityGbufCold, FrameUbo)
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

        const std::array<vk::DescriptorSetLayout, 3> set_layouts = {
            *gfx_set0_dsl_,
            *gfx_set1_empty_dsl_,
            bindless.SetLayout(),
        };
        const vk::PushConstantRange gfx_pc{
            .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
            .offset = 0u,
            .size = 16u,
        };
        auto [rpl, pl] = dev.createPipelineLayoutUnique(vk::PipelineLayoutCreateInfo{
            .setLayoutCount = static_cast<u32>(set_layouts.size()),
            .pSetLayouts = set_layouts.data(),
            .pushConstantRangeCount = 1u,
            .pPushConstantRanges = &gfx_pc,
        });
        if (rpl != vk::Result::eSuccess) {
            return false;
        }
        gfx_pipe_layout_ = std::move(pl);
        Vulkan::SetObjectName(dev, *gfx_pipe_layout_, "GbufMdiGfxPipelineLayout_Set012");
    }

    pipelines_ready_ = true;
    std::fprintf(stderr,
                 "[VkGbufMdiPass] Initialized Phase A (mode=%u [1=Active(PhaseA),2=DryRunAudit] | "
                 "buckets=%u [incl. NearEarlyZ<16m] | Set0=PushDesc Set1=ReservedCharMV "
                 "Set2=Bindless)\n",
                 static_cast<unsigned>(mode_), kNumGbufMdiBuckets);
    std::fflush(stderr);
    return true;
}

bool VkGbufMdiPass::ExecutePhaseACullAndAudit(u32 frame_id,
                                              const GbufMdiTargetAudit& target_audit) {
    if (!IsEnabled()) {
        return false;
    }
    if (!EnsurePipelines()) {
        return false;
    }

    GbufMdiFrameSubmit frame{};
    if (!registry.TryFetchGbufFrame(frame_id, frame)) {
        ++stats_.frame_fetch_misses;
        MaybeLogPeriodicStats();
        return false;
    }

    if (registry.LiveInstanceCount() == 0u) {
        MaybeLogPeriodicStats();
        return false;
    }

    // Account target audit strictly on live scene frames (skipping title/loading screens with 0
    // static instances so `tgt_ok + tgt_miss == frames_culled`).
    if (target_audit.valid && target_audit.color_count >= 6u && target_audit.has_depth) {
        ++stats_.target_ok;
    } else {
        ++stats_.target_misses;
    }
    stats_.last_mrt_mask = target_audit.mrt_mask;
    stats_.last_width = target_audit.target_width;
    stats_.last_height = target_audit.target_height;
    stats_.last_proxy_active = target_audit.proxy_active;
    stats_.last_motion_mrt = target_audit.motion_mrt_active;

    GbufMdiRingSlot ring{};
    u32 inst_count = 0u;
    if (!registry.AcquireGbufCullRingSlot(ring, inst_count) || inst_count == 0u ||
        !ring.cull_view_mapped) {
        MaybeLogPeriodicStats();
        return false;
    }

    GpuGbufCullView cv = frame.cull;
    cv.max_draws_per_bucket = ring.max_draws_per_bucket;
    *ring.cull_view_mapped = cv;
    registry.FlushGbufCullViewBuffer(ring.ring_idx);

    const vk::Buffer mesh_hot_buf = registry.MeshHotBuffer();
    const vk::Buffer mesh_cold_buf = registry.MeshColdBuffer();
    const vk::Buffer inst_buf = registry.InstanceBuffer();
    const vk::Buffer dg_buf = registry.DrawGroupBuffer();
    if (!mesh_hot_buf || !mesh_cold_buf || !inst_buf || !dg_buf) {
        return false;
    }

    const GbufCullPushConstants pc{
        .instance_count = inst_count,
        .max_draws_per_bucket = ring.max_draws_per_bucket,
        .pad0 = 0u,
        .pad1 = 0u,
    };
    const u32 groups_x = (inst_count + 63u) / 64u;
    const u64 count_bytes = static_cast<u64>(kNumGbufMdiBuckets) * 2u * sizeof(u32);

    // Phase A compute cull strictly outside any RenderPass (zero writes to G-Buffer attachments).
    scheduler.EndRendering();
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_GBuf_WorldAndChr);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(0x9A720B01ULL, [] { return std::string{"GbufMdi:Cull [VULKAN-NATIVE]"}; });
    }

    const vk::Pipeline cull_pipe = *cull_pipeline_;
    const vk::PipelineLayout cull_layout = *cull_pipe_layout_;

    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        cmdbuf.fillBuffer(ring.draw_count_buf, 0u, count_bytes, 0u);
        const vk::MemoryBarrier2 fill_to_comp{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask =
                vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderStorageWrite,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &fill_to_comp,
        });

        const std::array<vk::DescriptorBufferInfo, 9> buf_infos{{
            {mesh_hot_buf, 0u, VK_WHOLE_SIZE},
            {mesh_cold_buf, 0u, VK_WHOLE_SIZE},
            {inst_buf, 0u, VK_WHOLE_SIZE},
            {dg_buf, 0u, VK_WHOLE_SIZE},
            {ring.entity_state_buf, 0u, VK_WHOLE_SIZE},
            {ring.cull_view_buf, 0u, VK_WHOLE_SIZE},
            {ring.indirect_cmd_buf, 0u, VK_WHOLE_SIZE},
            {ring.visible_inst_buf, 0u, VK_WHOLE_SIZE},
            {ring.draw_count_buf, 0u, VK_WHOLE_SIZE},
        }};
        std::array<vk::WriteDescriptorSet, 9> writes{};
        for (u32 i = 0; i < 9u; ++i) {
            writes[i] = {
                .dstBinding = i,
                .descriptorCount = 1u,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .pBufferInfo = &buf_infos[i],
            };
        }

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, cull_pipe);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, cull_layout, 0u, writes);
        cmdbuf.pushConstants(cull_layout, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pc), &pc);
        cmdbuf.dispatch(groups_x, 1u, 1u);

        const vk::MemoryBarrier2 comp_to_next{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eDrawIndirect |
                            vk::PipelineStageFlagBits2::eVertexShader |
                            vk::PipelineStageFlagBits2::eTransfer,
            .dstAccessMask = vk::AccessFlagBits2::eIndirectCommandRead |
                             vk::AccessFlagBits2::eShaderStorageRead |
                             vk::AccessFlagBits2::eTransferRead,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &comp_to_next,
        });
        if (ring.draw_count_readback_buf) {
            const vk::BufferCopy rb_copy{
                .srcOffset = 0u,
                .dstOffset = ring.draw_count_readback_offset,
                .size = count_bytes,
            };
            cmdbuf.copyBuffer(ring.draw_count_buf, ring.draw_count_readback_buf, 1u, &rb_copy);
        }
    });

    registry.MarkGbufCullRingSlotUsed(ring.ring_idx, scheduler.CurrentTick());
    ++stats_.frames_culled;

    MaybeLogCbAuditOnce(frame, target_audit);
    MaybeLogPeriodicStats();
    return true;
}

void VkGbufMdiPass::MaybeLogCbAuditOnce(const GbufMdiFrameSubmit& frame,
                                        const GbufMdiTargetAudit& target_audit) {
    if (cb_audit_logged_ || stats_.frames_culled < 30u) {
        return;
    }
    const auto ec = registry.SnapshotEntityGbufColdAudit();
    const auto mc = bindless.SnapshotMaterialCbAudit();
    if (ec.valid_entities == 0u || mc.total_materials == 0u) {
        return;
    }
    cb_audit_logged_ = true;

    const auto& sc = ec.sample_cold;
    const auto& s1 = mc.sample_1l;
    const auto& s2 = mc.sample_2l_alb;
    std::fprintf(
        stderr,
        "[VkGbufMdiPass][cb_audit] pass=0x%x view=%u eye=(%.2f,%.2f,%.2f) screen=%.0fx%.0f "
        "tgt=%ux%u(base=%ux%u proxy=%u mrt=0x%x motion=%u depth=%d stencil=%d) stencil_ref=0x%02x | "
        "gparam: spec_scale=%.3f lm=(powMin=%.3f dirBias=%.3f powExp=%.3f intScale=%.3f) "
        "def_tint=(%.3f,%.3f,%.3f) | "
        "entity_cold(valid=%u dol1=%u/%u dol2=%u/%u pending_dol=%u tint=%u nonid_lmuv=%u "
        "mat_id_nz=%u) sample{lmuv=(%.3f,%.3f,%.3f,%.3f) tint=(%.2f,%.2f,%.2f) amb_w=%.2f "
        "alpha=%.2f mat_id=%u dol=(%u,%u)} | "
        "materials(tot=%u [1L=%u 2LAlb=%u 2LFull=%u Cut=%u] dol1=%u dol2=%u cb_nz=%u msk_nz=%u zero_diff=%u) "
        "sample_1L(ok=%u){diff=(%.2f,%.2f,%.2f,ap=%.1f) spec=(%.2f,%.2f,%.2f,gloss=%.4f) "
        "uv01=(%.2f,%.2f,%.2f,%.2f) uv23=(%.2f,%.2f,%.2f,%.2f) extra=(ss=%.2f msk=%.2f/%.2f dth=%.2f) aref=%.2f} "
        "sample_2LAlb(ok=%u){diff=(%.2f,%.2f,%.2f,ap=%.1f) spec=(%.2f,%.2f,%.2f,gloss=%.4f) "
        "uv01=(%.2f,%.2f,%.2f,%.2f) uv23=(%.2f,%.2f,%.2f,%.2f) extra=(ss=%.2f msk=%.2f/%.2f dth=%.2f) aref=%.2f}\n",
        frame.pass_id, frame.view_idx, frame.cull.eye_xyz_near_sq[0],
        frame.cull.eye_xyz_near_sq[1], frame.cull.eye_xyz_near_sq[2], frame.screen_size[0],
        frame.screen_size[1], target_audit.target_width, target_audit.target_height,
        target_audit.base_width, target_audit.base_height, target_audit.proxy_active ? 1u : 0u,
        target_audit.mrt_mask, target_audit.motion_mrt_active ? 1u : 0u,
        target_audit.has_depth ? 1 : 0, target_audit.has_stencil ? 1 : 0, frame.stencil_ref,
        frame.default_lm_tint_spec[3], frame.gparam_lm[0], frame.gparam_lm[1], frame.gparam_lm[2],
        frame.gparam_lm[3], frame.default_lm_tint_spec[0], frame.default_lm_tint_spec[1],
        frame.default_lm_tint_spec[2], ec.valid_entities, ec.with_resolved_dol1, ec.with_entity_dol1,
        ec.with_resolved_dol2, ec.with_entity_dol2, ec.pending_dol_entities, ec.with_entity_tint,
        ec.with_nonid_lmuv, ec.with_nonzero_mat_id, sc.lm_uv_scale_off[0], sc.lm_uv_scale_off[1],
        sc.lm_uv_scale_off[2], sc.lm_uv_scale_off[3], sc.lm_tint_amb[0], sc.lm_tint_amb[1],
        sc.lm_tint_amb[2], sc.lm_tint_amb[3], sc.inst_alpha, sc.mat_id_u8,
        static_cast<unsigned>(sc.dol1_slot), static_cast<unsigned>(sc.dol2_slot),
        mc.total_materials, mc.mats_1l, mc.mats_2l_alb, mc.mats_2l_full, mc.mats_cutout,
        mc.mats_with_dol1, mc.mats_with_dol2, mc.mats_with_nontrivial_cb, mc.mats_with_mask_scale_nz,
        mc.zero_diff_mats,
        mc.has_sample_1l ? 1u : 0u,
        s1.albedo_scale[0], s1.albedo_scale[1], s1.albedo_scale[2], s1.albedo_scale[3],
        s1.spec_rough_params[0], s1.spec_rough_params[1], s1.spec_rough_params[2],
        s1.spec_rough_params[3], s1.uv_scale01[0], s1.uv_scale01[1], s1.uv_scale01[2],
        s1.uv_scale01[3], s1.uv_scale23[0], s1.uv_scale23[1], s1.uv_scale23[2], s1.uv_scale23[3],
        s1.extra_params[0], s1.extra_params[1], s1.extra_params[2], s1.extra_params[3],
        s1.alpha_cutoff,
        mc.has_sample_2l_alb ? 1u : 0u,
        s2.albedo_scale[0], s2.albedo_scale[1], s2.albedo_scale[2], s2.albedo_scale[3],
        s2.spec_rough_params[0], s2.spec_rough_params[1], s2.spec_rough_params[2],
        s2.spec_rough_params[3], s2.uv_scale01[0], s2.uv_scale01[1], s2.uv_scale01[2],
        s2.uv_scale01[3], s2.uv_scale23[0], s2.uv_scale23[1], s2.uv_scale23[2], s2.uv_scale23[3],
        s2.extra_params[0], s2.extra_params[1], s2.extra_params[2], s2.extra_params[3],
        s2.alpha_cutoff);
    std::fflush(stderr);
}

void VkGbufMdiPass::LogSummary(const char* reason) {
    const auto rb = registry.SnapshotGbufCullReadbackStats();
    const double f = static_cast<double>(std::max<u64>(1u, rb.frames_readback));

    u64 tot_draws = 0u, tot_idx = 0u;
    u64 b1l_draws = 0u, b1l_idx = 0u;
    u64 b2a_draws = 0u, b2a_idx = 0u;
    u64 b2f_draws = 0u, b2f_idx = 0u;
    u64 bcut_draws = 0u, bcut_idx = 0u;
    u64 u16_draws = 0u, u32_draws = 0u;
    const u64 near_draws = rb.bucket_draws_sum[16];
    const u64 near_idx = rb.bucket_indices_sum[16];

    for (u32 b = 0; b < kNumGbufMdiBuckets; ++b) {
        const u64 d = rb.bucket_draws_sum[b];
        const u64 idx = rb.bucket_indices_sum[b];
        tot_draws += d;
        tot_idx += idx;
        if (b == 16u || b == 0u || b == 1u || b == 8u || b == 9u) {
            b1l_draws += d;
            b1l_idx += idx;
        } else if (b == 2u || b == 3u || b == 10u || b == 11u) {
            b2a_draws += d;
            b2a_idx += idx;
        } else if (b == 4u || b == 5u || b == 12u || b == 13u) {
            b2f_draws += d;
            b2f_idx += idx;
        } else if (b == 6u || b == 7u || b == 14u || b == 15u) {
            bcut_draws += d;
            bcut_idx += idx;
        }
        if (b < 8u || b == 16u) {
            u16_draws += d;
        } else {
            u32_draws += d;
        }
    }

    std::fprintf(
        stderr,
        "[VkGbufMdiPass][%s] frames=%llu (rb=%llu) tgt_ok=%llu tgt_miss=%llu fetch_miss=%llu | "
        "proxy=%ux%u(on=%u) mrt=0x%x(mv=%u) | "
        "culled/f=%.1fd (%.1fkIdx) [1L=%.1f(near=%.1f/%.0fkIdx) 2LAlb=%.1f 2LFull=%.1f "
        "Cutout=%.1f | u16=%.1f u32=%.1f] | max_bkt=%u ring_waits=%llu\n",
        reason ? reason : "5s", static_cast<unsigned long long>(stats_.frames_culled),
        static_cast<unsigned long long>(rb.frames_readback),
        static_cast<unsigned long long>(stats_.target_ok),
        static_cast<unsigned long long>(stats_.target_misses),
        static_cast<unsigned long long>(stats_.frame_fetch_misses), stats_.last_width,
        stats_.last_height, stats_.last_proxy_active ? 1u : 0u, stats_.last_mrt_mask,
        stats_.last_motion_mrt ? 1u : 0u, static_cast<double>(tot_draws) / f,
        static_cast<double>(tot_idx) / (f * 1000.0), static_cast<double>(b1l_draws) / f,
        static_cast<double>(near_draws) / f, static_cast<double>(near_idx) / (f * 1000.0),
        static_cast<double>(b2a_draws) / f, static_cast<double>(b2f_draws) / f,
        static_cast<double>(bcut_draws) / f, static_cast<double>(u16_draws) / f,
        static_cast<double>(u32_draws) / f, rb.max_bucket_draws,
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

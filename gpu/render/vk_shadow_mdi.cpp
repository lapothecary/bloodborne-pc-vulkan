// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/vk_shadow_mdi.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <fmt/format.h>

#include "render/dynamic_state.h"
#include "render/pipeline_cache.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_gpu_profiler.h"
#include "shim/bbport_settings.h"
#include "textures/image.h"
#include "textures/image_view.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

#include "bbgpu/shaders/shadow_cull_comp.h"
#include "bbgpu/shaders/shadow_mdi_pcss_frag.h"
#include "bbgpu/shaders/shadow_mdi_vert.h"
#include "bbgpu/shaders/shadow_mdi_vsm_frag.h"

namespace Vulkan {

namespace {

struct CullPushConstants {
    u32 instance_count;
    u32 view_count;
    u32 max_draws_per_bucket;
    u32 pad0;
};
static_assert(sizeof(CullPushConstants) == 16u);

struct GfxPushConstants {
    float vp_row0[4];
    float vp_row1[4];
    float vp_row2[4];
    float vp_row3[4];
    float eye_inv_far[4];
};
static_assert(sizeof(GfxPushConstants) == 80u);

std::mutex g_shadow_mdi_inst_mutex;
VkShadowMdiPass* g_shadow_mdi_active = nullptr;

} // namespace

VkShadowMdiPass::VkShadowMdiPass(const Instance& instance_, Scheduler& scheduler_,
                                 Runtime& runtime_, StaticMeshRegistry& registry_,
                                 PipelineCache* pipeline_cache)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, registry{registry_},
      pipeline_cache_{pipeline_cache} {
    std::scoped_lock lk{g_shadow_mdi_inst_mutex};
    g_shadow_mdi_active = this;
}

void VkShadowMdiPass::PrewarmPipelines() {
    if (!EnsureBasePipelines()) {
        return;
    }
    for (bool cull_none : {false, true}) {
        (void)GetOrCreateGfxPipeline(vk::Format::eUndefined, vk::Format::eD32Sfloat, false,
                                     Mode::CsmDepth, cull_none);
        (void)GetOrCreateGfxPipeline(vk::Format::eR16G16Sfloat, vk::Format::eD32Sfloat, false,
                                     Mode::LocalPcss, cull_none);
        (void)GetOrCreateGfxPipeline(vk::Format::eR16G16Sfloat, vk::Format::eD32Sfloat, false,
                                     Mode::LocalVsm, cull_none);
    }
}

VkShadowMdiPass::~VkShadowMdiPass() {
    {
        std::scoped_lock lk{g_shadow_mdi_inst_mutex};
        if (g_shadow_mdi_active == this) {
            g_shadow_mdi_active = nullptr;
        }
    }
    if (stats_.faces_drawn > 0u || stats_.csm_cascades > 0u || stats_.target_misses > 0u) {
        const auto rb = registry.SnapshotCullReadbackStats();
        const double avg_local =
            (rb.local_views_sum > 0u)
                ? static_cast<double>(rb.local_draws_sum) / static_cast<double>(rb.local_views_sum)
                : 0.0;
        const double avg_csm =
            (rb.csm_views_sum > 0u)
                ? static_cast<double>(rb.csm_draws_sum) / static_cast<double>(rb.csm_views_sum)
                : 0.0;
        const double avg_local_kidx =
            (rb.local_views_sum > 0u)
                ? static_cast<double>(rb.local_indices_sum) /
                      (1000.0 * static_cast<double>(rb.local_views_sum))
                : 0.0;
        const double avg_csm_kidx =
            (rb.csm_views_sum > 0u)
                ? static_cast<double>(rb.csm_indices_sum) /
                      (1000.0 * static_cast<double>(rb.csm_views_sum))
                : 0.0;
        const double views_per_batch =
            (stats_.batches_culled > 0u)
                ? static_cast<double>(stats_.views_culled) /
                      static_cast<double>(stats_.batches_culled)
                : 0.0;
        const auto lsg = Runtime::GetLocalShadowGpuStats();
        std::fprintf(stderr,
                     "[VkShadowMdiPass][shutdown] batches=%llu (views/b=%.1f) faces=%llu "
                     "(pcss=%llu vsm=%llu csm=%llu u32=%llu) avg_draws_local=%.1f (%.1fk idx) "
                     "avg_draws_csm=%.1f (%.1fk idx) max_bkt=%u ovf=%llu ring_waits=%llu "
                     "full_hits=%llu tgt_miss=%llu pipes=%zu\n",
                     static_cast<unsigned long long>(stats_.batches_culled), views_per_batch,
                     static_cast<unsigned long long>(stats_.faces_drawn),
                     static_cast<unsigned long long>(stats_.pcss_faces),
                     static_cast<unsigned long long>(stats_.vsm_faces),
                     static_cast<unsigned long long>(stats_.csm_cascades),
                     static_cast<unsigned long long>(stats_.u32_faces_drawn), avg_local,
                     avg_local_kidx, avg_csm, avg_csm_kidx, rb.max_bucket_draws,
                     static_cast<unsigned long long>(rb.bucket_overflows),
                     static_cast<unsigned long long>(rb.cull_ring_waits),
                     static_cast<unsigned long long>(lsg.load_full_ok),
                     static_cast<unsigned long long>(stats_.target_misses), gfx_pipelines_.size());
    }
}

ShadowMdiGlobalTelemetry VkShadowMdiPass::SnapshotTelemetryGlobal() noexcept {
    ShadowMdiGlobalTelemetry out{};
    std::scoped_lock lk{g_shadow_mdi_inst_mutex};
    if (!g_shadow_mdi_active) {
        out.mode = GetShadowMdiMode();
        return out;
    }
    auto* self = g_shadow_mdi_active;
    out.mode = self->registry.Mode();
    out.available = self->registry.IsAvailable() && (out.mode != ShadowMdiMode::Off);
    out.pass = self->stats_;
    out.rb = self->registry.SnapshotCullReadbackStats();
    const auto lsg = Runtime::GetLocalShadowGpuStats();
    out.local_load_full_ok = lsg.load_full_ok;
    out.local_load_static_ok = lsg.load_c_ok;
    out.local_save_static_ok = lsg.saves_ok;
    out.pipelines = static_cast<u32>(self->gfx_pipelines_.size());
    return out;
}

void VkShadowMdiPass::MaybeLogPeriodicStats() {
    const auto now_ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    constexpr u64 kIntervalNs = 5'000'000'000ULL;
    if (last_log_ns_ == 0u) {
        last_log_ns_ = now_ns;
        return;
    }
    if (now_ns - last_log_ns_ >= kIntervalNs) {
        last_log_ns_ = now_ns;
        const auto rb = registry.SnapshotCullReadbackStats();
        const double avg_local =
            (rb.local_views_sum > 0u)
                ? static_cast<double>(rb.local_draws_sum) / static_cast<double>(rb.local_views_sum)
                : 0.0;
        const double avg_csm =
            (rb.csm_views_sum > 0u)
                ? static_cast<double>(rb.csm_draws_sum) / static_cast<double>(rb.csm_views_sum)
                : 0.0;
        const double avg_local_kidx =
            (rb.local_views_sum > 0u)
                ? static_cast<double>(rb.local_indices_sum) /
                      (1000.0 * static_cast<double>(rb.local_views_sum))
                : 0.0;
        const double avg_csm_kidx =
            (rb.csm_views_sum > 0u)
                ? static_cast<double>(rb.csm_indices_sum) /
                      (1000.0 * static_cast<double>(rb.csm_views_sum))
                : 0.0;
        const double views_per_batch =
            (stats_.batches_culled > 0u)
                ? static_cast<double>(stats_.views_culled) /
                      static_cast<double>(stats_.batches_culled)
                : 0.0;
        const auto lsg = Runtime::GetLocalShadowGpuStats();
        std::fprintf(stderr,
                     "[VkShadowMdiPass][5s] batches=%llu (views/b=%.1f) faces=%llu "
                     "(pcss=%llu vsm=%llu csm=%llu u32=%llu) avg_draws_local=%.1f (%.1fk idx) "
                     "avg_draws_csm=%.1f (%.1fk idx) max_bkt=%u ovf=%llu ring_waits=%llu "
                     "full_hits=%llu tgt_miss=%llu pipes=%zu\n",
                     static_cast<unsigned long long>(stats_.batches_culled), views_per_batch,
                     static_cast<unsigned long long>(stats_.faces_drawn),
                     static_cast<unsigned long long>(stats_.pcss_faces),
                     static_cast<unsigned long long>(stats_.vsm_faces),
                     static_cast<unsigned long long>(stats_.csm_cascades),
                     static_cast<unsigned long long>(stats_.u32_faces_drawn), avg_local,
                     avg_local_kidx, avg_csm, avg_csm_kidx, rb.max_bucket_draws,
                     static_cast<unsigned long long>(rb.bucket_overflows),
                     static_cast<unsigned long long>(rb.cull_ring_waits),
                     static_cast<unsigned long long>(lsg.load_full_ok),
                     static_cast<unsigned long long>(stats_.target_misses), gfx_pipelines_.size());
    }
}

bool VkShadowMdiPass::EnsureBasePipelines() {
    if (base_ready_) {
        return true;
    }
    if (!registry.IsAvailable()) {
        return false;
    }

    const vk::Device dev = instance.GetDevice();

    // 1. Batched compute culler (`shadow_cull.comp`).
    {
        const std::array<vk::DescriptorSetLayoutBinding, 9> bindings{{
            {0, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {2, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {3, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {4, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {5, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {6, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {7, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
            {8, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eCompute},
        }};
        cull_dsl_ = Check<"shadow mdi cull dsl">(dev.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::DescriptorSetLayout dsl = *cull_dsl_;
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0u,
            .size = sizeof(CullPushConstants),
        };
        cull_pipe_layout_ = Check<"shadow mdi cull pipe layout">(dev.createPipelineLayoutUnique({
            .setLayoutCount = 1u,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1u,
            .pPushConstantRanges = &pc_range,
        }));

        const vk::ShaderModule cs = CompileSPV(SHADOW_CULL_COMP, dev);
        if (!cs) {
            return false;
        }
        const vk::PipelineShaderStageCreateInfo stage{
            .stage = vk::ShaderStageFlagBits::eCompute,
            .module = cs,
            .pName = "main",
        };
        const vk::PipelineCache vk_cache =
            pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};
        cull_pipeline_ = Check<"shadow mdi cull pipe">(dev.createComputePipelineUnique(
            vk_cache, {
                          .stage = stage,
                          .layout = *cull_pipe_layout_,
                      }));
        SetObjectName(dev, *cull_pipeline_, "shadow_cull.comp");
        dev.destroyShaderModule(cs);
        if (pipeline_cache_) {
            pipeline_cache_->NoteExternalPipelineCompiled();
        }
    }

    // 2. Shared graphics MDI layout & shader modules (`shadow_mdi.vert` + lean PCSS/VSM FS).
    {
        const std::array<vk::DescriptorSetLayoutBinding, 3> bindings{{
            {0, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eVertex},
            {1, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eVertex},
            {2, vk::DescriptorType::eStorageBuffer, 1, vk::ShaderStageFlagBits::eVertex},
        }};
        gfx_dsl_ = Check<"shadow mdi gfx dsl">(dev.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::DescriptorSetLayout dsl = *gfx_dsl_;
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
            .offset = 0u,
            .size = sizeof(GfxPushConstants),
        };
        gfx_pipe_layout_ = Check<"shadow mdi gfx pipe layout">(dev.createPipelineLayoutUnique({
            .setLayoutCount = 1u,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1u,
            .pPushConstantRanges = &pc_range,
        }));

        const vk::ShaderModule vs = CompileSPV(SHADOW_MDI_VERT, dev);
        const vk::ShaderModule fs_pcss = CompileSPV(SHADOW_MDI_PCSS_FRAG, dev);
        const vk::ShaderModule fs_vsm = CompileSPV(SHADOW_MDI_VSM_FRAG, dev);
        if (!vs || !fs_pcss || !fs_vsm) {
            if (vs) dev.destroyShaderModule(vs);
            if (fs_pcss) dev.destroyShaderModule(fs_pcss);
            if (fs_vsm) dev.destroyShaderModule(fs_vsm);
            return false;
        }
        vs_mod_ = vk::UniqueShaderModule(vs, dev);
        fs_pcss_mod_ = vk::UniqueShaderModule(fs_pcss, dev);
        fs_vsm_mod_ = vk::UniqueShaderModule(fs_vsm, dev);
    }

    base_ready_ = true;
    return true;
}

vk::Pipeline VkShadowMdiPass::GetOrCreateGfxPipeline(vk::Format color_fmt, vk::Format depth_fmt,
                                                     bool has_stencil, Mode mode, bool cull_none) {
    const GfxPipeKey key{
        .color_fmt = (mode == Mode::CsmDepth) ? vk::Format::eUndefined : color_fmt,
        .depth_fmt = depth_fmt,
        .mode = static_cast<u8>(mode),
        .cull_none = static_cast<u8>(cull_none ? 1u : 0u),
        .has_stencil = static_cast<u8>(has_stencil ? 1u : 0u),
    };
    if (auto it = gfx_pipelines_.find(key); it != gfx_pipelines_.end()) {
        return *it->second;
    }

    const vk::Device dev = instance.GetDevice();
    const bool has_color = (mode != Mode::CsmDepth);

    vk::PipelineRenderingCreateInfo rend{
        .colorAttachmentCount = has_color ? 1u : 0u,
        .pColorAttachmentFormats = has_color ? &color_fmt : nullptr,
        .depthAttachmentFormat = depth_fmt,
        .stencilAttachmentFormat = has_stencil ? depth_fmt : vk::Format::eUndefined,
    };

    std::array<vk::PipelineShaderStageCreateInfo, 2> stages{};
    u32 stage_count = 1u;
    stages[0] = {
        .stage = vk::ShaderStageFlagBits::eVertex,
        .module = *vs_mod_,
        .pName = "main",
    };
    if (has_color) {
        stages[1] = {
            .stage = vk::ShaderStageFlagBits::eFragment,
            .module = (mode == Mode::LocalPcss) ? *fs_pcss_mod_ : *fs_vsm_mod_,
            .pName = "main",
        };
        stage_count = 2u;
    }

    const vk::PipelineVertexInputStateCreateInfo vi{}; // Pure BDA vertex pulling (0 bindings)
    const vk::PipelineInputAssemblyStateCreateInfo ia{
        .topology = vk::PrimitiveTopology::eTriangleList,
    };
    const vk::PipelineViewportStateCreateInfo vp{
        .viewportCount = 1u,
        .scissorCount = 1u,
    };
    const vk::PipelineRasterizationStateCreateInfo rs{
        .depthClampEnable = VK_FALSE,
        .rasterizerDiscardEnable = VK_FALSE,
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = cull_none ? vk::CullModeFlagBits::eNone : vk::CullModeFlagBits::eBack,
        .frontFace = vk::FrontFace::eCounterClockwise, // Sealed from sub_2178550 (rsDesc[8]=1 -> CCW)
        .depthBiasEnable = (mode == Mode::CsmDepth) ? VK_TRUE : VK_FALSE,
        .lineWidth = 1.0f,
    };
    const vk::PipelineMultisampleStateCreateInfo ms{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::PipelineDepthStencilStateCreateInfo ds{
        .depthTestEnable = VK_TRUE,
        .depthWriteEnable = VK_TRUE,
        // Both Local VSM/PCSS (sub_2266b40) and Directional CSM (sub_0eb0d90 @ 0x48ada34) clear
        // depth to 1.0f (Standard-Z `[0..1]`, LessOrEqual).
        .depthCompareOp = vk::CompareOp::eLessOrEqual,
        .depthBoundsTestEnable = VK_FALSE,
        .stencilTestEnable = VK_FALSE,
    };
    const vk::ColorComponentFlags color_mask =
        (mode == Mode::LocalPcss)
            ? vk::ColorComponentFlagBits::eR
            : (vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG);
    const vk::PipelineColorBlendAttachmentState cb_att{
        .blendEnable = VK_FALSE,
        .colorWriteMask = color_mask,
    };
    const vk::PipelineColorBlendStateCreateInfo cb{
        .attachmentCount = has_color ? 1u : 0u,
        .pAttachments = has_color ? &cb_att : nullptr,
    };
    const std::array<vk::DynamicState, 3> dyn_states{
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor,
        vk::DynamicState::eDepthBias,
    };
    const vk::PipelineDynamicStateCreateInfo dyn{
        .dynamicStateCount = static_cast<u32>(dyn_states.size()),
        .pDynamicStates = dyn_states.data(),
    };

    const vk::PipelineCache vk_cache =
        pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};
    auto pipe = Check<"shadow mdi gfx pipe">(dev.createGraphicsPipelineUnique(
        vk_cache, {
                      .pNext = &rend,
                      .stageCount = stage_count,
                      .pStages = stages.data(),
                      .pVertexInputState = &vi,
                      .pInputAssemblyState = &ia,
                      .pViewportState = &vp,
                      .pRasterizationState = &rs,
                      .pMultisampleState = &ms,
                      .pDepthStencilState = &ds,
                      .pColorBlendState = &cb,
                      .pDynamicState = &dyn,
                      .layout = *gfx_pipe_layout_,
                  }));
    if (pipeline_cache_) {
        pipeline_cache_->NoteExternalPipelineCompiled();
    }
    const char* pipe_name = "shadow_mdi_vsm_cullback";
    if (mode == Mode::LocalPcss) {
        pipe_name = cull_none ? "shadow_mdi_pcss_cullnone" : "shadow_mdi_pcss_cullback";
    } else if (mode == Mode::CsmDepth) {
        pipe_name = cull_none ? "shadow_mdi_csm_cullnone" : "shadow_mdi_csm_cullback";
    } else {
        pipe_name = cull_none ? "shadow_mdi_vsm_cullnone" : "shadow_mdi_vsm_cullback";
    }
    SetObjectName(dev, *pipe, pipe_name);
    const vk::Pipeline handle = *pipe;
    gfx_pipelines_.emplace(key, std::move(pipe));
    return handle;
}

bool VkShadowMdiPass::EnsureBatchCulled(u32 batch_id) {
    if (batch_id == 0u) {
        return false;
    }
    if (batch_id == active_batch_id_ && !active_batch_views_.empty()) {
        return true; // Already culled this batch in 1 compute dispatch!
    }
    if (registry.LiveInstanceCount() == 0u) {
        active_batch_id_ = 0u;
        return false; // Zero live static instances in registry -> skip empty compute cull!
    }

    if (!EnsureBasePipelines()) {
        return false;
    }
    bool has_entity_states_snap = false;
    if (!registry.TryFetchCullBatch(batch_id, active_batch_views_, &active_batch_entity_states_,
                                    &has_entity_states_snap) ||
        active_batch_views_.empty()) {
        active_batch_id_ = 0u;
        return false;
    }

    u32 inst_count = 0u;
    if (!registry.AcquireCullRingSlot(
            active_ring_, inst_count,
            active_batch_entity_states_.empty() ? nullptr : active_batch_entity_states_.data(),
            static_cast<u32>(active_batch_entity_states_.size()), has_entity_states_snap) ||
        inst_count == 0u || !active_ring_.cull_view_mapped) {
        active_batch_id_ = 0u;
        return false;
    }

    const bool shadow_gpu_lod_en =
        GetGbufLodEnvEnabled() &&
        BbSettings::Get().dbg_gbuf_mdi_gpu_lod_enable.load(std::memory_order_relaxed);
    const u32 view_count =
        std::min<u32>(static_cast<u32>(active_batch_views_.size()), kMaxCullViewsPerBatch);
    for (u32 v = 0; v < view_count; ++v) {
        GpuShadowCullView cv = active_batch_views_[v].cull;
        if (!shadow_gpu_lod_en) {
            cv.view_flags &= ~kCullViewFlagGpuLod;
        }
        cv.max_draws_per_bucket = active_ring_.max_draws_per_view_bucket;
        cv.output_view_idx = v;
        active_ring_.cull_view_mapped[v] = cv;
    }
    registry.FlushCullViewBuffer(active_ring_.ring_idx, view_count);

    const vk::Buffer mesh_hot_buf = registry.MeshHotBuffer();
    const vk::Buffer inst_buf = registry.InstanceBuffer();
    const vk::Buffer dg_buf = registry.DrawGroupBuffer();
    const vk::Buffer entity_lod_buf = registry.EntityLodBuffer();
    if (!mesh_hot_buf || !inst_buf || !dg_buf || !entity_lod_buf) {
        active_batch_id_ = 0u;
        return false;
    }

    const CullPushConstants pc{
        .instance_count = inst_count,
        .view_count = view_count,
        .max_draws_per_bucket = active_ring_.max_draws_per_view_bucket,
        .pad0 = 0u,
    };
    const u32 groups_x = (inst_count + 63u) / 64u;
    const u64 count_clear_bytes =
        static_cast<u64>(kMaxCullViewsPerBatch) * (kNumShadowMdiBuckets + 1u) * sizeof(u32);

    // Batched compute dispatch strictly outside `vkCmdBeginRendering` + single Sync2 barrier.
    const bool is_csm_batch = (active_batch_views_[0].pass_kind == 1u);
    scheduler.EndRendering();
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Shadow_CascadeAtlas);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        // Avoid baking transient first-call `view_count`/`inst_count` into the cached profiler label;
        // exact live `views/b` average is reported in `[VkShadowMdiPass][5s]`.
        prof->Mark(0x9A71FE50ULL + (is_csm_batch ? 1ULL : 0ULL), [is_csm_batch] {
            return fmt::format("ShadowMdi:Cull ({}) [VULKAN-NATIVE]",
                               is_csm_batch ? "CSM" : "Local");
        });
    }
    // Throttle GPU->Host stats readback copies (DC-4): always in DryRunAudit, on first batch,
    // every 100 ms during `[AB-SNAPSHOT]`, or every 500 ms in Active mode.
    const u64 rb_now_ns = static_cast<u64>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
    const bool ab_snap_active =
        BbSettings::Get().dbg_ab_snapshot_active.load(std::memory_order_relaxed);
    const bool need_rb_copy =
        static_cast<bool>(active_ring_.draw_count_readback_buf) &&
        ((GetShadowMdiMode() == ShadowMdiMode::DryRunAudit) || (last_rb_copy_ns_ == 0u) ||
         (ab_snap_active && (rb_now_ns - last_rb_copy_ns_ >= 100'000'000ULL)) ||
         (rb_now_ns - last_rb_copy_ns_ >= 500'000'000ULL));
    if (need_rb_copy) {
        last_rb_copy_ns_ = rb_now_ns;
    }

    const vk::Pipeline cull_pipe = *cull_pipeline_;
    const vk::PipelineLayout cull_layout = *cull_pipe_layout_;
    const ShadowMdiRingSlot ring = active_ring_;

    scheduler.RecordCrumb({.name = "ShadowMdi:Cull"}, [=](vk::CommandBuffer cmdbuf) {
        cmdbuf.fillBuffer(ring.draw_count_buf, 0u, count_clear_bytes, 0u);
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
            {inst_buf, 0u, VK_WHOLE_SIZE},
            {dg_buf, 0u, VK_WHOLE_SIZE},
            {ring.entity_state_buf, 0u, VK_WHOLE_SIZE},
            {ring.cull_view_buf, 0u, VK_WHOLE_SIZE},
            {ring.indirect_cmd_buf, 0u, VK_WHOLE_SIZE},
            {ring.visible_inst_buf, 0u, VK_WHOLE_SIZE},
            {ring.draw_count_buf, 0u, VK_WHOLE_SIZE},
            {entity_lod_buf, 0u, VK_WHOLE_SIZE},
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
        cmdbuf.dispatch(groups_x, view_count, 1u);

        const vk::MemoryBarrier2 comp_to_draw{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eDrawIndirect |
                            vk::PipelineStageFlagBits2::eVertexShader |
                            (need_rb_copy ? vk::PipelineStageFlagBits2::eTransfer
                                          : vk::PipelineStageFlagBits2{}),
            .dstAccessMask = vk::AccessFlagBits2::eIndirectCommandRead |
                             vk::AccessFlagBits2::eShaderStorageRead |
                             (need_rb_copy ? vk::AccessFlagBits2::eTransferRead
                                           : vk::AccessFlagBits2{}),
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &comp_to_draw,
        });
        if (need_rb_copy) {
            const vk::BufferCopy rb_copy{
                .srcOffset = 0u,
                .dstOffset = ring.draw_count_readback_offset,
                .size = count_clear_bytes,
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
                .size = count_clear_bytes,
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .bufferMemoryBarrierCount = 1u,
                .pBufferMemoryBarriers = &rb_to_host,
            });
        }
    });

    active_batch_id_ = batch_id;
    registry.MarkCullRingBatchMeta(active_ring_.ring_idx, view_count, is_csm_batch, need_rb_copy);
    registry.MarkCullRingSlotUsed(active_ring_.ring_idx, scheduler.CurrentTick());
    ++stats_.batches_culled;
    stats_.views_culled += view_count;
    return true;
}

bool VkShadowMdiPass::ExecuteLocalShadowFace(u32 batch_id, u32 view_idx, u32 expected_dim,
                                             VideoCore::Image& color_img, u32 color_layer,
                                             VideoCore::Image& depth_img, u32 depth_layer,
                                             bool is_pcss_mode) {
    if (!EnsureBatchCulled(batch_id) || view_idx >= active_batch_views_.size()) {
        return false;
    }
    if (!color_img.backing || !depth_img.backing) {
        return false;
    }

    const auto& view = active_batch_views_[view_idx];
    const u32 dim = (expected_dim != 0u) ? expected_dim : view.viewport_dim;
    if (dim == 0u || color_img.info.size.width != dim || color_img.info.size.height != dim ||
        depth_img.info.size.width != dim || depth_img.info.size.height != dim) {
        return false;
    }

    const vk::Format color_fmt = color_img.backing->image.image_ci.format;
    const vk::Format depth_fmt = depth_img.backing->image.image_ci.format;
    const bool has_stencil =
        (depth_img.aspect_mask & vk::ImageAspectFlagBits::eStencil) != vk::ImageAspectFlags{};
    const Mode mode = is_pcss_mode ? Mode::LocalPcss : Mode::LocalVsm;

    const vk::Pipeline pipe_back =
        GetOrCreateGfxPipeline(color_fmt, depth_fmt, has_stencil, mode, /*cull_none=*/false);
    const vk::Pipeline pipe_none =
        GetOrCreateGfxPipeline(color_fmt, depth_fmt, has_stencil, mode, /*cull_none=*/true);
    if (!pipe_back || !pipe_none) {
        return false;
    }

    const VideoCore::SubresourceRange color_range{
        .base = {.level = 0u, .layer = color_layer},
        .extent = {.levels = 1u, .layers = 1u},
    };
    const VideoCore::SubresourceRange depth_range{
        .base = {.level = 0u, .layer = depth_layer},
        .extent = {.levels = 1u, .layers = 1u},
    };

    VideoCore::ImageViewInfo color_vi{};
    color_vi.type = Gcn::ImageType::Color2D;
    color_vi.format = color_fmt;
    color_vi.range = color_range;
    const vk::ImageView color_view = *color_img.FindView(color_vi).image_view;

    VideoCore::ImageViewInfo depth_vi{};
    depth_vi.type = Gcn::ImageType::Color2D;
    depth_vi.format = depth_fmt;
    depth_vi.range = depth_range;
    depth_vi.is_storage = true; // Matches FindDepthTarget (ImageViewInfo::DepthBuffer) 1:1 so legacy draws reuse this open pass!
    const vk::ImageView depth_view = *depth_img.FindView(depth_vi).image_view;
    if (!color_view || !depth_view) {
        return false;
    }

    scheduler.EndRendering();
    // Fold deferred pending clears straight into LOAD_OP_CLEAR when matching this exact slice
    // (saves 2 separate vkCmdClear*Image + 2 layout transitions per face!).
    bool fold_color_clear = false;
    std::array<u32, 4> color_clear_val{};
    if (auto& pc = color_img.backing->pending_clear;
        pc.kind == VideoCore::Image::BackingImage::PendingClear::Kind::Color &&
        pc.base_level == 0u && pc.base_layer == color_layer && pc.level_count == 1u &&
        pc.layer_count == 1u) {
        fold_color_clear = true;
        color_clear_val = pc.color;
        pc = {};
    } else {
        runtime.FlushPendingClear(&color_img);
    }
    bool fold_depth_clear = false;
    bool fold_stencil_clear = false;
    std::array<u32, 4> depth_clear_val{};
    if (auto& pc = depth_img.backing->pending_clear;
        pc.kind == VideoCore::Image::BackingImage::PendingClear::Kind::DepthStencil &&
        pc.base_level == 0u && pc.base_layer == depth_layer && pc.level_count == 1u &&
        pc.layer_count == 1u) {
        fold_depth_clear = (pc.ds_aspect_mask & 1u) != 0u;
        fold_stencil_clear = has_stencil && ((pc.ds_aspect_mask & 2u) != 0u);
        depth_clear_val[0] = std::bit_cast<u32>(pc.depth);
        depth_clear_val[1] = pc.stencil;
        pc = {};
    } else {
        runtime.FlushPendingClear(&depth_img);
    }

    const vk::ImageLayout depth_layout = has_stencil
                                             ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                             : vk::ImageLayout::eDepthAttachmentOptimal;
    runtime.Transit(&color_img, vk::ImageLayout::eColorAttachmentOptimal,
                    vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                    vk::AccessFlagBits2::eColorAttachmentRead |
                        vk::AccessFlagBits2::eColorAttachmentWrite,
                    color_range);
    runtime.Transit(&depth_img, depth_layout,
                    vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                        vk::PipelineStageFlagBits2::eLateFragmentTests,
                    vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                        vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
                    depth_range);
    runtime.FlushImageBarriers();

    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Shadow_CascadeAtlas);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(0x9A71FE52ULL + (is_pcss_mode ? 0ULL : 1ULL) + (static_cast<u64>(dim) << 8u),
                   [dim, is_pcss_mode] {
                       return fmt::format("ShadowMdi:Local ({}x{}, {}) [VULKAN-NATIVE]", dim, dim,
                                          is_pcss_mode ? "PCSS" : "VSM");
                   });
    }

    RenderState rs{};
    rs.color_attachments[0].image_view = color_view;
    rs.color_attachments[0].image_layout = vk::ImageLayout::eColorAttachmentOptimal;
    rs.color_attachments[0].clear_value = color_clear_val;
    rs.color_attachments[0].is_clear = fold_color_clear ? 1u : 0u;
    rs.depth_stencil_attachment.image_view = depth_view;
    rs.depth_stencil_attachment.image_layout = depth_layout;
    rs.depth_stencil_attachment.clear_value = depth_clear_val;
    rs.depth_stencil_attachment.has_depth = true;
    rs.depth_stencil_attachment.depth_clear = fold_depth_clear;
    rs.depth_stencil_attachment.has_stencil = has_stencil;
    rs.depth_stencil_attachment.stencil_clear = fold_stencil_clear;
    rs.width = static_cast<u16>(dim);
    rs.height = static_cast<u16>(dim);
    rs.num_layers = 1u;
    rs.num_color_attachments = 1u;
    rs.secondary_contents = 0u;
    scheduler.BeginRendering(rs);

    GfxPushConstants pc{};
    std::memcpy(pc.vp_row0, view.vp_row0, 16u);
    std::memcpy(pc.vp_row1, view.vp_row1, 16u);
    std::memcpy(pc.vp_row2, view.vp_row2, 16u);
    std::memcpy(pc.vp_row3, view.vp_row3, 16u);
    std::memcpy(pc.eye_inv_far, view.eye_inv_far, 16u);

    const vk::PipelineLayout gfx_layout = *gfx_pipe_layout_;
    const vk::Buffer mesh_hot_buf = registry.MeshHotBuffer();
    const vk::Buffer inst_buf = registry.InstanceBuffer();
    const vk::Buffer mega_u16 = registry.IndexMegaBufferU16();
    const vk::Buffer mega_u32 = registry.IndexMegaBufferU32();
    const bool has_b0 = registry.BucketMeshCount(0u) > 0u;
    const bool has_b1 = registry.BucketMeshCount(1u) > 0u;
    const bool has_b2 = registry.BucketMeshCount(2u) > 0u;
    const bool has_b3 = registry.BucketMeshCount(3u) > 0u;
    const bool has_u32 = has_b2 || has_b3;
    const ShadowMdiRingSlot ring = active_ring_;
    const u32 max_draws = ring.max_draws_per_view_bucket;
    const float bias_const = view.depth_bias_const;
    const float bias_slope = view.depth_bias_slope;

    scheduler.RecordCrumb({.name = "ShadowMdi:DrawLocal"}, [=](vk::CommandBuffer cmdbuf) {
        if (!has_b0 && !has_b1 && !has_b2 && !has_b3) {
            return;
        }
        // Exact PS4 GCN Y-flipped viewport (`yoffset=dim/2, yscale=-dim/2 -> y=dim, height=-dim`).
        const vk::Viewport vp{0.0f, static_cast<float>(dim), static_cast<float>(dim),
                              -static_cast<float>(dim), 0.0f, 1.0f};
        const vk::Rect2D sc{{0, 0}, {dim, dim}};
        cmdbuf.setViewport(0u, 1u, &vp);
        cmdbuf.setScissor(0u, 1u, &sc);
        cmdbuf.setDepthBias(bias_const, 0.0f, bias_slope);

        const std::array<vk::DescriptorBufferInfo, 3> buf_infos{{
            {mesh_hot_buf, 0u, VK_WHOLE_SIZE},
            {inst_buf, 0u, VK_WHOLE_SIZE},
            {ring.visible_inst_buf, 0u, VK_WHOLE_SIZE},
        }};
        const std::array<vk::WriteDescriptorSet, 3> writes{{
            {.dstBinding = 0u,
             .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .pBufferInfo = &buf_infos[0]},
            {.dstBinding = 1u,
             .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .pBufferInfo = &buf_infos[1]},
            {.dstBinding = 2u,
             .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .pBufferInfo = &buf_infos[2]},
        }};
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, gfx_layout, 0u, writes);
        cmdbuf.pushConstants(gfx_layout,
                             vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                             0u, sizeof(pc), &pc);

        auto issue_draw = [&](u32 bucket_id) {
            const u32 count_idx = view_idx * kNumShadowMdiBuckets + bucket_id;
            const u64 cmd_off =
                static_cast<u64>(count_idx) * max_draws * sizeof(GpuIndirectDrawCmd);
            const u64 cnt_off = static_cast<u64>(count_idx) * sizeof(u32);
            cmdbuf.drawIndexedIndirectCount(ring.indirect_cmd_buf, cmd_off, ring.draw_count_buf,
                                            cnt_off, max_draws, sizeof(GpuIndirectDrawCmd));
        };

        // Group by pipeline to minimize pipeline switches and skip any empty buckets completely.
        // LocalShadow u16 CullBack draws bucket 4 (near room walls/furniture < 4m, r <= 8m) FIRST
        // for maximum Early-Z rejection of distant outdoor geometry behind room walls.
        if (has_b0 || has_b2) {
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipe_back);
            if (has_b0) {
                cmdbuf.bindIndexBuffer(mega_u16, 0u, vk::IndexType::eUint16);
                issue_draw(4u); // Near Early-Z occluders first
                issue_draw(0u); // Far geometry second
            }
            if (has_b2) {
                cmdbuf.bindIndexBuffer(mega_u32, 0u, vk::IndexType::eUint32);
                issue_draw(2u);
            }
        }
        if (has_b1 || has_b3) {
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipe_none);
            if (has_b1) {
                cmdbuf.bindIndexBuffer(mega_u16, 0u, vk::IndexType::eUint16);
                issue_draw(1u);
            }
            if (has_b3) {
                cmdbuf.bindIndexBuffer(mega_u32, 0u, vk::IndexType::eUint32);
                issue_draw(3u);
            }
        }
    });

    // Leave RenderPass OPEN so immediately following inline legacy fallback/dynamic draws on this
    // exact face reuse the same vkCmdBeginRendering without an ROP/HTILE flush! (Any barrier,
    // SaveStatic copy, secondary cmdbuf, or new target automatically calls scheduler.EndRendering().)
    // MANDATORY Invariant #5: invalidate dynamic state cache after helper graphics binds!
    scheduler.GetDynamicState().Invalidate();

    const u64 cur_tick = scheduler.CurrentTick();
    color_img.gpu_write_tick = cur_tick;
    depth_img.gpu_write_tick = cur_tick;
    // Pin ring slot to the latest tick across all faces of the batch (guards mid-batch submits).
    registry.MarkCullRingSlotUsed(active_ring_.ring_idx, cur_tick);

    ++stats_.faces_drawn;
    if (is_pcss_mode) {
        ++stats_.pcss_faces;
    } else {
        ++stats_.vsm_faces;
    }
    if (has_u32) {
        ++stats_.u32_faces_drawn;
    }
    MaybeLogPeriodicStats();
    return true;
}

bool VkShadowMdiPass::ExecuteCsmCascade(u32 batch_id, u32 view_idx, u32 cascade_idx,
                                        VideoCore::Image& depth_img) {
    if (cascade_idx >= 4u || !EnsureBatchCulled(batch_id) ||
        view_idx >= active_batch_views_.size()) {
        return false;
    }
    if (!depth_img.backing) {
        return false;
    }

    const u32 host_w = depth_img.backing->image.image_ci.extent.width;
    const u32 host_h = depth_img.backing->image.image_ci.extent.height;
    const u32 qw = host_w >> 1;
    const u32 qh = host_h >> 1;
    if (qw == 0u || qh == 0u) {
        return false;
    }
    const u32 qx = (cascade_idx & 1u) ? qw : 0u;
    const u32 qy = (cascade_idx >= 2u) ? qh : 0u;

    const vk::Format depth_fmt = depth_img.backing->image.image_ci.format;
    const bool has_stencil =
        (depth_img.aspect_mask & vk::ImageAspectFlagBits::eStencil) != vk::ImageAspectFlags{};

    const vk::Pipeline pipe_back = GetOrCreateGfxPipeline(
        vk::Format::eUndefined, depth_fmt, has_stencil, Mode::CsmDepth, /*cull_none=*/false);
    const vk::Pipeline pipe_none = GetOrCreateGfxPipeline(
        vk::Format::eUndefined, depth_fmt, has_stencil, Mode::CsmDepth, /*cull_none=*/true);
    if (!pipe_back || !pipe_none) {
        return false;
    }

    const VideoCore::SubresourceRange depth_range{
        .base = {.level = 0u, .layer = 0u},
        .extent = {.levels = 1u, .layers = 1u},
    };
    VideoCore::ImageViewInfo depth_vi{};
    depth_vi.type = Gcn::ImageType::Color2D;
    depth_vi.format = depth_fmt;
    depth_vi.range = depth_range;
    depth_vi.is_storage = true; // Matches FindDepthTarget 1:1 so legacy CSM draws reuse this open pass!
    const vk::ImageView depth_view = *depth_img.FindView(depth_vi).image_view;
    if (!depth_view) {
        return false;
    }

    const vk::ImageLayout depth_layout = has_stencil
                                             ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                             : vk::ImageLayout::eDepthAttachmentOptimal;
    RenderState rs{};
    rs.depth_stencil_attachment.image_view = depth_view;
    rs.depth_stencil_attachment.image_layout = depth_layout;
    rs.depth_stencil_attachment.has_depth = true;
    rs.depth_stencil_attachment.depth_clear = false;
    rs.depth_stencil_attachment.has_stencil = has_stencil;
    rs.depth_stencil_attachment.stencil_clear = false;
    rs.width = static_cast<u16>(host_w);
    rs.height = static_cast<u16>(host_h);
    rs.num_layers = 1u;
    rs.num_color_attachments = 0u;
    rs.secondary_contents = 0u;

    const bool has_pending_clear =
        depth_img.backing->pending_clear.kind !=
        VideoCore::Image::BackingImage::PendingClear::Kind::None;
    const bool already_in_layout = (depth_img.GetSubresourceState(0u, 0u).layout == depth_layout);
    const bool reuse_open_pass =
        !has_pending_clear && already_in_layout && scheduler.IsRenderingWith(rs);

    if (!reuse_open_pass) {
        scheduler.EndRendering();
        runtime.FlushPendingClear(&depth_img);
        runtime.Transit(&depth_img, depth_layout,
                        vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                            vk::PipelineStageFlagBits2::eLateFragmentTests,
                        vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                            vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
                        depth_range);
        runtime.FlushImageBarriers();
    }

    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Shadow_CascadeAtlas);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        const u64 prof_key = 0x9A71FE54ULL + (static_cast<u64>(cascade_idx) << 4u) +
                             (static_cast<u64>(qw) << 8u);
        auto desc = [cascade_idx, qw, qh] {
            return fmt::format("ShadowMdi:CSM (Q{}, {}x{}) [VULKAN-NATIVE]", cascade_idx, qw, qh);
        };
        if (reuse_open_pass) {
            prof->MarkInline(prof_key, std::move(desc));
        } else {
            prof->Mark(prof_key, std::move(desc));
        }
    }

    if (!reuse_open_pass) {
        scheduler.BeginRendering(rs);
    }

    const auto& view = active_batch_views_[view_idx];
    GfxPushConstants pc{};
    std::memcpy(pc.vp_row0, view.vp_row0, 16u);
    std::memcpy(pc.vp_row1, view.vp_row1, 16u);
    std::memcpy(pc.vp_row2, view.vp_row2, 16u);
    std::memcpy(pc.vp_row3, view.vp_row3, 16u);
    std::memcpy(pc.eye_inv_far, view.eye_inv_far, 16u);

    const float guest_w = static_cast<float>(std::max<u32>(depth_img.info.size.width, 1u));
    const float target_scale_x = static_cast<float>(host_w) / guest_w;
    bool db_en = (view.depth_bias_slope != 0.0f || view.depth_bias_const != 0.0f);
    float db_const = view.depth_bias_const;
    float db_clamp = 0.0f;
    float db_slope = view.depth_bias_slope;
    ApplyCsmDepthBias(/*is_csm_shadow_pass=*/true, target_scale_x, /*depth_write_eligible=*/true,
                      db_en, db_const, db_clamp, db_slope);
    if (!instance.IsDepthBiasClampSupported()) {
        db_clamp = 0.0f;
    }

    const vk::PipelineLayout gfx_layout = *gfx_pipe_layout_;
    const vk::Buffer mesh_hot_buf = registry.MeshHotBuffer();
    const vk::Buffer inst_buf = registry.InstanceBuffer();
    const vk::Buffer mega_u16 = registry.IndexMegaBufferU16();
    const vk::Buffer mega_u32 = registry.IndexMegaBufferU32();
    const bool has_b0 = registry.BucketMeshCount(0u) > 0u;
    const bool has_b1 = registry.BucketMeshCount(1u) > 0u;
    const bool has_b2 = registry.BucketMeshCount(2u) > 0u;
    const bool has_b3 = registry.BucketMeshCount(3u) > 0u;
    const bool has_u32 = has_b2 || has_b3;
    const ShadowMdiRingSlot ring = active_ring_;
    const u32 max_draws = ring.max_draws_per_view_bucket;

    scheduler.RecordCrumb({.name = "ShadowMdi:DrawCsm"}, [=](vk::CommandBuffer cmdbuf) {
        if (!has_b0 && !has_b1 && !has_b2 && !has_b3) {
            return;
        }
        // Exact PS4 GCN Y-flipped quadrant viewport matching sub_0eacb30 op=1 (`qx, qy, qw, qh`).
        const vk::Viewport vp{static_cast<float>(qx), static_cast<float>(qy + qh),
                              static_cast<float>(qw), -static_cast<float>(qh), 0.0f, 1.0f};
        const vk::Rect2D sc{{static_cast<s32>(qx), static_cast<s32>(qy)}, {qw, qh}};
        cmdbuf.setViewport(0u, 1u, &vp);
        cmdbuf.setScissor(0u, 1u, &sc);
        cmdbuf.setDepthBias(db_const, db_clamp, db_slope);

        const std::array<vk::DescriptorBufferInfo, 3> buf_infos{{
            {mesh_hot_buf, 0u, VK_WHOLE_SIZE},
            {inst_buf, 0u, VK_WHOLE_SIZE},
            {ring.visible_inst_buf, 0u, VK_WHOLE_SIZE},
        }};
        const std::array<vk::WriteDescriptorSet, 3> writes{{
            {.dstBinding = 0u,
             .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .pBufferInfo = &buf_infos[0]},
            {.dstBinding = 1u,
             .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .pBufferInfo = &buf_infos[1]},
            {.dstBinding = 2u,
             .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .pBufferInfo = &buf_infos[2]},
        }};
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, gfx_layout, 0u, writes);
        cmdbuf.pushConstants(gfx_layout,
                             vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                             0u, sizeof(pc), &pc);

        auto issue_draw = [&](u32 bucket_id) {
            const u32 count_idx = view_idx * kNumShadowMdiBuckets + bucket_id;
            const u64 cmd_off =
                static_cast<u64>(count_idx) * max_draws * sizeof(GpuIndirectDrawCmd);
            const u64 cnt_off = static_cast<u64>(count_idx) * sizeof(u32);
            cmdbuf.drawIndexedIndirectCount(ring.indirect_cmd_buf, cmd_off, ring.draw_count_buf,
                                            cnt_off, max_draws, sizeof(GpuIndirectDrawCmd));
        };

        if (has_b0 || has_b2) {
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipe_back);
            if (has_b0) {
                cmdbuf.bindIndexBuffer(mega_u16, 0u, vk::IndexType::eUint16);
                issue_draw(0u);
            }
            if (has_b2) {
                cmdbuf.bindIndexBuffer(mega_u32, 0u, vk::IndexType::eUint32);
                issue_draw(2u);
            }
        }
        if (has_b1 || has_b3) {
            cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipe_none);
            if (has_b1) {
                cmdbuf.bindIndexBuffer(mega_u16, 0u, vk::IndexType::eUint16);
                issue_draw(1u);
            }
            if (has_b3) {
                cmdbuf.bindIndexBuffer(mega_u32, 0u, vk::IndexType::eUint32);
                issue_draw(3u);
            }
        }
    });

    // Leave RenderPass OPEN so immediately following legacy CSM draws reuse the same pass (0 HTILE flush).
    // MANDATORY Invariant #5: invalidate dynamic state cache after helper graphics binds!
    scheduler.GetDynamicState().Invalidate();

    const u64 cur_tick = scheduler.CurrentTick();
    depth_img.gpu_write_tick = cur_tick;
    registry.MarkCullRingSlotUsed(active_ring_.ring_idx, cur_tick);

    ++stats_.csm_cascades;
    if (has_u32) {
        ++stats_.u32_faces_drawn;
    }
    MaybeLogPeriodicStats();
    return true;
}

} // namespace Vulkan

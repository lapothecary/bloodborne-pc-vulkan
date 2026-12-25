// SPDX-License-Identifier: GPL-2.0-or-later
#include "render/vk_gbuf_mdi.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

#include <fmt/format.h>

#include "bbport_settings.h"
#include "bbgpu/shaders/gbuf_cull_comp.h"
#include "bbgpu/shaders/gbuf_mdi_1l_frag.h"
#include "bbgpu/shaders/gbuf_mdi_2l_alb_frag.h"
#include "bbgpu/shaders/gbuf_mdi_2l_full_frag.h"
#include "bbgpu/shaders/gbuf_mdi_cutout_1l_frag.h"
#include "bbgpu/shaders/gbuf_mdi_vert.h"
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
    u32 bisect_min_inst; // 0xFFFFFFFFu = disabled
    u32 bisect_max_inst;
};
static_assert(sizeof(GbufCullPushConstants) == 16u);

std::mutex g_gbuf_mdi_inst_mutex;
VkGbufMdiPass* g_gbuf_mdi_active = nullptr;

} // namespace

VkGbufMdiPass::VkGbufMdiPass(const Instance& instance_, Scheduler& scheduler_, Runtime& runtime_,
                             StaticMeshRegistry& registry_, BindlessRegistry& bindless_)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_}, registry{registry_},
      bindless{bindless_}, mode_{GetGbufMdiMode()} {
    std::scoped_lock lk{g_gbuf_mdi_inst_mutex};
    g_gbuf_mdi_active = this;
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
                 "buckets=%u [incl. NearEarlyZ<16m] | Set0=PushDesc Set1=ReservedCharMV "
                 "Set2=Bindless)\n",
                 static_cast<unsigned>(mode_), kNumGbufMdiBuckets);
    std::fflush(stderr);
    return true;
}

bool VkGbufMdiPass::EnsureGraphicsPipelines(const std::array<vk::Format, 6>& color_formats,
                                            vk::Format depth_format, bool motion_mrt) {
    if (gfx_pipelines_ready_ && cached_color_formats_ == color_formats &&
        cached_depth_format_ == depth_format && cached_motion_mrt_ == motion_mrt) {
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
    const vk::ShaderModule vs_mod = CompileSPV(GBUF_MDI_VERT, dev);
    const vk::ShaderModule fs_1l_mod = CompileSPV(GBUF_MDI_1L_FRAG, dev);
    const vk::ShaderModule fs_2l_alb_mod = CompileSPV(GBUF_MDI_2L_ALB_FRAG, dev);
    const vk::ShaderModule fs_2l_full_mod = CompileSPV(GBUF_MDI_2L_FULL_FRAG, dev);
    const vk::ShaderModule fs_cutout_1l_mod = CompileSPV(GBUF_MDI_CUTOUT_1L_FRAG, dev);
    if (!vs_mod || !fs_1l_mod || !fs_2l_alb_mod || !fs_2l_full_mod || !fs_cutout_1l_mod) {
        if (vs_mod) dev.destroyShaderModule(vs_mod);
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
    const vk::PipelineDepthStencilStateCreateInfo ds{
        .depthTestEnable = VK_TRUE,
        .depthWriteEnable = VK_TRUE,
        // Bloodborne Main Scene Forward-Z (`depthFunc = 3` LessEqual, clear = 1.0, sky >= 0.99999;
        // sealed from `GXStatePresetCacheAndDebugProps.cpp:649-652` preset +0x1d0 -> DSS +0x6598).
        .depthCompareOp = vk::CompareOp::eLessOrEqual,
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

    auto build_one = [&](u32 vertex_mode, vk::ShaderModule fs_mod, bool cull_none,
                         const char* dbg_name) -> vk::UniquePipeline {
        const vk::SpecializationMapEntry spec_entry{
            .constantID = 0u,
            .offset = 0u,
            .size = sizeof(u32),
        };
        const vk::SpecializationInfo spec_info{
            .mapEntryCount = 1u,
            .pMapEntries = &spec_entry,
            .dataSize = sizeof(u32),
            .pData = &vertex_mode,
        };
        const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
            {
                .stage = vk::ShaderStageFlagBits::eVertex,
                .module = vs_mod,
                .pName = "main",
                .pSpecializationInfo = &spec_info,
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
            .pDepthStencilState = &ds,
            .pColorBlendState = &cb,
            .pDynamicState = &dyn,
            .layout = *gfx_pipe_layout_,
        };
        auto [res, pipe] = dev.createGraphicsPipelineUnique({}, ci);
        if (res != vk::Result::eSuccess) {
            return {};
        }
        Vulkan::SetObjectName(dev, *pipe, dbg_name);
        return std::move(pipe);
    };

    auto p1b = build_one(0u, fs_1l_mod, false, "GbufMdiPipe_1L_CullBack");
    auto p1n = build_one(0u, fs_1l_mod, true, "GbufMdiPipe_1L_CullNone");
    auto p2ab = build_one(1u, fs_2l_alb_mod, false, "GbufMdiPipe_2LAlb_CullBack");
    auto p2an = build_one(1u, fs_2l_alb_mod, true, "GbufMdiPipe_2LAlb_CullNone");
    auto p2fb = build_one(2u, fs_2l_full_mod, false, "GbufMdiPipe_2LFull_CullBack");
    auto p2fn = build_one(2u, fs_2l_full_mod, true, "GbufMdiPipe_2LFull_CullNone");
    auto pcb = build_one(0u, fs_cutout_1l_mod, false, "GbufMdiPipe_Cutout1L_CullBack");
    auto pcn = build_one(0u, fs_cutout_1l_mod, true, "GbufMdiPipe_Cutout1L_CullNone");

    dev.destroyShaderModule(vs_mod);
    dev.destroyShaderModule(fs_1l_mod);
    dev.destroyShaderModule(fs_2l_alb_mod);
    dev.destroyShaderModule(fs_2l_full_mod);
    dev.destroyShaderModule(fs_cutout_1l_mod);

    if (!p1b || !p1n || !p2ab || !p2an || !p2fb || !p2fn || !pcb || !pcn) {
        std::fprintf(stderr, "[VkGbufMdiPass][ERR] Failed to compile 8 native 6-MRT G-Buffer MDI PSOs!\n");
        std::fflush(stderr);
        return false;
    }

    // P0-3: Defer destruction of all 8 replaced pipelines until in-flight frames retire
    // (closes VUID-vkDestroyPipeline-pipeline-00765 on format/target transitions).
    const std::array<vk::Pipeline, 8> old_pipes = {
        gfx_pipe_1l_back_.release(),
        gfx_pipe_1l_none_.release(),
        gfx_pipe_2l_alb_back_.release(),
        gfx_pipe_2l_alb_none_.release(),
        gfx_pipe_2l_full_back_.release(),
        gfx_pipe_2l_full_none_.release(),
        gfx_pipe_cutout_1l_back_.release(),
        gfx_pipe_cutout_1l_none_.release(),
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
    gfx_pipe_1l_back_ = std::move(p1b);
    gfx_pipe_1l_none_ = std::move(p1n);
    gfx_pipe_2l_alb_back_ = std::move(p2ab);
    gfx_pipe_2l_alb_none_ = std::move(p2an);
    gfx_pipe_2l_full_back_ = std::move(p2fb);
    gfx_pipe_2l_full_none_ = std::move(p2fn);
    gfx_pipe_cutout_1l_back_ = std::move(pcb);
    gfx_pipe_cutout_1l_none_ = std::move(pcn);
    cached_color_formats_ = color_formats;
    cached_depth_format_ = depth_format;
    cached_motion_mrt_ = motion_mrt;
    gfx_pipelines_ready_ = true;

    std::fprintf(stderr,
                 "[VkGbufMdiPass] Compiled 8 native %s G-Buffer MDI PSOs "
                 "(1L/2LAlb/2LFull/Cutout1L x CullBack/CullNone | depth_fmt=%u stencil=%u | Early-Z <16m)\n",
                 motion_mrt ? "7-MRT Motion (0xBF)" : "6-MRT (0x3F)",
                 static_cast<unsigned>(depth_format), has_stencil ? 1u : 0u);
    std::fflush(stderr);
    return true;
}

bool VkGbufMdiPass::ExecuteFrame(u32 frame_id, const GbufMdiTargetAudit& target_audit,
                                 const GbufMdiRenderTargets* render_targets) {
    if (!IsEnabled()) {
        return false;
    }
    if (!EnsurePipelines()) {
        return false;
    }

    const bool bisect_on =
        BbSettings::Get().dbg_gbuf_mdi_bisect_enable.load(std::memory_order_relaxed);
    if (!scratch_live_mat_ids_) {
        scratch_live_mat_ids_ = std::make_unique<u8[]>(kMaxStaticMeshEntities);
    }
    if (bisect_on && !scratch_live_mat_srcs_) {
        scratch_live_mat_srcs_ = std::make_unique<u8[]>(kMaxStaticMeshEntities);
    }
    GbufMdiFrameSubmit frame{};
    u32 live_mat_count = 0u;
    GbufLiveMatIdAudit lset_audit{};
    if (!registry.TryFetchGbufFrame(frame_id, frame, scratch_live_mat_ids_.get(),
                                    kMaxStaticMeshEntities, &live_mat_count, &lset_audit,
                                    bisect_on ? scratch_live_mat_srcs_.get() : nullptr)) {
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

    bool can_render_active = false;
    if (want_render_active) {
        can_render_active = EnsureGraphicsPipelines(
            render_targets->color_formats, render_targets->depth_format, render_targets->motion_mrt);
    }
    stats_.last_rendered_active = can_render_active;

    // Wave 1 Step 3.3b: In Active mode, when ForceLegacy A/B or an unexpected target fallback
    // blocks rendering, skip `AcquireGbufCullRingSlot` + `gbuf_cull.comp` + readback completely
    // (0 idle GPU compute work). Keep `DryRunAudit` (`=2`) culling and readback intact.
    if (mode_ == GbufMdiMode::Active && !can_render_active) {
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
    if (!registry.AcquireGbufCullRingSlot(ring, inst_count, scratch_live_mat_ids_.get(),
                                          live_mat_count) ||
        inst_count == 0u || !ring.cull_view_mapped) {
        MaybeLogPeriodicStats();
        return false;
    }

    GpuGbufCullView cv = frame.cull;
    cv.max_draws_per_bucket = ring.max_draws_per_bucket;
    // Wave 1 Step 3.3a: all 4 static G-Buffer MDI buckets `{1L, 2LAlb, 2LFull, Cutout1L}` active.
    cv.bucket_enable_mask = kGbufMdiActiveBucketMask;
    *ring.cull_view_mapped = cv;
    registry.FlushGbufCullViewBuffer(ring.ring_idx);

    if (can_render_active && ring.frame_ubo_mapped) {
        GpuGbufFrameUbo ubo{};
        std::memcpy(ubo.vp_row0, frame.vp_row0, 16u);
        std::memcpy(ubo.vp_row1, frame.vp_row1, 16u);
        std::memcpy(ubo.vp_row2, frame.vp_row2, 16u);
        std::memcpy(ubo.vp_row3, frame.vp_row3, 16u);
        std::memcpy(ubo.inv_proj_row0, frame.inv_proj_row0, 16u);
        std::memcpy(ubo.inv_proj_row1, frame.inv_proj_row1, 16u);
        std::memcpy(ubo.inv_proj_row2, frame.inv_proj_row2, 16u);
        std::memcpy(ubo.inv_proj_row3, frame.inv_proj_row3, 16u);
        ubo.eye_xyz_pad[0] = frame.cull.eye_xyz_near_sq[0];
        ubo.eye_xyz_pad[1] = frame.cull.eye_xyz_near_sq[1];
        ubo.eye_xyz_pad[2] = frame.cull.eye_xyz_near_sq[2];
        ubo.eye_xyz_pad[3] = 0.0f;
        std::memcpy(ubo.gparam_lm, frame.gparam_lm, 16u);
        std::memcpy(ubo.default_lm_tint_spec, frame.default_lm_tint_spec, 16u);
        const float mip_bias = render_targets ? render_targets->mip_lod_bias : 0.0f;
        const float lod_grad_scale = (mip_bias != 0.0f) ? std::exp2(mip_bias) : 1.0f;
        ubo.screen_size_pad[0] =
            render_targets ? static_cast<float>(render_targets->width) : frame.screen_size[0];
        ubo.screen_size_pad[1] =
            render_targets ? static_cast<float>(render_targets->height) : frame.screen_size[1];
        ubo.screen_size_pad[2] = lod_grad_scale;
        ubo.screen_size_pad[3] = 0.0f;
        *ring.frame_ubo_mapped = ubo;
        registry.FlushGbufFrameUboBuffer(ring.ring_idx);
    }

    const vk::Buffer mesh_hot_buf = registry.MeshHotBuffer();
    const vk::Buffer mesh_cold_buf = registry.MeshColdBuffer();
    const vk::Buffer inst_buf = registry.InstanceBuffer();
    const vk::Buffer dg_buf = registry.DrawGroupBuffer();
    const vk::Buffer entity_cold_buf = registry.EntityGbufColdBuffer();
    if (!mesh_hot_buf || !mesh_cold_buf || !inst_buf || !dg_buf) {
        return false;
    }

    u32 bisect_min_inst = 0xFFFFFFFFu;
    u32 bisect_max_inst = 0u;
    auto& settings = BbSettings::Get();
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
                    scratch_live_mat_srcs_.get(), live_mat_count, lset_audit.unique_cnt, bindless);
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
                            lset_audit.unique_cnt, bindless));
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
    } else if (bisect_was_enabled_) [[unlikely]] {
        bisect_was_enabled_ = false;
        bisect_snapshot_insts_.clear();
        bisect_published_total_ = 0u;
        bisect_published_lo_ = 0u;
        bisect_published_hi_ = 0u;
        bisect_range_refresh_ticks_ = 0u;
        bisect_published_valid_ = false;
        StaticMeshRegistry::PublishGbufMdiBisectInfoGlobal(GbufMdiBisectInfo{});
        StaticMeshRegistry::PublishGbufMdiBisectRangeGlobal(GbufMdiBisectRangeSnapshot{});
    }

    const GbufCullPushConstants pc{
        .instance_count = inst_count,
        .max_draws_per_bucket = ring.max_draws_per_bucket,
        .bisect_min_inst = bisect_min_inst,
        .bisect_max_inst = bisect_max_inst,
    };
    const u32 groups_x = (inst_count + 63u) / 64u;
    const u64 count_bytes = static_cast<u64>(kNumGbufMdiBuckets) * 2u * sizeof(u32);

    // Phase A compute cull strictly outside any RenderPass.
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
                            vk::PipelineStageFlagBits2::eFragmentShader |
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

    // Phase B: Active 6-MRT G-Buffer MDI Rendering (`1L` + `2LAlb` + `2LFull` + `Cutout1L` + Near < 16 m).
    if (can_render_active && entity_cold_buf && ring.frame_ubo_buf && bindless.DescriptorSet() &&
        gfx_set1_empty_set_) {
        const vk::Buffer mega_u16 = registry.IndexMegaBufferU16();
        const vk::Buffer mega_u32 = registry.IndexMegaBufferU32();
        const bool has_u32 = registry.HasU32Meshes() && static_cast<bool>(mega_u32);
        const vk::PipelineLayout gfx_layout = *gfx_pipe_layout_;
        const vk::DescriptorSet gfx_set1_empty_set = gfx_set1_empty_set_;
        const vk::DescriptorSet bindless_set2 = bindless.DescriptorSet();
        const vk::Pipeline p_1l_back = *gfx_pipe_1l_back_;
        const vk::Pipeline p_1l_none = *gfx_pipe_1l_none_;
        const vk::Pipeline p_2l_alb_back = *gfx_pipe_2l_alb_back_;
        const vk::Pipeline p_2l_alb_none = *gfx_pipe_2l_alb_none_;
        const vk::Pipeline p_2l_full_back = *gfx_pipe_2l_full_back_;
        const vk::Pipeline p_2l_full_none = *gfx_pipe_2l_full_none_;
        const vk::Pipeline p_cutout_1l_back = *gfx_pipe_cutout_1l_back_;
        const vk::Pipeline p_cutout_1l_none = *gfx_pipe_cutout_1l_none_;
        const u32 w = render_targets->width;
        const u32 h = render_targets->height;
        const float jitter_x = render_targets->jitter[0];
        const float jitter_y = render_targets->jitter[1];
        const u32 s_ref = render_targets->stencil_ref;
        const u32 s_cmask = render_targets->stencil_compare_mask;
        const u32 s_wmask = render_targets->stencil_write_mask;
        const u32 max_draws = ring.max_draws_per_bucket;

        GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_GBuf_WorldAndChr);
        if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
            prof->Mark(0x9A720B02ULL, [] {
                return std::string{"GbufMdi:Draw (1L+2LAlb+2LFull+Cutout) [VULKAN-NATIVE]"};
            });
        }

        scheduler.BeginRendering(render_targets->render_state);
        scheduler.Record([=](vk::CommandBuffer cmdbuf) {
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
            cmdbuf.bindDescriptorSets(vk::PipelineBindPoint::eGraphics, gfx_layout, 1u, sets12, {});

            auto issue_bucket = [&](u32 bucket_id) {
                const u64 cmd_off =
                    static_cast<u64>(bucket_id) * max_draws * sizeof(GpuIndirectDrawCmd);
                const u64 cnt_off = static_cast<u64>(bucket_id) * sizeof(u32);
                cmdbuf.drawIndexedIndirectCount(ring.indirect_cmd_buf, cmd_off, ring.draw_count_buf,
                                                cnt_off, max_draws, sizeof(GpuIndirectDrawCmd));
            };

            // Group draws by PSO in strict Early-Z order:
            //   1L Back (Near <16m first) -> 1L None -> 2LAlb Back/None -> 2LFull Back/None ->
            //   Cutout1L Back/None STRICTLY LAST (opaque walls reject occluded cutout pixels via Early-Z).
            if (!has_u32) {
                if (mega_u16) {
                    cmdbuf.bindIndexBuffer(mega_u16, 0u, vk::IndexType::eUint16);
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_1l_back);
                    issue_bucket(16u); // Near < 16 m Early-Z occluders first!
                    issue_bucket(0u);  // Far u16 1L CullBack
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_1l_none);
                    issue_bucket(1u);  // u16 1L CullNone
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_2l_alb_back);
                    issue_bucket(2u);  // u16 2LAlb CullBack
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_2l_alb_none);
                    issue_bucket(3u);  // u16 2LAlb CullNone
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_2l_full_back);
                    issue_bucket(4u);  // u16 2LFull CullBack
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_2l_full_none);
                    issue_bucket(5u);  // u16 2LFull CullNone
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_cutout_1l_back);
                    issue_bucket(6u);  // u16 Cutout1L CullBack (LAST for Early-Z)
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, p_cutout_1l_none);
                    issue_bucket(7u);  // u16 Cutout1L CullNone (LAST for Early-Z)
                }
            } else {
                auto draw_pso_pair = [&](vk::Pipeline pipe, bool has_near, u32 b_u16, u32 b_u32) {
                    cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipe);
                    if (mega_u16) {
                        cmdbuf.bindIndexBuffer(mega_u16, 0u, vk::IndexType::eUint16);
                        if (has_near) {
                            issue_bucket(16u);
                        }
                        issue_bucket(b_u16);
                    }
                    cmdbuf.bindIndexBuffer(mega_u32, 0u, vk::IndexType::eUint32);
                    issue_bucket(b_u32);
                };
                draw_pso_pair(p_1l_back, /*has_near=*/true, 0u, 8u);
                draw_pso_pair(p_1l_none, /*has_near=*/false, 1u, 9u);
                draw_pso_pair(p_2l_alb_back, /*has_near=*/false, 2u, 10u);
                draw_pso_pair(p_2l_alb_none, /*has_near=*/false, 3u, 11u);
                draw_pso_pair(p_2l_full_back, /*has_near=*/false, 4u, 12u);
                draw_pso_pair(p_2l_full_none, /*has_near=*/false, 5u, 13u);
                draw_pso_pair(p_cutout_1l_back, /*has_near=*/false, 6u, 14u);
                draw_pso_pair(p_cutout_1l_none, /*has_near=*/false, 7u, 15u);
            }
        });
        scheduler.EndRendering();
        ++stats_.frames_rendered;
    }

    registry.MarkGbufCullRingSlotUsed(ring.ring_idx, scheduler.CurrentTick());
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

    const u64 rendered_draws = b1l_draws + b2a_draws + b2f_draws + bcut_draws;
    const auto skip_stats = StaticMeshRegistry::SnapshotGbufLegacySkipStatsGlobal();
    const u64 skipped_tot = skip_stats.cpu1_skipped + skip_stats.rt_skipped;

    std::fprintf(
        stderr,
        "[VkGbufMdiPass][%s] frames=%llu (rend=%llu rb=%llu active=%u) tgt_ok=%llu tgt_miss=%llu "
        "fetch_miss=%llu trig_st_bad=%llu(ps=0x%08x) | proxy=%ux%u(on=%u) mrt=0x%x(mv=%u) | "
        "culled/f=%.1fd (%.1fkIdx) rendered_draws/f=%.1f skip_cpu1/f=%.1f skip_rt/f=%.1f "
        "(skip_tot=%.1f) [1L=%.1f(near=%.1f/%.0fkIdx) 2LAlb=%.1f 2LFull=%.1f Cutout=%.1f | "
        "u16=%.1f u32=%.1f] | lset(res=%u ex=%u k0=%u miss=%u ucnt=%u) | "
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
        static_cast<double>(u32_draws) / f, last_lset_audit_.resolved, last_lset_audit_.fb_exact,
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

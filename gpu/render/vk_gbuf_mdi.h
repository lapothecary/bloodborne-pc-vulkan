// SPDX-License-Identifier: GPL-2.0-or-later
// GPU-Driven Tier 2 (Module 3): Static G-Buffer Compute Culler & Multi-Draw Indirect Executor.
//
// Descriptor Set Contract (strictly preserved across Tier 2 and Stage 2 RT):
//   - Set 0: VkGbufMdiPass push descriptors (mesh/instance/entity-cold/cull SSBOs).
//   - Set 1: Empty layout reserved for Character Motion Vectors 16 B UBO (never repurposed).
//   - Set 2: BindlessRegistry (`texture2D[]`, `sampler[]`, `GpuMaterialEntry[]`).
//
// Step 3.1 (Phase A):
//   - Executes `gbuf_cull.comp` into the 4-slot ring + zero-stall host readback of all 17 buckets.
//   - Verifies live G-Buffer 6 MRT + Depth/Stencil + SceneTargets proxy dimensions + MotionVectors
//     attachment (`0x3F` vs `0xBF`) + Global Camera/GPARAM/Material/Entity DOL CB contract.
//   - Never writes to G-Buffer attachments and never skips legacy draws in Step 3.1.
//   - Strictly `0 B` VRAM and `0.000 ms` CPU when `BB_GPU_GBUF_MDI=0` (default).
#pragma once

#include <array>

#include "common/types.h"
#include "render/static_mesh_registry_types.h"
#include "render/vk_static_mesh_registry.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

class BindlessRegistry;
class Instance;
class Runtime;
class Scheduler;

struct GbufMdiTargetAudit {
    bool valid{false};
    u32 color_count{0};
    bool has_depth{false};
    bool has_stencil{false};
    bool proxy_active{false};
    bool motion_mrt_active{false};
    u32 mrt_mask{0};
    u32 target_width{0};
    u32 target_height{0};
    u32 base_width{0};
    u32 base_height{0};
    std::array<vk::Format, 6> color_formats{};
    vk::Format depth_format{vk::Format::eUndefined};
};

struct GbufMdiPassStats {
    u64 frames_culled{0};
    u64 target_ok{0};
    u64 target_misses{0};
    u64 frame_fetch_misses{0};
    u32 last_mrt_mask{0};
    u32 last_width{0};
    u32 last_height{0};
    bool last_proxy_active{false};
    bool last_motion_mrt{false};
};

class VkGbufMdiPass {
public:
    VkGbufMdiPass(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                  StaticMeshRegistry& registry, BindlessRegistry& bindless);
    ~VkGbufMdiPass();

    VkGbufMdiPass(const VkGbufMdiPass&) = delete;
    VkGbufMdiPass& operator=(const VkGbufMdiPass&) = delete;

    /// Step 3.1 (Phase A): runs main-scene `gbuf_cull.comp` outside RenderPass, records zero-stall
    /// readback of all 17 buckets, and audits live G-Buffer target/proxy/MRT/CB readiness.
    [[nodiscard]] bool ExecutePhaseACullAndAudit(u32 frame_id,
                                                 const GbufMdiTargetAudit& target_audit);

    [[nodiscard]] bool IsEnabled() const noexcept {
        return mode_ != GbufMdiMode::Off && registry.IsGbufAvailable();
    }

    [[nodiscard]] GbufMdiMode Mode() const noexcept {
        return mode_;
    }

    [[nodiscard]] GbufMdiPassStats Stats() const noexcept {
        return stats_;
    }

private:
    bool EnsurePipelines();
    void MaybeLogCbAuditOnce(const GbufMdiFrameSubmit& frame,
                             const GbufMdiTargetAudit& target_audit);
    void MaybeLogPeriodicStats();
    void LogSummary(const char* reason);

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    StaticMeshRegistry& registry;
    BindlessRegistry& bindless;

    GbufMdiMode mode_{GbufMdiMode::Off};
    bool pipelines_ready_{false};
    bool cb_audit_logged_{false};
    bool bindless_warned_{false};

    // Compute culling pipeline (Set 0 push descriptors: 9 SSBOs + 16 B push constants).
    vk::UniqueDescriptorSetLayout cull_dsl_;
    vk::UniquePipelineLayout cull_pipe_layout_;
    vk::UniquePipeline cull_pipeline_;

    // Reserved Step 3.2 Graphics Pipeline Layout Contract:
    //   Set 0 = GbufMdi push descriptors, Set 1 = Empty (Character Motion Vectors), Set 2 = Bindless.
    vk::UniqueDescriptorSetLayout gfx_set0_dsl_;
    vk::UniqueDescriptorSetLayout gfx_set1_empty_dsl_;
    vk::UniquePipelineLayout gfx_pipe_layout_;

    GbufMdiPassStats stats_{};
    u64 last_log_ns_{0};
};

} // namespace Vulkan

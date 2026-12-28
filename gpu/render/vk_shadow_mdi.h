// SPDX-License-Identifier: GPL-2.0-or-later
// GPU-Driven Tier 1 Batched Shadow Culler & Multi-Draw Indirect Executor.
//
// Executes:
//   1. Once per `batch_id` (strictly outside `vkCmdBeginRendering`):
//      - `vkCmdFillBuffer` (clear `draw_counts[]`)
//      - 1 batched `shadow_cull.comp` dispatch `(ceil(inst_count/64), view_count, 1)`
//      - 1 Sync2 barrier (`eComputeShader -> eDrawIndirect | eVertexShader`)
//   2. Once per shadow face / cascade (`view_idx` inside the batch):
//      - Opens Dynamic Rendering (`LOAD_OP_LOAD / STORE_OP_STORE` preserving the engine's clears)
//      - Binds `StaticIndexMegaBuffer` (`u16` and, when non-empty, `u32`)
//      - Issues `2–4` `vkCmdDrawIndexedIndirectCount` calls (`CullBack` + `CullNone`)
//      - Closes rendering & invalidates `scheduler.GetDynamicState()` (Engine Invariant #5).
#pragma once

#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "render/static_mesh_registry_types.h"
#include "render/vk_static_mesh_registry.h"
#include "vulkan/vk_common.h"

namespace VideoCore {
class Image;
} // namespace VideoCore

namespace Vulkan {

class Instance;
class PipelineCache;
class Runtime;
class Scheduler;

struct ShadowMdiPassStats {
    u64 batches_culled{0};
    u64 views_culled{0};
    u64 faces_drawn{0};
    u64 csm_cascades{0};
    u64 u32_faces_drawn{0};
    u64 pcss_faces{0};
    u64 vsm_faces{0};
    u64 target_misses{0};
};

struct ShadowMdiGlobalTelemetry {
    bool available{false};
    ShadowMdiMode mode{ShadowMdiMode::Off};
    ShadowMdiPassStats pass{};
    ShadowMdiCullReadbackStats rb{};
    u64 local_load_full_ok{0};
    u64 local_load_static_ok{0};
    u64 local_save_static_ok{0};
    u32 pipelines{0};
};

class VkShadowMdiPass {
public:
    enum class Mode : u8 {
        LocalPcss = 0u, // Enhanced Depth-PCSS (R16G16Sfloat .r linear depth, 0 quad-broadcast ALU)
        LocalVsm = 1u,  // Default VSM (R16G16Sfloat .rg moments, FP16 saturation matching ps_1ae03d75)
        CsmDepth = 2u,  // Phase 2B 4-cascade depth-only CSM (0 MRT)
    };

    VkShadowMdiPass(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                    StaticMeshRegistry& registry, PipelineCache* pipeline_cache = nullptr);
    ~VkShadowMdiPass();

    VkShadowMdiPass(const VkShadowMdiPass&) = delete;
    VkShadowMdiPass& operator=(const VkShadowMdiPass&) = delete;

    /// Startup PSO prewarm (invoked on `bb:PsoPrewarm` before gameplay; safe no-op when Off).
    void PrewarmPipelines();

    /// Runs batched GPU culling (if `batch_id` is new) and draws all MDI static casters for
    /// `(batch_id, view_idx)` into `(color_img, color_layer)` + `(depth_img, depth_layer)`.
    /// Returns true if MDI rendering executed cleanly.
    [[nodiscard]] bool ExecuteLocalShadowFace(u32 batch_id, u32 view_idx, u32 expected_dim,
                                              VideoCore::Image& color_img, u32 color_layer,
                                              VideoCore::Image& depth_img, u32 depth_layer,
                                              bool is_pcss_mode);

    /// Runs batched GPU culling (if `batch_id` is new) and draws all MDI static casters for
    /// CSM cascade `cascade_idx` (0..3) into quadrant `cascade_idx` of `depth_img` (0 MRT, depth-only).
    [[nodiscard]] bool ExecuteCsmCascade(u32 batch_id, u32 view_idx, u32 cascade_idx,
                                         VideoCore::Image& depth_img);

    void NoteTargetMiss() noexcept {
        ++stats_.target_misses;
    }

    [[nodiscard]] ShadowMdiPassStats Stats() const noexcept {
        return stats_;
    }

    [[nodiscard]] static ShadowMdiGlobalTelemetry SnapshotTelemetryGlobal() noexcept;

private:
    struct GfxPipeKey {
        vk::Format color_fmt{vk::Format::eUndefined};
        vk::Format depth_fmt{vk::Format::eUndefined};
        u8 mode{0};
        u8 cull_none{0};
        u8 has_stencil{0};

        bool operator==(const GfxPipeKey& o) const noexcept = default;
    };

    struct GfxPipeKeyHash {
        size_t operator()(const GfxPipeKey& k) const noexcept {
            u64 h = static_cast<u64>(static_cast<u32>(k.color_fmt)) * 0x9e3779b97f4a7c15ULL;
            h ^= static_cast<u64>(static_cast<u32>(k.depth_fmt)) * 0xbf58476d1ce4e5b9ULL;
            h ^= (static_cast<u64>(k.mode) << 8u) | (static_cast<u64>(k.cull_none) << 4u) |
                 k.has_stencil;
            return static_cast<size_t>(h ^ (h >> 27u));
        }
    };

    bool EnsureBasePipelines();
    bool EnsureBatchCulled(u32 batch_id);
    vk::Pipeline GetOrCreateGfxPipeline(vk::Format color_fmt, vk::Format depth_fmt,
                                        bool has_stencil, Mode mode, bool cull_none);

    void MaybeLogPeriodicStats();

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    StaticMeshRegistry& registry;
    PipelineCache* pipeline_cache_{nullptr};

    bool base_ready_{false};

    // Compute culling pipeline (8 push descriptors + 16 B push constants).
    vk::UniqueDescriptorSetLayout cull_dsl_;
    vk::UniquePipelineLayout cull_pipe_layout_;
    vk::UniquePipeline cull_pipeline_;

    // Graphics MDI pipeline layout & shader modules (3 push descriptors + 80 B push constants).
    vk::UniqueDescriptorSetLayout gfx_dsl_;
    vk::UniquePipelineLayout gfx_pipe_layout_;
    vk::UniqueShaderModule vs_mod_;
    vk::UniqueShaderModule fs_pcss_mod_;
    vk::UniqueShaderModule fs_vsm_mod_;
    std::unordered_map<GfxPipeKey, vk::UniquePipeline, GfxPipeKeyHash> gfx_pipelines_;

    // Active culled batch state (reused across all faces of the same `batch_id` -> 1 dispatch!).
    u32 active_batch_id_{0};
    ShadowMdiRingSlot active_ring_{};
    std::vector<ShadowMdiViewSubmit> active_batch_views_;
    std::vector<u32> active_batch_entity_states_;

    ShadowMdiPassStats stats_{};
    u64 last_log_ns_{0};
    u64 last_rb_copy_ns_{0};
};

} // namespace Vulkan

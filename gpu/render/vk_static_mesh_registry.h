// SPDX-License-Identifier: GPL-2.0-or-later
// Unified GPU-Driven Static Mesh Registry (Tier 1 Shadows + Tier 2 G-Buffer + Stage 2 RT BLAS).
//
// Owns:
//   - Unified `StaticIndexMegaBuffer` (`u16` + `u32` DEVICE_LOCAL arenas) with `gpu_timeline`
//     deferred slice reclamation (`IndexArenaAllocator`).
//   - Hot/Cold SoA GPU SSBOs (`GpuStaticMeshHot[]`, `GpuStaticMeshCold[]`), `GpuStaticInstance[]`,
//     and deduplicated 256-bit `GpuDrawGroupEntry[]`.
//   - `kShadowMdiFramesInFlight` (4-slot) ring of per-batch culling/indirect GPU buffers
//     (`entity_state`, `cull_views`, `indirect_cmds`, `visible_instance_ids`, `draw_counts`).
//   - Thread-safe `CPU 1 -> CPU 3` registration queue with atomic `entity_ready_gen` gating so
//     freshly loaded meshes remain on the legacy draw path until GPU index copies + SSBO uploads
//     are committed (zero 1-frame flicker).
//   - Strictly `0.000 ms` and `0 B` VRAM when `BB_GPU_SHADOW_MDI=0` (or unsupported device).
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "render/static_mesh_registry_types.h"
#include "vulkan/vk_common.h"

namespace VideoCore {
struct Buffer;
namespace DirectBuffers {
class Manager;
} // namespace DirectBuffers
} // namespace VideoCore

namespace Vulkan {

class BindlessRegistry;
class Instance;
class Runtime;
class Scheduler;

struct StaticMeshRegistryAuditStats {
    u64 entities_registered = 0;
    u64 entities_ready = 0;
    u64 entities_pure_opaque = 0;
    u64 entities_mixed_mdi = 0;
    u64 entities_fallback = 0;
    u64 submeshes_opaque_mdi = 0;
    u64 submeshes_fallback = 0;
    u64 submeshes_wind_or_skin = 0;
    u64 meshes_live = 0;
    u64 meshes_dedup_hits = 0;
    u64 instances_live = 0;
    u64 pending_writeback_defers = 0;
    u64 unavailable_buf_drops = 0;
    u64 retired_meshes = 0;
    u64 retired_instances = 0;
    u64 reclaimed_u16_slices = 0;
    u64 reclaimed_u32_slices = 0;
    u64 mega_ib_u16_used_bytes = 0;
    u64 mega_ib_u16_cap_bytes = 0;
    u64 mega_ib_u32_used_bytes = 0;
    u64 mega_ib_u32_cap_bytes = 0;
    u64 draw_groups_interned = 0;
    u64 rt_mixed_submeshes_skipped = 0;
    std::array<u64, 10> fb_reasons{}; // 1=mapA, 2=wind, 3=objMix, 4=multiIns, 5=alpha, 6=noMat, 7=bone, 8=cull, 9=other
    std::array<u32, 4> bucket_meshes{};
};

struct ShadowMdiCullReadbackStats {
    u64 local_draws_sum = 0;
    u64 local_indices_sum = 0;
    u64 local_views_sum = 0;
    u64 csm_draws_sum = 0;
    u64 csm_indices_sum = 0;
    u64 csm_views_sum = 0;
    u32 max_bucket_draws = 0;
    u64 cull_ring_waits = 0;
};

struct ShadowMdiRingSlot {
    vk::Buffer entity_state_buf{};
    vk::Buffer cull_view_buf{};
    vk::Buffer indirect_cmd_buf{};
    vk::Buffer visible_inst_buf{};
    vk::Buffer draw_count_buf{};
    vk::Buffer draw_count_readback_buf{};
    u64 draw_count_readback_offset{0};
    u32* entity_state_mapped{nullptr};
    GpuShadowCullView* cull_view_mapped{nullptr};
    u32 ring_idx{0};
    u32 max_draws_per_view_bucket{0};
};

class StaticMeshRegistry {
public:
    StaticMeshRegistry(const Instance& instance, Scheduler& scheduler, Runtime& runtime);
    ~StaticMeshRegistry();

    StaticMeshRegistry(const StaticMeshRegistry&) = delete;
    StaticMeshRegistry& operator=(const StaticMeshRegistry&) = delete;

    // ------------------------------------------------------------------------
    // Thread-safe static ingress (callable from CPU 1 `dantelion_gx`, `DirectBuffers`, etc.)
    // ------------------------------------------------------------------------

    /// Allocates or recycles a dense `entity_slot` in `[0 .. kMaxStaticMeshEntities-1]` and
    /// returns its monotonic generation in `out_gen`. Returns `kInvalidEntitySlot` if full.
    [[nodiscard]] static u32 AllocateEntitySlotGlobal(u32& out_gen) noexcept;

    /// Releases an entity slot on CPU 1 and marks it inactive immediately (0-frame disable).
    static void ReleaseEntitySlotGlobal(u32 entity_slot, u32 expected_gen) noexcept;

    /// Enqueues an entity + its MDI-eligible opaque submeshes from CPU 1 to CPU 3.
    /// The entity's `ready_gen` remains 0 until CPU 3 finishes GPU index copies + SSBO uploads.
    static void EnqueueEntityRegistrationGlobal(const StaticEntityRegHeader& hdr,
                                                const StaticSubmeshRegDesc* submeshes,
                                                u32 submesh_count) noexcept;

    /// Records dry-run classification counts for fallback-only entities (no GPU upload needed).
    static void NoteFallbackEntityGlobal(u32 fallback_submeshes,
                                         u32 wind_or_skin_submeshes) noexcept;

    /// Accumulates per-gate failure counts from `extractMaterialTexturesFromResolvedMat`.
    static void NoteTexExtractDiagGlobal(const u32 diag8[8]) noexcept;

    /// Records count of MixedMdi opaque submeshes skipped on Render Thread (`sub_21cfb30`).
    static void NoteRtMixedSkippedGlobal(u64 skipped_submeshes) noexcept;

    /// Lock-free hot-path update of per-entity live state (single-LOD + active bit) from CPU 1.
    static void NoteEntityLiveStateGlobal(u32 entity_slot, u32 expected_gen, bool is_active,
                                          u8 resolved_lod) noexcept;

    /// Lock-free acquire check on CPU 1: returns true ONLY after CPU 3 committed all GPU copies
    /// & SSBO uploads for `(entity_slot, expected_gen)` and no VA retirement invalidated it.
    [[nodiscard]] static bool IsEntityGpuReadyGlobal(u32 entity_slot, u32 expected_gen) noexcept;

    /// Called by `DirectBuffers::Manager::RetireOverlapping` on CPU 3 whenever a guest GPU buffer
    /// VA range `[addr, addr + size)` is freed/overwritten (map unload, Chalice warp, etc.).
    static void NoteBufferRangeRetiredGlobal(VAddr addr, u64 size, u64 retire_tick) noexcept;

    /// Appends a shadow view (local face or CSM cascade) from CPU 1 into the current frame's
    /// batched compute culling group, returning `(out_batch_id, out_view_idx)`. Automatically
    /// opens a fresh batch on overflow beyond `kMaxCullViewsPerBatch`.
    [[nodiscard]] static bool EnqueueCullViewGlobal(u32 frame_id, const ShadowMdiViewSubmit& view,
                                                    u32& out_batch_id, u32& out_view_idx) noexcept;

    /// Fetches all queued views belonging to `batch_id` on CPU 3 for batched `shadow_cull.comp`.
    [[nodiscard]] bool TryFetchCullBatch(u32 batch_id,
                                         std::vector<ShadowMdiViewSubmit>& out_views) const;

    /// Flushes host-written `GpuShadowCullView[0..view_count)` for `ring_idx` before compute dispatch.
    void FlushCullViewBuffer(u32 ring_idx, u32 view_count) noexcept;

    /// Returns whether GPU-Driven Shadow MDI is supported on the active device and enabled.
    [[nodiscard]] bool IsAvailable() const noexcept {
        return supported_ && mode_ != ShadowMdiMode::Off;
    }

    [[nodiscard]] ShadowMdiMode Mode() const noexcept {
        return mode_;
    }

    // ------------------------------------------------------------------------
    // CPU 3 (`Rasterizer` Stage B) execution methods (strictly outside RenderPass!)
    // ------------------------------------------------------------------------

    /// Drains VA retirements, reclaims completed `gpu_timeline` arena slices, resolves pending
    /// CPU 1 registrations against `DirectBuffers::TryResolveStaticDeviceBuffer`, copies indices
    /// GPU->GPU into `StaticIndexMegaBuffer`, uploads dirty Hot/Cold/Instance SSBOs, interns
    /// Tier 2 Bindless materials into `GpuStaticMeshCold`, and publishes `entity_ready_gen` atomics.
    /// Must be called outside any active `vkCmdBeginRendering`.
    void ProcessPendingUploads(VideoCore::DirectBuffers::Manager& direct_buffers,
                               BindlessRegistry* bindless = nullptr);

    /// Acquires a free `kShadowMdiFramesInFlight` ring slot (waiting/skipping safely if needed),
    /// copies the latest `EntityLiveState` snapshot into `entity_state_mapped`, and returns
    /// buffer handles for batched `shadow_cull.comp` + `vkCmdDrawIndexedIndirectCount`.
    [[nodiscard]] bool AcquireCullRingSlot(ShadowMdiRingSlot& out_slot, u32& out_instance_count);

    /// Records the GPU timeline tick that owns the ring slot after the batch is submitted.
    void MarkCullRingSlotUsed(u32 ring_idx, u64 submit_tick) noexcept;

    /// Records batch view metadata for zero-stall host readback once the ring slot completes.
    void MarkCullRingBatchMeta(u32 ring_idx, u32 view_count, bool is_csm) noexcept;

    /// Non-blocking drain of any completed ring slots' draw_counts into cumulative readback stats.
    [[nodiscard]] ShadowMdiCullReadbackStats SnapshotCullReadbackStats() noexcept;

    // GPU resource accessors for Phase 2 (`VkShadowMdiPass`), Tier 2, and Stage 2 RT BLAS.
    [[nodiscard]] vk::Buffer MeshHotBuffer() const noexcept;
    [[nodiscard]] vk::Buffer MeshColdBuffer() const noexcept;
    [[nodiscard]] vk::Buffer InstanceBuffer() const noexcept;
    [[nodiscard]] vk::Buffer DrawGroupBuffer() const noexcept;
    [[nodiscard]] vk::Buffer IndexMegaBufferU16() const noexcept;
    [[nodiscard]] vk::Buffer IndexMegaBufferU32() const noexcept;
    [[nodiscard]] u32 LiveInstanceHighWater() const noexcept {
        return instance_high_water_;
    }
    [[nodiscard]] u32 LiveInstanceCount() const noexcept {
        return live_instances_;
    }
    [[nodiscard]] u32 LiveMeshHighWater() const noexcept {
        return mesh_high_water_;
    }
    [[nodiscard]] u32 U32MeshCount() const noexcept {
        return u32_mesh_count_;
    }
    [[nodiscard]] u32 BucketMeshCount(u32 bucket_id) const noexcept {
        return (bucket_id < 4u) ? bucket_mesh_counts_[bucket_id] : 0u;
    }

    [[nodiscard]] StaticMeshRegistryAuditStats SnapshotStats() const noexcept;
    void LogAuditSummary(const char* reason = "periodic") const;

private:
    struct PendingRegItem {
        StaticEntityRegHeader hdr{};
        std::vector<StaticSubmeshRegDesc> submeshes;
        u32 defer_count{0};
    };

    struct PendingRetireItem {
        VAddr addr{0};
        u64 size{0};
        u64 retire_tick{0};
    };

    struct MeshDedupKey {
        VAddr vb_va{0};
        VAddr ib_va{0};
        u32 ib_first_idx{0};
        u32 index_count{0};
        s32 vertex_offset{0};
        u16 vb_stride{0};
        u8 lod_level{0};
        u8 bucket_id{0};

        bool operator==(const MeshDedupKey& o) const noexcept = default;
    };

    struct MeshDedupHash {
        size_t operator()(const MeshDedupKey& k) const noexcept {
            u64 h = k.vb_va * 0x9e3779b97f4a7c15ULL;
            h ^= k.ib_va * 0xbf58476d1ce4e5b9ULL;
            h ^= (static_cast<u64>(k.ib_first_idx) << 32u) | k.index_count;
            h ^= (static_cast<u64>(static_cast<u32>(k.vertex_offset)) << 16u) ^
                 (static_cast<u64>(k.vb_stride) << 8u) ^ (static_cast<u64>(k.lod_level) << 2u) ^
                 k.bucket_id;
            h ^= h >> 30u;
            h *= 0xbf58476d1ce4e5b9ULL;
            h ^= h >> 27u;
            return static_cast<size_t>(h);
        }
    };

    struct MeshCpuMeta {
        MeshDedupKey key{};
        VAddr vb_base_va{0};
        u64 vb_alloc_size{0};
        VAddr ib_base_va{0};
        u64 ib_alloc_size{0};
        u32 mega_ib_first_idx{0};
        u32 mega_ib_count{0};
        u32 ref_count{0};
        u32 chunk_gen{0};
        u32 material_id{0};
        bool is_u32{false};
        bool alive{false};
    };

    struct InstanceCpuMeta {
        u32 entity_slot{kInvalidEntitySlot};
        u32 entity_gen{0};
        u32 mesh_id{kInvalidMeshId};
        bool alive{false};
    };

    struct RingFrameBuffers {
        RingFrameBuffers();
        ~RingFrameBuffers();
        std::unique_ptr<VideoCore::Buffer> entity_state_buf;
        std::unique_ptr<VideoCore::Buffer> cull_view_buf;
        std::unique_ptr<VideoCore::Buffer> indirect_cmd_buf;
        std::unique_ptr<VideoCore::Buffer> visible_inst_buf;
        std::unique_ptr<VideoCore::Buffer> draw_count_buf;
        u64 last_used_tick{0};
        u32 last_view_count{0};
        bool last_is_csm{false};
        bool has_pending_readback{false};
    };

    struct UploadStagingSlot {
        UploadStagingSlot();
        ~UploadStagingSlot();
        std::unique_ptr<VideoCore::Buffer> buf;
        u64 last_used_tick{0};
    };

    bool EnsureGpuResources();
    void ProcessRetirements(const std::vector<PendingRetireItem>& retires,
                            BindlessRegistry* bindless);
    void TombstoneEntityOnCpu3(u32 entity_slot, u32 expected_gen, u64 retire_tick,
                               bool recycle_slot, BindlessRegistry* bindless);
    u32 InternDrawGroup(const u32 (&words)[8], bool& out_dirty);
    bool UploadDirtySsboRanges(u64 submit_tick);
    void MaybeLogPeriodicAudit();

    void ConsumeRingReadbackLocked(u32 ring_idx) noexcept;

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    ShadowMdiMode mode_{ShadowMdiMode::Off};
    bool supported_{false};
    bool resources_initialized_{false};

    // Index mega-buffers & coalescing sub-allocators.
    IndexArenaAllocator u16_arena_;
    IndexArenaAllocator u32_arena_;
    std::unique_ptr<VideoCore::Buffer> mega_ib_u16_;
    std::unique_ptr<VideoCore::Buffer> mega_ib_u32_;

    // Persistent Hot/Cold SoA mesh, instance, and draw-group SSBOs.
    std::unique_ptr<VideoCore::Buffer> mesh_hot_ssbo_;
    std::unique_ptr<VideoCore::Buffer> mesh_cold_ssbo_;
    std::unique_ptr<VideoCore::Buffer> instance_ssbo_;
    std::unique_ptr<VideoCore::Buffer> draw_group_ssbo_;
    std::array<UploadStagingSlot, kShadowMdiFramesInFlight> upload_staging_ring_{};
    u32 upload_staging_cursor_{0};

    // Per-batch ring (`kShadowMdiCullRingSlots` = 16 normal / 8 low-VRAM) for batched
    // `shadow_cull.comp` + `vkCmdDrawIndexedIndirectCount` + zero-stall draw_count readback.
    std::array<RingFrameBuffers, kShadowMdiCullRingSlots> ring_{};
    std::unique_ptr<VideoCore::Buffer> draw_count_readback_buf_;
    u32 active_cull_ring_slots_{kShadowMdiCullRingSlots};
    u32 ring_cursor_{0};
    u32 max_draws_per_view_bucket_{2048u};
    ShadowMdiCullReadbackStats cull_readback_stats_{};

    // CPU mirrors & metadata tables (CPU 3 thread only).
    std::vector<GpuStaticMeshHot> cpu_meshes_hot_;
    std::vector<GpuStaticMeshCold> cpu_meshes_cold_;
    std::vector<MeshCpuMeta> mesh_meta_;
    std::vector<u32> free_mesh_ids_;
    std::unordered_map<MeshDedupKey, u32, MeshDedupHash> mesh_dedup_;

    std::vector<GpuStaticInstance> cpu_instances_;
    std::vector<InstanceCpuMeta> instance_meta_;
    std::vector<u32> free_instance_ids_;
    std::vector<std::vector<u32>> entity_to_instances_;
    std::vector<u32> entity_gen_cpu3_;
    std::vector<std::pair<u32, u32>> pending_ready_entities_;

    std::vector<GpuDrawGroupEntry> cpu_draw_groups_;
    std::deque<PendingRegItem> deferred_regs_;

    // Dirty upload range watermarks (reset after each `UploadDirtySsboRanges()`).
    u32 dirty_mesh_min_{UINT32_MAX};
    u32 dirty_mesh_max_{0};
    u32 dirty_inst_min_{UINT32_MAX};
    u32 dirty_inst_max_{0};
    u32 dirty_dg_min_{UINT32_MAX};
    u32 dirty_dg_max_{0};

    u32 mesh_high_water_{0};
    u32 instance_high_water_{0};
    u32 live_meshes_{0};
    u32 live_instances_{0};
    u32 u32_mesh_count_{0};
    std::array<u32, 4> bucket_mesh_counts_{};
    u32 chunk_gen_counter_{1};

    // Telemetry counters.
    u64 stat_meshes_dedup_hits_{0};
    u64 stat_pending_writeback_defers_{0};
    u64 stat_unavailable_buf_drops_{0};
    u64 stat_retired_meshes_{0};
    u64 stat_retired_instances_{0};
    u64 stat_entities_committed_{0};
    u64 last_audit_log_ns_{0};
    u64 last_synced_fb_subs_{0};
    u64 last_synced_fb_wind_{0};
    u64 last_synced_fb_alpha_{0};
    u64 last_synced_fb_cutout_{0};
    u64 last_synced_fb_bone_obj_{0};
    std::array<u64, 8> last_synced_tex_diag_{};
};

} // namespace Vulkan

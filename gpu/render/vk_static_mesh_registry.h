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
#include "render/bindless_registry_types.h"
#include "render/static_mesh_registry_types.h"
#include "vulkan/vk_common.h"

namespace VideoCore {
struct Buffer;
class TextureCache;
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
    u64 mega_ib_oom = 0;
    u64 retired_meshes = 0;
    u64 retired_instances = 0;
    u64 dup_entities_evicted = 0;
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
    u64 bucket_overflows = 0;
    u64 cull_ring_waits = 0;
};

struct ShadowMdiRingSlot {
    vk::Buffer entity_state_buf{};
    vk::Buffer cull_view_buf{};
    vk::Buffer indirect_cmd_buf{};
    vk::Buffer visible_inst_buf{};
    vk::Buffer sort_pairs_buf{};
    vk::Buffer draw_count_buf{};
    vk::Buffer draw_count_readback_buf{};
    u64 draw_count_readback_offset{0};
    u32* entity_state_mapped{nullptr};
    GpuShadowCullView* cull_view_mapped{nullptr};
    u32 ring_idx{0};
    u32 max_draws_per_view_bucket{0};
};

struct GbufMdiRingSlot {
    vk::Buffer entity_state_buf{};
    vk::Buffer cull_view_buf{};
    vk::Buffer frame_ubo_buf{};
    vk::Buffer indirect_cmd_buf{};
    vk::Buffer visible_inst_buf{};
    vk::Buffer sort_pairs_buf{};
    vk::Buffer draw_count_buf{};
    vk::Buffer phase2_candidates_buf{};
    vk::Buffer draw_count_readback_buf{};
    u64 draw_count_readback_offset{0};
    u64 cull_view_p2_offset{kGbufMdiCullViewSlotStride};
    u32* entity_state_mapped{nullptr};
    GpuGbufCullView* cull_view_mapped{nullptr};
    GpuGbufCullView* cull_view_p2_mapped{nullptr};
    GpuGbufFrameUbo* frame_ubo_mapped{nullptr};
    u32 ring_idx{0};
    u32 max_draws_per_bucket{0};
    u32 max_phase2_candidates{kMaxStaticInstances};
};

struct GbufMdiCullReadbackStats {
    u64 frames_readback{0};
    std::array<u64, kNumGbufMdiBuckets> bucket_draws_sum{};
    std::array<u64, kNumGbufMdiBuckets> bucket_indices_sum{};
    u32 max_bucket_draws{0};
    u64 bucket_overflows{0};
    u64 cull_ring_waits{0};
    // Module 4 Step 4.1: Two-Phase Hi-Z occlusion telemetry (zero-stall readback).
    u64 hiz_frames_readback{0};
    u64 p1_draws_sum{0};
    u64 p2_draws_sum{0};
    u64 p1_occluded_draws_sum{0};
    u64 p1_occluded_indices_sum{0};
    u64 p2_rescued_draws_sum{0};
    u64 p2_rescued_indices_sum{0};
    // Module 4 Step 4.2: GPU LOD & Distance Culling telemetry (`draw_counts[76..79]`).
    std::array<u64, 3> lod_draws_sum{};
    u64 dist_culled_draws_sum{0};
};

struct GbufLiveMatIdAudit {
    u32 active{0};
    u32 resolved{0};
    u32 sample_id{0xFFu};
    u32 fb_exact{0};
    u32 fb_k0{0};
    u32 miss{0};
    u32 unique_cnt{0};
};

struct EntityGbufColdAuditSample {
    u32 valid_entities{0};
    u32 with_entity_dol1{0};
    u32 with_entity_dol2{0};
    u32 with_resolved_dol1{0};
    u32 with_resolved_dol2{0};
    u32 with_entity_tint{0};
    u32 with_nonid_lmuv{0};
    u32 with_nonzero_mat_id{0};
    u32 pending_dol_entities{0};
    // Module 4 Step 4.3: one-shot GPU LOD registration diagnostics (`lod_reg(...)` in cb_audit).
    u32 lod_valid_entities{0};
    u32 lod_param_entities{0};
    u32 lod_finite_b01_entities{0};
    u32 lod_multi_mask_entities{0};
    u32 inst_l0{0};
    u32 inst_l1{0};
    u32 inst_l2{0};
    GpuStaticEntityGbufCold sample_cold{};
    bool has_sample{false};
};

struct GbufMdiBisectTexInfo {
    u16 slot{0xFFFFu};
    u64 guest_va{0};
    u32 width{0};
    u32 height{0};
    u32 vk_format{0};
    u8 is_srgb{0};
    u8 is_gpu_rt{0};
    u8 live{0};
    u16 lookup_slot{0xFFFFu};
    u16 lookup_depth{0};
    u16 cache_overlaps{0};
    u8 view_match{2u}; // 0=MISMATCH, 1=EQ, 2=NA
    u8 same_backing{0u};
};

struct GbufMdiBisectInfo {
    bool valid{false};
    u32 total_visible{0};
    u32 selected_ordinal{0}; // 1-based ordinal when min == max >= 1
    u32 inst_id{0};
    u32 entity_slot{0};
    u32 mesh_id{0};
    u32 pso_bucket{0};
    u32 index_count{0};
    u32 mat_id{0};
    bool mat_live{false};
    bool mat_dirty{false};
    u8 mat_slot_state{0u}; // 0=free, 1=live, 2=quarantined, 3=reserved
    u32 mat_ref_count{0u};
    u32 mat_key_hash{0u};
    u32 flver_mat_flags{0u};
    bool mesh_alive{false};
    u32 mesh_ref_count{0u};
    u32 mesh_meta_mat_id{0u};
    u32 mesh_chunk_gen{0u};
    u32 inst_chunk_gen{0u};
    u32 inst_flags{0u};
    u8 inst_lod{0u};
    u64 vb_va{0u};
    u64 ib_va{0u};
    u32 first_index{0u};
    s32 vertex_offset{0};
    u16 vb_stride{0u};
    bool is_u32_index{false};
    float albedo_scale[4]{1.0f, 1.0f, 1.0f, 0.0f};
    float spec_rough[4]{1.0f, 1.0f, 1.0f, 0.0f};
    float uv_scale01[4]{1.0f, 1.0f, 1.0f, 1.0f};
    u32 live_mat_id_u8{0xFFu};
    u32 static_mat_id_u8{0u};
    u8 lset_src{3u}; // 0=dir, 1=ex, 2=k0, 3=miss
    bool is_pure_gbuf{false};
    bool in_rt_gbuf_tbl{false};
    u32 lset_ucnt{0u};
    u16 dol1_slot{0xFFFFu};
    u16 dol2_slot{0xFFFFu};
    float alpha_cutoff{0.0f};
    float dither_scale{0.0f};
    GbufMdiBisectTexInfo dol1_tex{};
    GbufMdiBisectTexInfo dol2_tex{};
    // [0]=Diff0, [1]=Norm0, [2]=Spec0, [3]=Shin0, [4]=Diff1, [5]=Norm1, [6]=Spec1, [7]=Shin1, [8]=Mask
    std::array<GbufMdiBisectTexInfo, 9> mat_tex{};
};

inline constexpr u32 kMaxGbufMdiBisectRangeDraws = 64u;

struct GbufMdiBisectRangeSnapshot {
    u32 total_visible{0};
    u32 range_min{0}; // 1-based inclusive
    u32 range_max{0}; // 1-based inclusive
    bool truncated{false};
    std::vector<GbufMdiBisectInfo> draws;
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

    struct GbufLegacySkipStats {
        u64 cpu1_skipped{0};
        u64 rt_skipped{0};
        // [0]=hit, [1]=miss, [2]=poison, [3]=notReady, [4]=stale, [5]=badPassMode, [6]=badMask, [7]=badPtr
        std::array<u64, 8> rt_diag{};
        u64 placeholder_active{0};
        u64 placeholder_total{0};
        u64 placeholder_resynced{0};
    };

    /// One-shot diagnostic snapshot from `GameEngine_Material_BindTextures[Ovr]` (`pass_kind == 0xf`).
    struct LegacyGbufTexProbeSnapshot {
        u64 ovr_calls{0};
        u64 plain_calls{0};
        bool has_plain_probe{false};
        u64 plain_diff0_va{0};
        u64 plain_norm0_va{0};
        u32 plain_flags{0}; // bit0=diff0_srgb, bit1=norm0_srgb, bit2=slot_hit_default
        bool has_ovr_probe{false};
        u64 ovr_diff0_va{0};
        u64 ovr_norm0_va{0};
        u64 ovr_slot_diff0_va{0};
        u64 ovr_slot_norm0_va{0};
        u32 ovr_flags{0}; // bit0=ovr_used_diff0, bit1=ovr_used_norm0, bit2=slot_hit_default
    };

    /// Records split Tier 2 Static G-Buffer legacy skip counts (CPU 1 pure + RT mixed) & diag.
    static void NoteGbufLegacySkippedGlobal(u64 cpu1_skipped, u64 rt_skipped,
                                            const u64* diag8 = nullptr) noexcept;
    static void NoteGbufPlaceholderStatsGlobal(u64 active_ents, u64 total_ents,
                                               u64 resynced_ents) noexcept;
    [[nodiscard]] static GbufLegacySkipStats SnapshotGbufLegacySkipStatsGlobal() noexcept;

    /// Lightweight counters & one-shot probe from `MaterialBindTexturesImpl` (`pass_kind == 0xf`).
    static void NoteLegacyGbufTexBindGlobal(bool used_ovr) noexcept;
    static void RecordLegacyGbufPlainProbeGlobal(u64 diff0_va, u64 norm0_va, u32 flags) noexcept;
    static void RecordLegacyGbufOvrProbeGlobal(u64 ovr_diff0_va, u64 ovr_norm0_va,
                                               u64 slot_diff0_va, u64 slot_norm0_va,
                                               u32 flags) noexcept;
    [[nodiscard]] static LegacyGbufTexProbeSnapshot SnapshotLegacyGbufTexProbeGlobal() noexcept;

    /// Drains per-entity slots whose Bindless material/DOL textures, VB/IB buffers, or duplicate
    /// `<Map` replacements were retired on CPU 3, together with their monotonic retired generation
    /// (`out_gens`, optional) so CPU 1 (`dantelion_gx`) never clobbers a freshly recycled occupant.
    static u32 DrainRetiredTexEntitiesGlobal(u32* out_eslots, u32* out_gens,
                                             u32 max_count) noexcept;
    [[nodiscard]] static bool ConsumeRetiredTexEntityGlobal(u32 entity_slot,
                                                            u32 expected_gen = 0u) noexcept;
    /// Marks all currently live static entities for a clean 1-frame cold-data/DOL lightmap resync
    /// (used after a live TimeZone `.btab` swap so G-Buffer MDI immediately picks up new lightmaps).
    static void RequestAllEntitiesResyncGlobal() noexcept;

    /// Runtime CPU 3 -> CPU 1 safety gate: blocks G-Buffer legacy skip whenever 7th-MRT Motion
    /// Vectors (`0xBF`) or `SceneTargets` raster-scaling proxy is active (deferred to Step 3.3).
    static void SetGbufMotionOrProxyBlockedGlobal(bool blocked) noexcept;
    [[nodiscard]] static bool IsGbufMotionOrProxyBlockedGlobal() noexcept;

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

    /// Explicitly seals `batch_id` (or the active open batch for `pass_kind`) on CPU 1 once all
    /// faces/cascades of a pass have been enqueued, ensuring deterministic 1-dispatch batching.
    static void SealCullBatchGlobal(u32 batch_id) noexcept;
    static void SealActiveCullBatchByKindGlobal(u32 pass_kind) noexcept;

    /// Fetches all queued views (and optional per-batch `entity_live_state` snapshot) belonging
    /// to `batch_id` on CPU 3 for batched `shadow_cull.comp`.
    [[nodiscard]] bool TryFetchCullBatch(u32 batch_id, std::vector<ShadowMdiViewSubmit>& out_views,
                                         std::vector<u32>* out_entity_states = nullptr,
                                         bool* out_entity_states_valid = nullptr) const;

    /// Flushes host-written `GpuShadowCullView[0..view_count)` for `ring_idx` before compute dispatch.
    void FlushCullViewBuffer(u32 ring_idx, u32 view_count) noexcept;

    /// Freezes CPU 1's `entity_live_state[]` snapshot for completed `frame_id` before CPU 1 Frame
    /// F+1 begins mutating/retiring entities (`wantResync`, `drainRetiredTexEntitiesOnce`, shadow
    /// passes), preventing pipelined Frame F+1 releases from blanking Frame F on Render Thread.
    static void FreezeGbufEntityStatesGlobal(u32 frame_id) noexcept;

    /// Submits the main scene (`passId == 0x3e`) G-Buffer culling/camera/GPARAM frame snapshot
    /// from CPU 1 to CPU 3. Returns true if stored cleanly.
    [[nodiscard]] static bool SubmitGbufFrameGlobal(const GbufMdiFrameSubmit& frame) noexcept;

    /// Stores per-frame compacted `LightEnvTable` indices (`0..223`, `0xFF` = static fallback)
    /// and 2-bit source tags (`0=dir, 1=ex, 2=k0, 3=miss`) keyed strictly by `frame_id` inside
    /// `gbuf_frame_ring` (0 cross-frame race with CPU 3).
    /// `stats7` = `{active, resolved, sample_id, fb_exact, fb_k0, miss, unique_cnt}`.
    static void SetGbufLiveMatIdsGlobal(u32 frame_id, const u8* ids, const u8* srcs, u32 count,
                                        const u32* stats7) noexcept;

    /// Fetches the queued main-scene G-Buffer frame matching `frame_id` on CPU 3, together with
    /// its frame-matched `LightEnvTable` live `mat_id` / source bytes, audit telemetry, and
    /// per-frame `entity_live_state` snapshot (prevents CPU 1 F+1 releases clobbering CPU 3 F).
    [[nodiscard]] bool TryFetchGbufFrame(u32 frame_id, GbufMdiFrameSubmit& out_frame,
                                         u8* out_live_mat_ids = nullptr,
                                         u32 max_live_mat_ids = 0u,
                                         u32* out_live_mat_count = nullptr,
                                         GbufLiveMatIdAudit* out_lset_audit = nullptr,
                                         u8* out_live_mat_srcs = nullptr,
                                         u32* out_entity_states = nullptr,
                                         u32 max_entity_states = 0u,
                                         u32* out_entity_states_hw = nullptr,
                                         bool* out_entity_states_valid = nullptr) const noexcept;

    /// Acquires a free 8-slot G-Buffer cull ring slot, uploads the per-frame `EntityLiveState`
    /// snapshot (falling back to live atomics if unavailable) + per-frame `live_mat_ids`, and
    /// returns buffer handles for `gbuf_cull.comp` + readback.
    [[nodiscard]] bool AcquireGbufCullRingSlot(GbufMdiRingSlot& out_slot, u32& out_instance_count,
                                               const u8* live_mat_ids = nullptr,
                                               u32 live_mat_count = 0u,
                                               const u32* snap_entity_states = nullptr,
                                               u32 snap_entity_states_hw = 0u);
    void NoteGbufFrameExecuted(u32 frame_id) noexcept;
    void FlushGbufCullViewBuffer(u32 ring_idx) noexcept;
    void FlushGbufFrameUboBuffer(u32 ring_idx) noexcept;
    void MarkGbufCullRingSlotUsed(u32 ring_idx, u64 submit_tick, bool hiz_active = false,
                                  bool has_readback = true) noexcept;
    /// Drains any evicted/rebound texture slot events from `BindlessRegistry` and updates
    /// `cpu_entity_gbuf_cold_[eslot].dol{1,2}_slot` (resetting evicted slots to `0xFFFFu` so an
    /// entity never samples a reclaimed slot of another texture). Optionally flushes dirty SSBO
    /// ranges immediately outside RenderPass before `gbuf_cull.comp` / `GbufMdi:Draw`.
    void SyncEntityDolSlots(BindlessRegistry* bindless, bool flush_dirty_ssbo = false);

    [[nodiscard]] GbufMdiCullReadbackStats SnapshotGbufCullReadbackStats() noexcept;
    [[nodiscard]] EntityGbufColdAuditSample SnapshotEntityGbufColdAudit() const noexcept;

    /// One-shot CPU visibility snapshot matching `gbuf_cull.comp` (sorted ascending by `inst_id`).
    /// Called ONLY when God Menu MDI Draw Bisector is enabled (`0.000 ms` when OFF, `0 B` VRAM).
    void SnapshotVisibleGbufInstances(const GpuGbufCullView& view, const u32* entity_states,
                                      u32 inst_count,
                                      std::vector<u32>& out_visible_inst_ids) const;
    [[nodiscard]] GbufMdiBisectInfo BuildGbufMdiBisectInfo(
        u32 selected_ordinal, u32 inst_id, u32 total_visible, const u32* entity_states,
        const u8* live_mat_srcs, u32 live_mat_count, u32 lset_ucnt,
        const BindlessRegistry& bindless,
        VideoCore::TextureCache* texture_cache = nullptr) const noexcept;
    static void PublishGbufMdiBisectInfoGlobal(const GbufMdiBisectInfo& info) noexcept;
    [[nodiscard]] static GbufMdiBisectInfo SnapshotGbufMdiBisectInfoGlobal() noexcept;
    static void PublishGbufMdiBisectRangeGlobal(GbufMdiBisectRangeSnapshot range) noexcept;
    [[nodiscard]] static GbufMdiBisectRangeSnapshot SnapshotGbufMdiBisectRangeGlobal() noexcept;
    static bool PinGbufMdiDrawGlobal(const GbufMdiPinKey& key) noexcept;
    static bool UnpinGbufMdiDrawGlobal(u32 inst_id, u32 mesh_id) noexcept;
    static void ClearGbufMdiPinsGlobal() noexcept;
    [[nodiscard]] static u32 GetGbufMdiPinCountGlobal() noexcept;
    [[nodiscard]] static std::vector<GbufMdiPinKey> SnapshotGbufMdiPinsGlobal() noexcept;

    /// Returns whether GPU-Driven StaticMeshRegistry is supported and enabled (Tier 1 or Tier 2).
    [[nodiscard]] bool IsAvailable() const noexcept {
        return supported_ && (mode_ != ShadowMdiMode::Off || gbuf_mode_ != GbufMdiMode::Off);
    }

    [[nodiscard]] bool IsGbufAvailable() const noexcept {
        return supported_ && gbuf_mode_ != GbufMdiMode::Off;
    }

    [[nodiscard]] ShadowMdiMode Mode() const noexcept {
        return mode_;
    }

    [[nodiscard]] GbufMdiMode GbufMode() const noexcept {
        return gbuf_mode_;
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
    /// copies the per-batch `EntityLiveState` snapshot (falling back to live atomics when absent)
    /// into `entity_state_mapped`, and returns buffer handles for batched `shadow_cull.comp` + MDI.
    [[nodiscard]] bool AcquireCullRingSlot(ShadowMdiRingSlot& out_slot, u32& out_instance_count,
                                           const u32* snap_entity_states = nullptr,
                                           u32 snap_entity_states_hw = 0u,
                                           bool has_entity_states_snap = false);

    /// Records the GPU timeline tick that owns the ring slot after the batch is submitted.
    void MarkCullRingSlotUsed(u32 ring_idx, u64 submit_tick) noexcept;

    /// Records batch view metadata for zero-stall host readback once the ring slot completes.
    void MarkCullRingBatchMeta(u32 ring_idx, u32 view_count, bool is_csm,
                               bool has_readback = true) noexcept;

    /// Non-blocking drain of any completed ring slots' draw_counts into cumulative readback stats.
    [[nodiscard]] ShadowMdiCullReadbackStats SnapshotCullReadbackStats() noexcept;

    // GPU resource accessors for Phase 2 (`VkShadowMdiPass`), Tier 2 (`VkGbufMdiPass`), and RT BLAS.
    [[nodiscard]] vk::Buffer MeshHotBuffer() const noexcept;
    [[nodiscard]] vk::Buffer MeshColdBuffer() const noexcept;
    [[nodiscard]] vk::Buffer EntityGbufColdBuffer() const noexcept;
    [[nodiscard]] vk::Buffer EntityLodBuffer() const noexcept;
    [[nodiscard]] vk::Buffer InstanceBuffer() const noexcept;
    [[nodiscard]] vk::Buffer DrawGroupBuffer() const noexcept;
    [[nodiscard]] vk::Buffer IndexMegaBufferU16() const noexcept;
    [[nodiscard]] vk::Buffer IndexMegaBufferU32() const noexcept;
    [[nodiscard]] u64 IndexMegaBufferU16Bda() const noexcept;
    [[nodiscard]] u64 IndexMegaBufferU32Bda() const noexcept;

    /// Stage 2 RT: Read-only descriptors exported to `VkRtAccelManager` (0 cost when RT is Off).
    struct RtStaticMeshInfo {
        u32 mesh_id{kInvalidMeshId};
        u32 chunk_gen{0u};
        u64 vb_bda{0u};
        u64 ib_bda{0u};
        u64 ib_bda_orig{0u};
        u64 vb2_bda{0u};
        u32 index_count{0u};
        u32 max_vertex{0u};
        s32 vertex_offset{0};
        u16 vb_stride{0u};
        u16 vb2_stride{0u};
        u16 pos_offset{0u};
        u16 normal_offset{0u};
        u16 uv0_offset{0u};
        u8 normal_fmt{0u};
        u8 uv_fmt{0u};
        u32 material_id{0u};
        u32 pso_bucket_id{0u};
        bool is_u32{false};
        bool is_cutout{false};
        bool is_cull_none{false};
        bool has_smooth_normal{false};
        bool has_uv{false};
        bool is_emissive{false};
    };

    struct RtStaticInstanceInfo {
        u32 inst_id{0u};
        u32 mesh_id{kInvalidMeshId};
        u32 chunk_gen{0u};
        float world_row0[4]{1.0f, 0.0f, 0.0f, 0.0f};
        float world_row1[4]{0.0f, 1.0f, 0.0f, 0.0f};
        float world_row2[4]{0.0f, 0.0f, 1.0f, 0.0f};
        float dist_sq{0.0f};
        float inst_alpha{1.0f};
        u32 inst_flags{0u};
    };

    void NoteMainSceneDrawGroup(const u32 (&draw_group)[8], bool has_draw_group,
                                u64 vis_mask64) noexcept;
    [[nodiscard]] bool GetRtStaticMeshInfo(u32 mesh_id, u32 expected_chunk_gen,
                                           RtStaticMeshInfo& out) const noexcept;
    [[nodiscard]] bool IsMeshAliveWithGen(u32 mesh_id, u32 expected_chunk_gen) const noexcept;
    void ExportRtStaticInstances(const float (&cam_eye)[3], float radius_m,
                                 std::vector<RtStaticInstanceInfo>& out) const;
    void DrainPendingBufferRetirements(BindlessRegistry* bindless = nullptr);
    [[nodiscard]] u32 LiveInstanceHighWater() const noexcept {
        return instance_high_water_;
    }
    [[nodiscard]] bool HasU32Meshes() const noexcept {
        return u32_mesh_count_ > 0u;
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
    [[nodiscard]] u64 DupEntitiesEvicted() const noexcept {
        return stat_dup_entities_evicted_;
    }

    struct GlobalTelemetry {
        bool available{false};
        ShadowMdiMode shadow_mode{ShadowMdiMode::Off};
        GbufMdiMode gbuf_mode{GbufMdiMode::Off};
        StaticMeshRegistryAuditStats stats{};
    };
    [[nodiscard]] StaticMeshRegistryAuditStats SnapshotStats() const noexcept;
    [[nodiscard]] static GlobalTelemetry SnapshotTelemetryGlobal() noexcept;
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
        u32 mat_key_hash{0};
        u16 vb_stride{0};
        u8 lod_level{0};
        u8 bucket_id{0};
        u8 gbuf_key_tag{0}; // Distinguishes shadow-only vs cutout-gbuf-only & PSO bucket

        bool operator==(const MeshDedupKey& o) const noexcept = default;
    };

    struct MeshDedupHash {
        size_t operator()(const MeshDedupKey& k) const noexcept {
            u64 h = k.vb_va * 0x9e3779b97f4a7c15ULL;
            h ^= k.ib_va * 0xbf58476d1ce4e5b9ULL;
            h ^= (static_cast<u64>(k.ib_first_idx) << 32u) | k.index_count;
            h ^= (static_cast<u64>(static_cast<u32>(k.vertex_offset)) << 16u) ^
                 (static_cast<u64>(k.vb_stride) << 8u) ^ (static_cast<u64>(k.lod_level) << 2u) ^
                 k.bucket_id ^ (static_cast<u64>(k.gbuf_key_tag) << 24u) ^
                 (static_cast<u64>(k.mat_key_hash) * 0x94d049bb133111ebULL);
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
        VAddr vb2_base_va{0};
        u64 vb2_alloc_size{0};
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
        std::unique_ptr<VideoCore::Buffer> sort_pairs_buf;
        std::unique_ptr<VideoCore::Buffer> draw_count_buf;
        u64 last_used_tick{0};
        u32 last_view_count{0};
        bool last_is_csm{false};
        bool has_pending_readback{false};
    };

    struct GbufRingFrameBuffers {
        GbufRingFrameBuffers();
        ~GbufRingFrameBuffers();
        std::unique_ptr<VideoCore::Buffer> entity_state_buf;
        std::unique_ptr<VideoCore::Buffer> cull_view_buf;
        std::unique_ptr<VideoCore::Buffer> frame_ubo_buf;
        std::unique_ptr<VideoCore::Buffer> indirect_cmd_buf;
        std::unique_ptr<VideoCore::Buffer> visible_inst_buf;
        std::unique_ptr<VideoCore::Buffer> sort_pairs_buf;
        std::unique_ptr<VideoCore::Buffer> draw_count_buf;
        std::unique_ptr<VideoCore::Buffer> phase2_candidates_buf;
        u64 last_used_tick{0};
        bool has_pending_readback{false};
        bool last_hiz_active{false};
    };

    struct UploadStagingSlot {
        UploadStagingSlot();
        ~UploadStagingSlot();
        std::unique_ptr<VideoCore::Buffer> buf;
        u64 last_used_tick{0};
    };

    bool EnsureGpuResources();
    bool EnsureGbufGpuResources();
    void ProcessRetirements(const std::vector<PendingRetireItem>& retires,
                            BindlessRegistry* bindless);
    void TombstoneEntityOnCpu3(u32 entity_slot, u32 expected_gen, u64 retire_tick,
                               bool recycle_slot, BindlessRegistry* bindless);
    u32 InternDrawGroup(const u32 (&words)[8], bool& out_dirty);
    void UpdateEntityNoRealDolFlag(u32 eslot, BindlessRegistry* bindless);
    bool UploadDirtySsboRanges(u64 submit_tick);
    void MaybeLogPeriodicAudit();

    void ConsumeRingReadbackLocked(u32 ring_idx) noexcept;
    void ConsumeGbufRingReadbackLocked(u32 ring_idx) noexcept;

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    ShadowMdiMode mode_{ShadowMdiMode::Off};
    GbufMdiMode gbuf_mode_{GbufMdiMode::Off};
    bool supported_{false};
    bool resources_initialized_{false};
    bool gbuf_resources_initialized_{false};

    // Index mega-buffers & coalescing sub-allocators.
    IndexArenaAllocator u16_arena_;
    IndexArenaAllocator u32_arena_;
    std::unique_ptr<VideoCore::Buffer> mega_ib_u16_;
    std::unique_ptr<VideoCore::Buffer> mega_ib_u32_;

    // Persistent Hot/Cold SoA mesh, instance, draw-group, and lazy Tier-2 entity G-Buffer cold SSBOs.
    std::unique_ptr<VideoCore::Buffer> mesh_hot_ssbo_;
    std::unique_ptr<VideoCore::Buffer> mesh_cold_ssbo_;
    std::unique_ptr<VideoCore::Buffer> instance_ssbo_;
    std::unique_ptr<VideoCore::Buffer> draw_group_ssbo_;
    std::unique_ptr<VideoCore::Buffer> entity_gbuf_cold_ssbo_; // 0 B when BB_GPU_GBUF_MDI == 0
    std::unique_ptr<VideoCore::Buffer> entity_lod_ssbo_;       // 768 KiB lazy (0 B when MDI Off)
    std::array<UploadStagingSlot, kShadowMdiFramesInFlight> upload_staging_ring_{};
    u32 upload_staging_cursor_{0};

    // Per-batch ring (`kShadowMdiCullRingSlots` = 32 normal / 16 low-VRAM) for batched
    // `shadow_cull.comp` + `vkCmdDrawIndexedIndirectCount` + zero-stall draw_count readback.
    std::array<RingFrameBuffers, kShadowMdiCullRingSlots> ring_{};
    std::unique_ptr<VideoCore::Buffer> draw_count_readback_buf_;
    u32 active_cull_ring_slots_{kShadowMdiCullRingSlots};
    u32 ring_cursor_{0};
    u32 max_draws_per_view_bucket_{2048u};
    ShadowMdiCullReadbackStats cull_readback_stats_{};

    // Lazy 8-slot ring for Tier 2 Main-Scene G-Buffer MDI (`gbuf_cull.comp`, 0 B when Off).
    std::array<GbufRingFrameBuffers, kGbufMdiCullRingSlots> gbuf_ring_{};
    std::unique_ptr<VideoCore::Buffer> gbuf_draw_count_readback_buf_;
    u32 gbuf_ring_cursor_{0};
    u32 gbuf_max_draws_per_bucket_{2048u};
    GbufMdiCullReadbackStats gbuf_readback_stats_{};

    // CPU mirrors & metadata tables (CPU 3 thread only).
    std::vector<GpuStaticMeshHot> cpu_meshes_hot_;
    std::vector<GpuStaticMeshCold> cpu_meshes_cold_;
    std::vector<MeshCpuMeta> mesh_meta_;
    GpuQuarantinePool<u32> mesh_slot_pool_;
    std::unordered_map<MeshDedupKey, u32, MeshDedupHash> mesh_dedup_;

    std::vector<GpuStaticInstance> cpu_instances_;
    std::vector<InstanceCpuMeta> instance_meta_;
    GpuQuarantinePool<u32> inst_slot_pool_;
    GpuQuarantinePool<std::pair<u32, u32>> entity_slot_quarantine_;
    std::vector<std::vector<u32>> entity_to_instances_;
    std::vector<u32> entity_gen_cpu3_;
    std::vector<u32> entity_draw_group_;
    std::vector<std::vector<u32>> entity_mat_ids_;
    std::unordered_map<u32, std::vector<u32>> mat_id_to_eslots_;
    std::vector<std::pair<u32, u32>> pending_ready_entities_;

    StaticDrawGroupTable draw_groups_;
    std::vector<GpuStaticEntityGbufCold> cpu_entity_gbuf_cold_; // Lazy: 0 B when BB_GPU_GBUF_MDI == 0
    std::vector<GpuStaticEntityLodDesc> cpu_entity_lod_;        // Lazy: 0 B when MDI Off
    EntityDolSlotTracker entity_dol_tracker_;
    MapEntityFingerprintIndex map_fp_index_;
    std::vector<BindlessTexSlotEvent> scratch_dol_events_;
    std::vector<u32> scratch_retired_mat_ids_;
    std::vector<BindlessTexLookupKey> scratch_retired_ext_keys_;
    std::vector<u32> scratch_retired_dol_eslots_;
    std::vector<u32> scratch_dirty_eslots_;
    std::vector<u32> scratch_entity_state_l1_;
    std::deque<PendingRegItem> deferred_regs_;
    std::vector<PendingEntityRelease> deferred_entity_releases_;
    u32 last_executed_gbuf_frame_id_{0};
    u64 last_gbuf_exec_flip_{0};
    u32 maint_ticks_since_gbuf_exec_{0};
    std::array<u32, 8> last_main_draw_group_{};
    bool last_main_has_draw_group_{false};
    u64 last_main_vis_mask64_{0u};

    // Page-granular dirty bitsets (`64` elements/page) for SSBO dirty-run coalescing (P1-10).
    DirtyPageBitset<kMaxStaticMeshes, 64u> dirty_mesh_pages_{};
    DirtyPageBitset<kMaxStaticInstances, 64u> dirty_inst_pages_{};
    DirtyPageBitset<kMaxStaticDrawGroups, 64u> dirty_dg_pages_{};
    DirtyPageBitset<kMaxStaticMeshEntities, 64u> dirty_entity_gbuf_pages_{};
    DirtyPageBitset<kMaxStaticMeshEntities, 64u> dirty_entity_lod_pages_{};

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
    u64 stat_mega_ib_oom_{0};
    u64 stat_retired_meshes_{0};
    u64 stat_retired_instances_{0};
    u64 stat_dup_entities_evicted_{0};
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

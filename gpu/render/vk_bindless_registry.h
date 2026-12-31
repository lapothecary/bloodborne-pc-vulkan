// SPDX-License-Identifier: GPL-2.0-or-later
// GPU-Driven Tier 2 (Module 2): Bindless Textures & Materials Registry (`Set 2`).
//
// Owns:
//   - Set 2 `VkDescriptorSetLayout` / `VkDescriptorPool` / `VkDescriptorSet`:
//       * binding 0: `texture2D[]` (UPDATE_AFTER_BIND | PARTIALLY_BOUND, 32768 / 16384 low-VRAM)
//       * binding 1: `sampler[]`   (4 immutable wrap samplers 0..3: RR/CC/CR/RC with live player AF)
//       * binding 2: `GpuMaterialEntry[]` SSBO (128 B each, refcounted + gpu_timeline quarantined)
//   - 4 immutable 1x1 fallback textures (white, flat normal, black, default rough/spec) + 1 default sampler.
//   - 4-slot `HostUncached` staging ring (`material_staging_ring_`) gated by `scheduler_.IsFree(tick)`.
//   - Priority-aware `(guest_addr, is_srgb)` multi-view lookup index with automatic deferred patching
//     of `GpuMaterialEntry::tex_slots[12]` when world textures stream in or get recreated/detached.
//   - Strictly `0 B` VRAM and `0.000 ms` CPU when `BB_GPU_BINDLESS=0` (default) or unsupported GPU.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "common/types.h"
#include "render/bindless_registry_types.h"
#include "textures/image.h"
#include "vulkan/vk_common.h"

namespace Core {
class MemoryManager;
} // namespace Core

namespace VideoCore {
struct Buffer;
class TextureCache;
} // namespace VideoCore

namespace Vulkan {

class Instance;
class Runtime;
class Scheduler;

struct BindlessMaterialCbAuditSample {
    u32 total_materials = 0;
    u32 mats_1l = 0;
    u32 mats_2l_alb = 0;
    u32 mats_2l_full = 0;
    u32 mats_cutout = 0;
    u32 mats_with_dol1 = 0;
    u32 mats_with_dol2 = 0;
    u32 mats_with_nontrivial_cb = 0;
    u32 mats_with_mask_scale_nz = 0;
    u32 zero_diff_mats = 0;
    u32 mats_same_diff_norm = 0;
    GpuMaterialEntry sample_1l{};
    GpuMaterialEntry sample_2l_alb{};
    GpuMaterialEntry sample_2l_full{};
    GpuMaterialEntry sample_cutout{};
    BindlessMaterialKey sample_1l_key{};
    BindlessMaterialKey sample_2l_alb_key{};
    BindlessMaterialKey sample_2l_full_key{};
    BindlessMaterialKey sample_cutout_key{};
    BindlessTexSlotMeta sample_1l_slot0_meta{};
    BindlessTexSlotMeta sample_2l_slot0_meta{};
    bool has_sample_1l = false;
    bool has_sample_2l_alb = false;
    bool has_sample_2l_full = false;
    bool has_sample_cutout = false;
};

struct BindlessMaterialInspectInfo {
    bool valid = false;
    bool material_dirty_pending = false;
    u32 mat_id = 0u;
    u32 ref_count = 0u;
    u8 slot_state = 0u; // 0=free, 1=live, 2=quarantined, 3=reserved
    GpuMaterialEntry entry{};
    BindlessMaterialKey key{};
    std::array<BindlessTexSlotMeta, kMatTexSlotCount> slot_meta{};
    std::array<u32, kMatTexSlotCount> lookup_depth{};
    std::array<u16, kMatTexSlotCount> lookup_active_slot{};
};

struct BindlessTexLookupDiag {
    u16 active_slot = 0xFFFFu;
    u32 lookup_depth = 0u;
    BindlessTexSlotMeta meta{};
};

struct BindlessRegistrySnapshot {
    u32 tex_live = 0;
    u32 tex_cap = 0;
    u64 tex_quarantined = 0;
    u64 tex_reclaimed = 0;
    u32 sampler_live = 0;
    u32 sampler_cap = 0;
    u64 sampler_dedup_hits = 0;
    u64 sampler_quarantined = 0;
    u64 sampler_reclaimed = 0;
    u32 material_live = 0;
    u32 material_cap = 0;
    u64 material_dedup_hits = 0;
    u64 material_quarantined = 0;
    u64 material_reclaimed = 0;
    u64 mat_tex_total = 0;
    u64 mat_tex_resolved = 0;
    u64 mat_tex_pending = 0;
    u64 mat_tex_materialized = 0;
    u64 retired_range_sub_hits = 0;
    std::array<u64, kTexExtractDiagCount> tex_extract_diag{};
    BindlessGbufAuditStats gbuf_audit{};
};

class BindlessRegistry {
public:
    BindlessRegistry(const Instance& instance, Scheduler& scheduler);
    ~BindlessRegistry();

    BindlessRegistry(const BindlessRegistry&) = delete;
    BindlessRegistry& operator=(const BindlessRegistry&) = delete;

    // ------------------------------------------------------------------------
    // Global TextureCache lifecycle hooks (zero overhead when BB_GPU_BINDLESS=0)
    // ------------------------------------------------------------------------

    /// Registers a live 2D sampled color `VkImageView` from `TextureCache`.
    /// When `lookup_eligible` is true, also indexes `(guest_addr, is_srgb)` with `lookup_priority`
    /// (`2` = full mip-chain, `1` = mip-skipped world chain) and automatically patches any pending
    /// `GpuMaterialEntry::tex_slots[]` referencing that texture.
    [[nodiscard]] static u32 RegisterSampledImageViewGlobal(vk::ImageView view, VAddr guest_addr,
                                                            bool is_srgb, bool lookup_eligible,
                                                            u8 lookup_priority,
                                                            u32 width = 0u, u32 height = 0u,
                                                            u32 vk_format = 0u,
                                                            bool is_gpu_rt = false) noexcept;

    /// Non-destructively promotes an existing Bindless texture slot registered while
    /// `ImageFlagBits::GpuModified` was temporarily set (e.g., `DirectUploadTextureSubresource`)
    /// into `(guest_addr, is_srgb)` lookup and repatches pending materials without destroying
    /// the VkImageView. Returns true if promoted (caller must store `bindless_guest_addr`).
    [[nodiscard]] static bool PromoteSlotFromGpuRtGlobal(u32 slot, VAddr guest_addr, bool is_srgb,
                                                         u8 lookup_priority) noexcept;

    /// Repatches affected materials to remaining live views (or fallback) and quarantines `slot`
    /// until `gpu_timeline` completes; descriptor fallback overwrite happens post-retire in
    /// `ProcessFrameMaintenance()` (`VUID-vkUpdateDescriptorSets-None-03047`).
    static void UnregisterSampledImageViewGlobal(u32 slot, VAddr guest_addr,
                                                 bool is_srgb) noexcept;

    /// Returns true if any live material or external subscriber (e.g., entity DOL1/DOL2) currently
    /// references `guest_addr` (UNORM or sRGB). Called by `TextureCache::GarbageCollectImages()`.
    [[nodiscard]] static bool IsGuestAddrSubscribedGlobal(VAddr guest_addr) noexcept;

    /// Called by `TextureCache::ProcessDirectTextureEvents(RetireRange)` BEFORE `FreeImage()` so
    /// cached `T#` entries in `[addr, addr + size)` are cleared and freed blocks never resurrect.
    static void NoteGuestTextureRangeRetiredGlobal(VAddr addr, u64 size) noexcept;

    /// Caches raw 8-dword GCN `T#` descriptors extracted from `GXFlverMaterial` SRVs on CPU 1 so
    /// CPU 3 can self-sufficiently materialize pending textures through `TextureCache` (Module 3).
    static void NoteMaterialTexTSharpsGlobal(const u32* tsharps_8dw, u32 count) noexcept;

    /// Records the first 8 unique `sem_miss` semantic names in `BB_GPU_BINDLESS=2` (one-shot audit).
    /// Returns true once the sample table is full (or when not in DryRunAudit mode).
    [[nodiscard]] static bool NoteSemMissNameGlobal(const char* name, u32 tex_type,
                                                    s32 ps_slot) noexcept;

    /// Exact `(guest_addr, is_srgb)` lookup for currently-resident sampled 2D texture slot.
    [[nodiscard]] u32 LookupTextureSlot(VAddr guest_addr, bool is_srgb) const noexcept;

    /// Ensures a guest texture key (e.g., per-entity DOL1/DOL2) is queued for CPU 3 materialization
    /// if its T# was cached and no ImageView is resident yet.
    void EnsureTextureKeyEnqueued(VAddr guest_addr, bool is_srgb) noexcept;

    /// Refcounted external texture key subscription (e.g., `StaticMeshRegistry` entity DOL1/DOL2)
    /// so cached `T#` descriptors and retry queues stay alive while entities reference the key.
    void SubscribeExternalTexKey(VAddr guest_addr, bool is_srgb) noexcept;
    void UnsubscribeExternalTexKey(VAddr guest_addr, bool is_srgb) noexcept;

    /// Lock-free check + deadlock-free drain of `(key, active_slot)` changes produced by
    /// `RegisterSampledImageView` / `UnregisterSampledImageView` / `MaterializePendingTextures`.
    [[nodiscard]] bool HasPendingTexSlotEvents() const noexcept {
        return has_pending_tex_slot_events_.load(std::memory_order_acquire);
    }
    void DrainTexSlotEvents(std::vector<BindlessTexSlotEvent>& out) noexcept;

    /// Lock-free check + drain of live `mat_id`s whose texture(s) were retired via `RetireRange`
    /// or degraded to 1x1 fallbacks without a cached T# (used by `StaticMeshRegistry` to signal
    /// CPU 1 to immediately retire & re-register affected entities with fresh TPF VAs).
    [[nodiscard]] bool HasRetiredMatIds() const noexcept {
        return has_retired_mat_ids_.load(std::memory_order_acquire);
    }
    void DrainRetiredMatIds(std::vector<u32>& out_mat_ids) noexcept;

    /// Dedicated consumer queue for `VkGpuSkinningPass` so `StaticMeshRegistry::DrainRetiredMatIds`
    /// never starves skinned character material retirement when GARLIC texture ranges are freed.
    [[nodiscard]] bool HasRetiredSkinMatIds() const noexcept {
        return has_retired_skin_mat_ids_.load(std::memory_order_acquire);
    }
    void DrainRetiredSkinMatIds(std::vector<u32>& out_mat_ids) noexcept;

    /// Lock-free check + drain of external (per-entity DOL1/DOL2) texture keys whose VRAM range
    /// was retired via `RetireRange` or degraded without a cached T# (used by `StaticMeshRegistry`
    /// to immediately retire subscribed entities before the freed VA is reused by an alien texture).
    [[nodiscard]] bool HasRetiredExtTexKeys() const noexcept {
        return has_retired_ext_tex_keys_.load(std::memory_order_acquire);
    }
    void DrainRetiredExtTexKeys(std::vector<BindlessTexLookupKey>& out_keys) noexcept;

    /// Flushes any dirty `GpuMaterialEntry` patches immediately outside RenderPass (0-cost when clean).
    void FlushPendingMaterialPatches();

    /// Re-creates immutable wrap samplers [0..3] when player AF changes at runtime (0-cost when
    /// unchanged). MUST be called strictly outside `PreSubmitCallback` and outside any active
    /// RenderPass (calls `scheduler_.EndRendering()` + `scheduler_.Finish()` only on AF change).
    void SyncImmutableSamplersAf();

    [[nodiscard]] float ActiveAnisoLevel() const noexcept { return active_aniso_level_; }
    [[nodiscard]] static float ActiveAnisoLevelGlobal() noexcept;

    // ------------------------------------------------------------------------
    // Refcounted Material Table & G-Buffer Static Coverage Audit
    // ------------------------------------------------------------------------

    /// Acquires (or deduplicates) a refcounted `GpuMaterialEntry` slot, resolving all present
    /// `tex_guest_addrs[12]` against `(guest_addr, is_srgb)` and subscribing any unstreamed slots
    /// for automatic deferred patching when the texture arrives in `TextureCache`.
    [[nodiscard]] u32 AcquireMaterial(const GpuMaterialEntry& base_entry,
                                      const u64 (&tex_guest_addrs)[kMatTexSlotCount],
                                      u16 tex_srgb_mask, u16 tex_present_mask) noexcept;

    /// Decrements material refcount; when it reaches 0, unlinks texture subscriptions and
    /// quarantines the slot until `retire_tick` finishes on the GPU.
    void ReleaseMaterial(u32 mat_id, u64 retire_tick) noexcept;

    void NoteGbufSubmeshAudit(GbufPsoBucket bucket, GbufFallbackReason fb_reason) noexcept;
    void NoteGbufFallbackSubmeshes(u32 count, GbufFallbackReason fb_reason) noexcept;
    void NoteTexExtractDiag(const u64 delta[kTexExtractDiagCount]) noexcept;

    // ------------------------------------------------------------------------
    // Per-submission maintenance (strictly outside RenderPass on CPU 3)
    // ------------------------------------------------------------------------

    /// Self-sufficient CPU 3 materialization of pending material textures via `TextureCache`
    /// (called in `Rasterizer::OnSubmit()` outside RenderPass & outside `on_submit` callback).
    /// Rate-limited to `max_per_tick` textures per submission so frame pacing stays smooth.
    void MaterializePendingTextures(VideoCore::TextureCache& texture_cache, Runtime& runtime,
                                    Core::MemoryManager* memory, u32 max_per_tick = 32u);

    void ProcessFrameMaintenance();

    [[nodiscard]] bool IsAvailable() const noexcept {
        return supported_ && mode_ != BindlessMode::Off && initialized_;
    }
    [[nodiscard]] static bool IsAvailableGlobal() noexcept {
        return s_active_instance_.load(std::memory_order_acquire) != nullptr;
    }
    [[nodiscard]] BindlessMode Mode() const noexcept { return mode_; }
    [[nodiscard]] vk::DescriptorSetLayout SetLayout() const noexcept { return *set_layout_; }
    [[nodiscard]] vk::DescriptorSet DescriptorSet() const noexcept { return set2_; }
    [[nodiscard]] vk::Buffer MaterialBuffer() const noexcept;

    [[nodiscard]] BindlessRegistrySnapshot SnapshotStats() const noexcept;
    struct GlobalTelemetry {
        bool available{false};
        BindlessMode mode{BindlessMode::Off};
        BindlessRegistrySnapshot stats{};
    };
    [[nodiscard]] static GlobalTelemetry SnapshotTelemetryGlobal() noexcept;
    [[nodiscard]] BindlessMaterialCbAuditSample SnapshotMaterialCbAudit() const noexcept;
    [[nodiscard]] BindlessMaterialInspectInfo InspectMaterialSlots(u32 mat_id) const noexcept;
    [[nodiscard]] BindlessTexSlotMeta InspectTextureSlot(u32 tex_slot) const noexcept;
    [[nodiscard]] BindlessTexLookupDiag InspectTextureLookup(VAddr guest_addr,
                                                             bool is_srgb) const noexcept;
    void InspectTextureSlotsBatch(const u16* tex_slots, BindlessTexSlotMeta* out_meta,
                                  size_t count) const noexcept;
    void LogAuditSummary(const char* reason = "periodic") const;

private:
    struct MaterialTexSub {
        u32 mat_id{0u};
        u8 tex_idx{0u};
        u8 is_resolved{0u};
    };

    bool InitVulkanResources();
    bool CreateImmutableSamplers(float aniso_level,
                                 std::array<vk::UniqueSampler, kBindlessReservedSamplerSlots>& out);
    void EnsureFallbackTexturesUploaded();
    void RecordFallbackTextureInit();
    void FlushDirtyMaterials(bool wait_if_busy = false);
    void NoteGuestTextureRangeRetired(VAddr addr, u64 size) noexcept;
    [[nodiscard]] bool IsGuestAddrSubscribed(VAddr guest_addr) const noexcept;
    void WriteTextureDescriptorLocked(u32 slot, vk::ImageView view) noexcept;
    void RepatchMaterialsForTexKeyLocked(const BindlessTexLookupKey& key,
                                         u32 active_slot) noexcept;

    u32 RegisterSampledImageView(vk::ImageView view, VAddr guest_addr, bool is_srgb,
                                 bool lookup_eligible, u8 lookup_priority, u32 width, u32 height,
                                 u32 vk_format, bool is_gpu_rt) noexcept;
    [[nodiscard]] bool PromoteSlotFromGpuRt(u32 slot, VAddr guest_addr, bool is_srgb,
                                            u8 lookup_priority) noexcept;
    void UnregisterSampledImageView(u32 slot, VAddr guest_addr, bool is_srgb) noexcept;

    const Instance& instance_;
    Scheduler& scheduler_;
    BindlessMode mode_{BindlessMode::Off};
    bool supported_{false};
    bool initialized_{false};
    bool fallback_textures_uploaded_{false};

    u32 max_textures_{0u};
    u32 max_samplers_{0u};
    u32 max_materials_{0u};
    u32 staging_slot_capacity_entries_{0u};

    vk::UniqueDescriptorSetLayout set_layout_;
    vk::UniqueDescriptorPool descriptor_pool_;
    vk::DescriptorSet set2_{};

    std::array<VideoCore::HostImage, kBindlessReservedTextureSlots> fallback_images_{};
    std::array<vk::UniqueImageView, kBindlessReservedTextureSlots> fallback_views_{};
    std::array<vk::UniqueSampler, kBindlessReservedSamplerSlots> fallback_samplers_{};
    float active_aniso_level_{1.0f};
    bool syncing_aniso_{false};
    std::unique_ptr<VideoCore::Buffer> fallback_init_staging_;
    u64 fallback_init_tick_{0u};

    struct MaterialStagingSlot {
        MaterialStagingSlot();
        ~MaterialStagingSlot();
        std::unique_ptr<VideoCore::Buffer> buf;
    };

    std::unique_ptr<VideoCore::Buffer> material_ssbo_;
    std::array<MaterialStagingSlot, kBindlessStagingRingSlots> material_staging_ring_{};
    BindlessStagingRingTracker<kBindlessStagingRingSlots> material_staging_tracker_{};

    mutable std::mutex mutex_;
    BindlessSlotAllocator tex_alloc_;
    BindlessMaterialTable material_table_;
    BindlessTextureLookupIndex tex_lookup_;
    std::vector<BindlessTexSlotMeta> tex_slot_meta_;
    BindlessGbufAuditStats gbuf_audit_;

    // Reverse subscription map: `(guest_addr, is_srgb) -> list of (mat_id, tex_idx)` for automatic
    // deferred patching on texture stream-in and clean fallback on texture eviction/recreation.
    std::unordered_map<BindlessTexLookupKey, std::vector<MaterialTexSub>, BindlessTexLookupKeyHash>
        tex_key_to_mat_subs_;
    u64 stat_mat_tex_total_{0u};
    u64 stat_mat_tex_resolved_{0u};
    u64 stat_mat_tex_pending_{0u};
    u64 stat_mat_tex_materialized_{0u};
    u64 stat_retired_range_sub_hits_{0u};
    std::array<u64, kTexExtractDiagCount> tex_extract_diag_{};

    BindlessPendingMaterializeQueue pending_materialize_;
    std::atomic<bool> has_pending_materialize_{false};

    // External (per-entity DOL1/DOL2) key subscriptions + deduplicated slot-change event queue
    // drained lock-order-safely on CPU 3 by `StaticMeshRegistry::SyncEntityDolSlots`.
    std::unordered_map<BindlessTexLookupKey, u32, BindlessTexLookupKeyHash> external_tex_sub_refs_;
    std::unordered_map<BindlessTexLookupKey, u32, BindlessTexLookupKeyHash> pending_tex_slot_events_;
    std::atomic<bool> has_pending_tex_slot_events_{false};
    std::unordered_set<u32> retired_mat_ids_;
    std::atomic<bool> has_retired_mat_ids_{false};
    std::unordered_set<u32> retired_skin_mat_ids_;
    std::atomic<bool> has_retired_skin_mat_ids_{false};
    std::unordered_set<BindlessTexLookupKey, BindlessTexLookupKeyHash> retired_ext_tex_keys_;
    std::atomic<bool> has_retired_ext_tex_keys_{false};

    enum class PendingDiagReason : u8 {
        None = 0u,
        NotAttempted = 1u,
        NoCachedTSharp = 2u,
        EvictedRequeued = 3u,
        InvalidTSharp = 4u,
        InvalidSwizzle = 5u,
        UndefinedVkFmt = 6u,
        ZeroGuestDesc = 7u,
        UnmappedGpuPages = 8u,
        FindImageNull = 9u,
        ViewNoBindlessSlot = 10u,
        SlotNotLive = 11u,
    };
    struct PendingDiagState {
        u32 view_slot{kInvalidBindlessSlot};
        PendingDiagReason reason{PendingDiagReason::None};
        u8 tries{0u};
    };
    static const char* PendingDiagReasonName(PendingDiagReason r) noexcept;
    void RecordPendingDiagLocked(const BindlessTexLookupKey& key, u32 view_slot,
                                 PendingDiagReason reason, u8 tries) noexcept;

    // Tracks alias keys inserted via `MaterializePendingTextures` (e.g. parent-image overlaps,
    // sRGB->UNORM hardware format downgrades, or non-lookup-eligible cached views) keyed by live
    // texture slot so `UnregisterSampledImageView` always cleans them up on eviction/retirement.
    std::unordered_map<u32, std::vector<BindlessTexLookupKey>> slot_alias_keys_;
    std::unordered_map<BindlessTexLookupKey, PendingDiagState, BindlessTexLookupKeyHash>
        diag_pending_state_;
    mutable std::atomic<bool> pending_diag_logged_{false};

    struct SemMissSample {
        std::string name;
        u32 tex_type{0u};
        s32 ps_slot{0};
    };
    static constexpr size_t kMaxSemMissSamples = 8u;
    std::vector<SemMissSample> sem_miss_samples_;
    mutable std::atomic<bool> sem_miss_logged_{false};

    std::chrono::steady_clock::time_point last_log_tp_{};
    std::atomic<bool> has_dirty_materials_{true};
    std::atomic<bool> has_quarantined_slots_{false};
    u32 maint_log_poll_{0u};

    static inline std::atomic<BindlessRegistry*> s_active_instance_{nullptr};
};

} // namespace Vulkan

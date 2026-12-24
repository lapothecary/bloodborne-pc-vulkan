// SPDX-License-Identifier: GPL-2.0-or-later
// GPU-Driven Tier 2 (Module 2): Bindless Textures & Materials (Set 2) pure C++20 contracts.
//
// Descriptor Set Contract (strictly preserved across Tier 1, Tier 2, and Stage 2 RT):
//   - Set 0: Legacy PS4 shader bindings (untouched).
//   - Set 1: Reserved for Character Motion Vectors 16 B UBO (untouched).
//   - Set 2: Bindless Registry:
//       * binding 0: `texture2D[]` (VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, UPDATE_AFTER_BIND | PARTIALLY_BOUND)
//       * binding 1: `sampler[]`   (VK_DESCRIPTOR_TYPE_SAMPLER,       UPDATE_AFTER_BIND | PARTIALLY_BOUND)
//       * binding 2: `GpuMaterialEntry[]` SSBO (128 B per deduplicated static material)
//
// Zero Vulkan headers so all allocators, timeline quarantine, and tables are 100% unit-testable.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Vulkan {

inline constexpr uint32_t kBindlessDescriptorSetIndex = 2u;
inline constexpr uint32_t kBindlessBindingTextures = 0u;
inline constexpr uint32_t kBindlessBindingSamplers = 1u;
inline constexpr uint32_t kBindlessBindingMaterials = 2u;

inline constexpr uint32_t kInvalidBindlessSlot = 0xFFFFFFFFu;

// Immutable 1x1 fallback texture slots [0..3]: never allocated, never retired.
inline constexpr uint32_t kBindlessTexFallbackWhite = 0u;            // [255, 255, 255, 255]
inline constexpr uint32_t kBindlessTexFallbackFlatNormal = 1u;       // [128, 128, 255, 255]
inline constexpr uint32_t kBindlessTexFallbackBlack = 2u;            // [0,   0,   0,   0  ]
inline constexpr uint32_t kBindlessTexFallbackDefaultRoughSpec = 3u; // [128, 128, 128, 255]
inline constexpr uint32_t kBindlessReservedTextureSlots = 4u;

// Immutable fallback sampler slot 0: linear + repeat + max aniso.
inline constexpr uint32_t kBindlessSamplerFallbackDefault = 0u;
inline constexpr uint32_t kBindlessReservedSamplerSlots = 1u;

// Immutable fallback material slot 0: safe neutral opaque material pointing at fallback textures.
inline constexpr uint32_t kBindlessDefaultMaterialSlot = 0u;

inline constexpr uint32_t kBindlessMaxTexturesDefault = 32768u;
inline constexpr uint32_t kBindlessMaxTexturesLowVram = 8192u;
inline constexpr uint32_t kBindlessMaxSamplersDefault = 1024u;
inline constexpr uint32_t kBindlessMaxMaterialsDefault = 16384u;
inline constexpr uint32_t kBindlessMaxMaterialsLowVram = 8192u;

enum class BindlessMode : uint32_t {
    Off = 0u,
    Active = 1u,
    DryRunAudit = 2u,
};

[[nodiscard]] inline BindlessMode ParseBindlessModeEnv(const char* env) noexcept {
    if (!env || !env[0]) {
        return BindlessMode::Off;
    }
    const int v = std::atoi(env);
    if (v == 1) {
        return BindlessMode::Active;
    }
    if (v == 2) {
        return BindlessMode::DryRunAudit;
    }
    return BindlessMode::Off;
}

[[nodiscard]] inline BindlessMode GetBindlessMode() noexcept {
    static const BindlessMode mode = ParseBindlessModeEnv(std::getenv("BB_GPU_BINDLESS"));
    return mode;
}

/// Sealed from real Bloodborne FLVER2 maps (2,767 files, 13,586 meshes) and all 71 .spx stems
/// in `allmaterialbnd.mtdbnd.dcx`: Static G-Buffer PSO buckets for Tier 2 Module 3.
enum class GbufPsoBucket : uint8_t {
    Fallback = 0u,         ///< Grass/Cloth/Water/Displacement/SOPos/Hair/Snow/Pom/Emi/SSS/unsupported layout
    Opaque1Layer = 1u,     ///< 1-layer opaque (GXFlver_ColDifSpcBump{DOL,EnvDOL,Ibl,GI} -> ps_bb10e440_gbuf)
    Opaque2LayerAlb = 2u,  ///< 2-layer albedo dirt/blend (GXFlver_ColDifSpcBumpDirtMaskDOL -> ps_8aba0ecd_gbuf)
    Opaque2LayerFull = 3u, ///< Full 2-layer PBR blend (GXFlver_ColDifSpcBumpMul{Mask,}{Env,}{DOL,Ibl})
    AlphaCutout1L = 4u,    ///< Rigid 1-layer alpha-test cutout (future Tier 2 cutout bucket)
    Count = 5u,
};

enum class GbufFallbackReason : uint8_t {
    None = 0u,
    UnsupportedSpx = 1u,
    AlphaOrTranslucent = 2u,
    WindOrSkin = 3u,
    MultiVbStream = 4u,
    MissingAttrs = 5u,
    Other = 6u,
    Count = 7u,
};

// `GpuMaterialEntry::flags` bits (low 8 bits store `GbufPsoBucket`).
inline constexpr uint32_t kGpuMatFlagAlphaTest = 1u << 8;
inline constexpr uint32_t kGpuMatFlagHasLightmap = 1u << 9;
inline constexpr uint32_t kGpuMatFlagHasEnvMap = 1u << 10;
inline constexpr uint32_t kGpuMatFlagTwoLayer = 1u << 11;
inline constexpr uint32_t kGpuMatFlagHasDetailBump = 1u << 12;
inline constexpr uint32_t kGpuMatFlagCullNone = 1u << 13;

// Texture slot indices inside `GpuMaterialEntry::tex_slots[12]`.
inline constexpr uint32_t kMatTexDiffuse0 = 0u;
inline constexpr uint32_t kMatTexNormal0 = 1u;
inline constexpr uint32_t kMatTexSpec0 = 2u;
inline constexpr uint32_t kMatTexShininess0 = 3u;
inline constexpr uint32_t kMatTexDiffuse1 = 4u;
inline constexpr uint32_t kMatTexNormal1 = 5u;
inline constexpr uint32_t kMatTexSpec1 = 6u;
inline constexpr uint32_t kMatTexShininess1 = 7u;
inline constexpr uint32_t kMatTexBlendMask = 8u;
inline constexpr uint32_t kMatTexDetailBump = 9u;
inline constexpr uint32_t kMatTexLightmapDol1 = 10u;
inline constexpr uint32_t kMatTexLightmapDol2 = 11u;

/// GPU SSBO record for `Set 2, binding 2` (`GpuMaterialTable`, 128 B = 2 cache lines).
/// Read by Tier 2 Static G-Buffer fragment shaders via `nonuniformEXT(tex_slots[i])`.
struct alignas(16) GpuMaterialEntry {
    uint16_t tex_slots[12]{
        kBindlessTexFallbackWhite,            // Diffuse0
        kBindlessTexFallbackFlatNormal,       // Normal0
        kBindlessTexFallbackDefaultRoughSpec, // Spec0
        kBindlessTexFallbackDefaultRoughSpec, // Shininess0
        kBindlessTexFallbackWhite,            // Diffuse1
        kBindlessTexFallbackFlatNormal,       // Normal1
        kBindlessTexFallbackDefaultRoughSpec, // Spec1
        kBindlessTexFallbackDefaultRoughSpec, // Shininess1
        kBindlessTexFallbackBlack,            // BlendMask
        kBindlessTexFallbackFlatNormal,       // DetailBump
        kBindlessTexFallbackBlack,            // LightmapDOL1
        kBindlessTexFallbackBlack,            // LightmapDOL2
    };                                          // +0x00 (24 B)
    uint16_t sampler_slots[4]{0u, 0u, 0u, 0u};  // +0x18 (8 B): [0]=base, [1]=layer2, [2]=detail, [3]=lightmap
    uint32_t flags{0u};                         // +0x20: bits [0..7]=GbufPsoBucket, bits [8..]=kGpuMatFlag*
    uint32_t flver_mat_flags{0u};               // +0x24: raw resolvedMat+0x18 flags
    uint32_t mat_key_hash{0u};                  // +0x28: deterministic GXFlverMaterial identity hash
    float alpha_cutoff{0.0f};                   // +0x2c: 0.5f for cutout, 0.0f for opaque
    float albedo_scale[4]{1.0f, 1.0f, 1.0f, 1.0f};       // +0x30: GXMaterialCBState reg 0 / albedo scale
    float spec_rough_params[4]{1.0f, 1.0f, 1.0f, 0.0f};  // +0x40: GXMaterialCBState reg 1 / spec-rough params
    float uv_scale01[4]{1.0f, 1.0f, 1.0f, 1.0f};         // +0x50: layer 0 & layer 1 UV scales
    float uv_scale23[4]{1.0f, 1.0f, 1.0f, 1.0f};         // +0x60: detail & lightmap UV scales
    float extra_params[4]{0.0f, 0.0f, 0.0f, 0.0f};       // +0x70: lightmap / blend / emissive params

    [[nodiscard]] bool operator==(const GpuMaterialEntry& rhs) const noexcept {
        return std::memcmp(this, &rhs, sizeof(GpuMaterialEntry)) == 0;
    }

    [[nodiscard]] uint64_t Hash() const noexcept {
        uint64_t h = 0xcbf29ce484222325ULL;
        const auto* bytes = reinterpret_cast<const uint8_t*>(this);
        for (size_t i = 0; i < sizeof(GpuMaterialEntry); ++i) {
            h ^= bytes[i];
            h *= 0x100000001b3ULL;
        }
        h ^= h >> 33u;
        h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 33u;
        return h;
    }
};
static_assert(sizeof(GpuMaterialEntry) == 128u, "GpuMaterialEntry must be exactly 128 bytes");
static_assert(alignof(GpuMaterialEntry) == 16u, "GpuMaterialEntry must be 16-byte aligned");
static_assert(offsetof(GpuMaterialEntry, tex_slots) == 0x00u);
static_assert(offsetof(GpuMaterialEntry, sampler_slots) == 0x18u);
static_assert(offsetof(GpuMaterialEntry, flags) == 0x20u);
static_assert(offsetof(GpuMaterialEntry, alpha_cutoff) == 0x2cu);
static_assert(offsetof(GpuMaterialEntry, albedo_scale) == 0x30u);
static_assert(offsetof(GpuMaterialEntry, spec_rough_params) == 0x40u);
static_assert(offsetof(GpuMaterialEntry, uv_scale01) == 0x50u);
static_assert(offsetof(GpuMaterialEntry, uv_scale23) == 0x60u);
static_assert(offsetof(GpuMaterialEntry, extra_params) == 0x70u);

[[nodiscard]] inline GpuMaterialEntry MakeDefaultGpuMaterialEntry() noexcept {
    GpuMaterialEntry e{};
    e.flags = static_cast<uint32_t>(GbufPsoBucket::Opaque1Layer);
    return e;
}

// ============================================================================
// Pure CPU Slot Allocator with Immutable Reserved Slots & gpu_timeline Quarantine
// ============================================================================

class BindlessSlotAllocator {
public:
    BindlessSlotAllocator() = default;
    BindlessSlotAllocator(uint32_t capacity, uint32_t reserved_slots) {
        Reset(capacity, reserved_slots);
    }

    void Reset(uint32_t capacity, uint32_t reserved_slots) {
        capacity_ = capacity;
        reserved_slots_ = std::min(reserved_slots, capacity);
        next_slot_ = reserved_slots_;
        live_count_ = 0u;
        total_retired_ = 0u;
        total_reclaimed_ = 0u;
        max_retire_tick_ = 0u;
        has_unsorted_ticks_ = false;
        free_list_.clear();
        quarantine_.clear();
        slot_state_.assign(capacity_, 0u); // 0=free, 1=live, 2=quarantined
        for (uint32_t i = 0; i < reserved_slots_; ++i) {
            slot_state_[i] = 3u; // 3=immutable reserved fallback
        }
    }

    [[nodiscard]] uint32_t Allocate() {
        uint32_t slot = kInvalidBindlessSlot;
        if (!free_list_.empty()) {
            slot = free_list_.back();
            free_list_.pop_back();
        } else if (next_slot_ < capacity_) {
            slot = next_slot_++;
        } else {
            return kInvalidBindlessSlot;
        }
        slot_state_[slot] = 1u;
        ++live_count_;
        return slot;
    }

    /// Moves a live slot into the `gpu_timeline` quarantine queue.
    /// Returns true if the slot transitioned from live -> quarantined; false if reserved/invalid/duplicate.
    bool Retire(uint32_t slot, uint64_t retire_tick) {
        if (slot < reserved_slots_ || slot >= capacity_) {
            return false;
        }
        if (slot_state_[slot] != 1u) {
            return false;
        }
        slot_state_[slot] = 2u;
        if (live_count_ > 0u) {
            --live_count_;
        }
        if (retire_tick < max_retire_tick_) {
            has_unsorted_ticks_ = true;
        } else {
            max_retire_tick_ = retire_tick;
        }
        quarantine_.push_back(QuarantineItem{retire_tick, slot});
        ++total_retired_;
        return true;
    }

    template <typename IsFreePred>
    uint32_t ReclaimCompletedIf(IsFreePred&& is_free) {
        uint32_t reclaimed = 0u;
        if (!has_unsorted_ticks_) {
            while (!quarantine_.empty() && is_free(quarantine_.front().retire_tick)) {
                const uint32_t slot = quarantine_.front().slot;
                quarantine_.pop_front();
                if (slot >= reserved_slots_ && slot < capacity_ && slot_state_[slot] == 2u) {
                    slot_state_[slot] = 0u;
                    free_list_.push_back(slot);
                    ++total_reclaimed_;
                    ++reclaimed;
                }
            }
            if (quarantine_.empty()) {
                max_retire_tick_ = 0u;
            }
            return reclaimed;
        }

        std::deque<QuarantineItem> remaining;
        uint64_t new_max = 0u;
        bool still_unsorted = false;
        for (const auto& item : quarantine_) {
            if (is_free(item.retire_tick)) {
                if (item.slot >= reserved_slots_ && item.slot < capacity_ &&
                    slot_state_[item.slot] == 2u) {
                    slot_state_[item.slot] = 0u;
                    free_list_.push_back(item.slot);
                    ++total_reclaimed_;
                    ++reclaimed;
                }
            } else {
                if (item.retire_tick < new_max) {
                    still_unsorted = true;
                } else {
                    new_max = item.retire_tick;
                }
                remaining.push_back(item);
            }
        }
        quarantine_ = std::move(remaining);
        max_retire_tick_ = new_max;
        has_unsorted_ticks_ = still_unsorted;
        return reclaimed;
    }

    uint32_t ReclaimCompleted(uint64_t completed_tick) {
        return ReclaimCompletedIf([completed_tick](uint64_t retire_tick) {
            return retire_tick <= completed_tick;
        });
    }

    [[nodiscard]] bool IsSlotLive(uint32_t slot) const noexcept {
        return slot < capacity_ && slot_state_[slot] == 1u;
    }
    [[nodiscard]] bool IsSlotReserved(uint32_t slot) const noexcept {
        return slot < reserved_slots_;
    }
    [[nodiscard]] uint32_t Capacity() const noexcept { return capacity_; }
    [[nodiscard]] uint32_t ReservedSlots() const noexcept { return reserved_slots_; }
    [[nodiscard]] uint32_t LiveCount() const noexcept { return live_count_; }
    [[nodiscard]] uint32_t HighWater() const noexcept { return next_slot_; }
    [[nodiscard]] size_t QuarantinedCount() const noexcept { return quarantine_.size(); }
    [[nodiscard]] uint64_t TotalRetired() const noexcept { return total_retired_; }
    [[nodiscard]] uint64_t TotalReclaimed() const noexcept { return total_reclaimed_; }

private:
    struct QuarantineItem {
        uint64_t retire_tick{0u};
        uint32_t slot{0u};
    };

    uint32_t capacity_{0u};
    uint32_t reserved_slots_{0u};
    uint32_t next_slot_{0u};
    uint32_t live_count_{0u};
    uint64_t total_retired_{0u};
    uint64_t total_reclaimed_{0u};
    uint64_t max_retire_tick_{0u};
    bool has_unsorted_ticks_{false};
    std::vector<uint8_t> slot_state_;
    std::vector<uint32_t> free_list_;
    std::deque<QuarantineItem> quarantine_;
};

// ============================================================================
// Pure CPU Deduplicated Sampler Table (refcounted + gpu_timeline quarantine)
// ============================================================================

class BindlessSamplerTable {
public:
    BindlessSamplerTable() = default;
    explicit BindlessSamplerTable(uint32_t capacity,
                                  uint32_t reserved_slots = kBindlessReservedSamplerSlots) {
        Reset(capacity, reserved_slots);
    }

    void Reset(uint32_t capacity, uint32_t reserved_slots = kBindlessReservedSamplerSlots) {
        alloc_.Reset(capacity, reserved_slots);
        key_to_entry_.clear();
        dedup_hits_ = 0u;
    }

    [[nodiscard]] uint32_t Acquire(uint64_t key, bool& out_newly_allocated) {
        out_newly_allocated = false;
        auto it = key_to_entry_.find(key);
        if (it != key_to_entry_.end()) {
            ++it->second.ref_count;
            ++dedup_hits_;
            return it->second.slot;
        }
        const uint32_t slot = alloc_.Allocate();
        if (slot == kInvalidBindlessSlot) {
            return kInvalidBindlessSlot;
        }
        key_to_entry_.emplace(key, Entry{slot, 1u});
        out_newly_allocated = true;
        return slot;
    }

    /// Decrements refcount for `key`. Returns true and writes `out_retired_slot` ONLY when the
    /// final reference drops to 0 and the slot enters quarantine.
    bool Release(uint64_t key, uint64_t retire_tick, uint32_t& out_retired_slot) {
        out_retired_slot = kInvalidBindlessSlot;
        auto it = key_to_entry_.find(key);
        if (it == key_to_entry_.end()) {
            return false;
        }
        if (it->second.ref_count > 1u) {
            --it->second.ref_count;
            return false;
        }
        const uint32_t slot = it->second.slot;
        key_to_entry_.erase(it);
        if (alloc_.Retire(slot, retire_tick)) {
            out_retired_slot = slot;
            return true;
        }
        return false;
    }

    [[nodiscard]] uint32_t FindSlot(uint64_t key) const noexcept {
        auto it = key_to_entry_.find(key);
        return (it != key_to_entry_.end()) ? it->second.slot : kInvalidBindlessSlot;
    }

    template <typename IsFreePred>
    uint32_t ReclaimCompletedIf(IsFreePred&& is_free) {
        return alloc_.ReclaimCompletedIf(std::forward<IsFreePred>(is_free));
    }

    uint32_t ReclaimCompleted(uint64_t completed_tick) {
        return alloc_.ReclaimCompleted(completed_tick);
    }

    [[nodiscard]] uint32_t LiveCount() const noexcept { return alloc_.LiveCount(); }
    [[nodiscard]] uint32_t Capacity() const noexcept { return alloc_.Capacity(); }
    [[nodiscard]] size_t QuarantinedCount() const noexcept { return alloc_.QuarantinedCount(); }
    [[nodiscard]] uint64_t TotalReclaimed() const noexcept { return alloc_.TotalReclaimed(); }
    [[nodiscard]] uint64_t DedupHits() const noexcept { return dedup_hits_; }

private:
    struct Entry {
        uint32_t slot{kInvalidBindlessSlot};
        uint32_t ref_count{0u};
    };

    BindlessSlotAllocator alloc_;
    std::unordered_map<uint64_t, Entry> key_to_entry_;
    uint64_t dedup_hits_{0u};
};

// ============================================================================
// Pure CPU Deduplicated Material Table (GpuMaterialEntry[] + dirty upload range)
// ============================================================================

class BindlessMaterialTable {
public:
    BindlessMaterialTable() = default;
    explicit BindlessMaterialTable(uint32_t capacity) {
        Reset(capacity);
    }

    void Reset(uint32_t capacity) {
        capacity_ = std::max(capacity, 1u);
        entries_.clear();
        dedup_.clear();
        dedup_hits_ = 0u;
        const GpuMaterialEntry def = MakeDefaultGpuMaterialEntry();
        entries_.push_back(def);
        dedup_.emplace(def, kBindlessDefaultMaterialSlot);
        dirty_min_ = 0u;
        dirty_max_ = 1u;
    }

    [[nodiscard]] uint32_t Intern(const GpuMaterialEntry& entry) {
        if (entries_.empty()) {
            Reset(capacity_ > 0u ? capacity_ : kBindlessMaxMaterialsDefault);
        }
        auto it = dedup_.find(entry);
        if (it != dedup_.end()) {
            ++dedup_hits_;
            return it->second;
        }
        if (entries_.size() >= capacity_) {
            return kBindlessDefaultMaterialSlot;
        }
        const uint32_t id = static_cast<uint32_t>(entries_.size());
        entries_.push_back(entry);
        dedup_.emplace(entry, id);
        dirty_min_ = std::min(dirty_min_, id);
        dirty_max_ = std::max(dirty_max_, id + 1u);
        return id;
    }

    [[nodiscard]] bool ConsumeDirtyRange(uint32_t& out_first, uint32_t& out_count) noexcept {
        if (dirty_min_ >= dirty_max_) {
            out_first = 0u;
            out_count = 0u;
            return false;
        }
        out_first = dirty_min_;
        out_count = dirty_max_ - dirty_min_;
        dirty_min_ = UINT32_MAX;
        dirty_max_ = 0u;
        return true;
    }

    [[nodiscard]] const std::vector<GpuMaterialEntry>& Entries() const noexcept { return entries_; }
    [[nodiscard]] uint32_t Count() const noexcept { return static_cast<uint32_t>(entries_.size()); }
    [[nodiscard]] uint32_t Capacity() const noexcept { return capacity_; }
    [[nodiscard]] uint64_t DedupHits() const noexcept { return dedup_hits_; }

private:
    struct EntryHash {
        size_t operator()(const GpuMaterialEntry& e) const noexcept {
            return static_cast<size_t>(e.Hash());
        }
    };

    uint32_t capacity_{kBindlessMaxMaterialsDefault};
    std::vector<GpuMaterialEntry> entries_;
    std::unordered_map<GpuMaterialEntry, uint32_t, EntryHash> dedup_;
    uint32_t dirty_min_{UINT32_MAX};
    uint32_t dirty_max_{0u};
    uint64_t dedup_hits_{0u};
};

struct BindlessGbufAuditStats {
    std::array<uint64_t, static_cast<size_t>(GbufPsoBucket::Count)> bucket_submeshes{};
    std::array<uint64_t, static_cast<size_t>(GbufFallbackReason::Count)> fallback_reasons{};
    uint64_t total_static_submeshes{0u};

    void NoteSubmesh(GbufPsoBucket bucket, GbufFallbackReason fb_reason) noexcept {
        ++total_static_submeshes;
        const size_t bi = static_cast<size_t>(bucket);
        if (bi < bucket_submeshes.size()) {
            ++bucket_submeshes[bi];
        }
        if (bucket == GbufPsoBucket::Fallback) {
            const size_t fi = static_cast<size_t>(fb_reason);
            if (fi < fallback_reasons.size()) {
                ++fallback_reasons[fi];
            }
        }
    }

    [[nodiscard]] uint64_t CoveredSubmeshes() const noexcept {
        uint64_t sum = 0u;
        for (size_t i = 1u; i < bucket_submeshes.size(); ++i) {
            sum += bucket_submeshes[i];
        }
        return sum;
    }

    [[nodiscard]] double CoveragePercent() const noexcept {
        return total_static_submeshes > 0u
                   ? (100.0 * static_cast<double>(CoveredSubmeshes()) /
                      static_cast<double>(total_static_submeshes))
                   : 0.0;
    }
};

} // namespace Vulkan

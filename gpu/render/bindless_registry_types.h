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
// Zero Vulkan headers so all allocators, timeline quarantine, lookup indices, staging ring,
// and refcounted tables are 100% standalone unit-testable.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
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
inline constexpr uint32_t kBindlessStagingRingSlots = 4u;

inline constexpr uint32_t kInvalidBindlessSlot = 0xFFFFFFFFu;

// Immutable 1x1 fallback texture slots [0..3]: never allocated, never retired.
inline constexpr uint32_t kBindlessTexFallbackWhite = 0u;            // [255, 255, 255, 255]
inline constexpr uint32_t kBindlessTexFallbackFlatNormal = 1u;       // [128, 128, 255, 255]
inline constexpr uint32_t kBindlessTexFallbackBlack = 2u;            // [0,   0,   0,   0  ]
inline constexpr uint32_t kBindlessTexFallbackDefaultRoughSpec = 3u; // [128, 128, 128, 255]
inline constexpr uint32_t kBindlessReservedTextureSlots = 4u;

// Immutable built-in material sampler slots [0..3] (Aniso16x Linear):
//   0 = Repeat/Repeat (also fallback default), 1 = Clamp/Clamp, 2 = ClampU/RepeatV, 3 = RepeatU/ClampV.
inline constexpr uint32_t kBindlessSamplerFallbackDefault = 0u;
inline constexpr uint32_t kBindlessSamplerRepeatRepeat = 0u;
inline constexpr uint32_t kBindlessSamplerClampClamp = 1u;
inline constexpr uint32_t kBindlessSamplerClampRepeat = 2u;
inline constexpr uint32_t kBindlessSamplerRepeatClamp = 3u;
inline constexpr uint32_t kBindlessReservedSamplerSlots = 4u;

/// Maps FLVER2 `Texture + 0x10/+0x11` (`entry + 0x1c/+0x1d` wrapU/wrapV: nonzero=Repeat, 0=Clamp)
/// into immutable Set 2 binding 1 sampler slot [0..3].
[[nodiscard]] constexpr uint32_t EncodeBindlessWrapMode(uint8_t wrap_u, uint8_t wrap_v) noexcept {
    if (wrap_u != 0u && wrap_v != 0u) {
        return kBindlessSamplerRepeatRepeat;
    }
    if (wrap_u == 0u && wrap_v == 0u) {
        return kBindlessSamplerClampClamp;
    }
    return (wrap_u == 0u) ? kBindlessSamplerClampRepeat : kBindlessSamplerRepeatClamp;
}

// Immutable fallback material slot 0: safe neutral opaque material pointing at fallback textures.
inline constexpr uint32_t kBindlessDefaultMaterialSlot = 0u;

inline constexpr uint32_t kBindlessMaxTexturesDefault = 32768u;
inline constexpr uint32_t kBindlessMaxTexturesLowVram = 16384u; // ~1 MiB descriptor pool; avoids 8192 exhaustion on 8 GiB cards
inline constexpr uint32_t kBindlessMaxSamplersDefault = kBindlessReservedSamplerSlots; // Strictly 4 immutable wrap samplers (0..3)
inline constexpr uint32_t kBindlessMaxMaterialsDefault = 16384u;
inline constexpr uint32_t kBindlessMaxMaterialsLowVram = 16384u;

/// Bloodborne PS4's native scene material sampler anisotropy (`GXStatePresetCache` slots 8..15, 17
/// at VMA `0x21aeca0` all initialize `filterMode = 8 (AnisoLinear)` with `maxAnisotropy = 4u`).
/// When `BbSettings::anisotropic` is `0` or `1` ("Off / Default" override), Legacy `ForceAnisotropy`
/// (`raster_textures.cpp:2221`) returns early and preserves the game's native 4x AF on scene
/// materials; Bindless wrap samplers `0..3` must match that exact 4x floor instead of dropping to
/// 1x trilinear (which blurs oblique roofs and mip-erodes thin alpha-cutout icicles vs Legacy).
inline constexpr float kBindlessPs4NativeAniso = 4.0f;

/// Resolves effective anisotropic filtering level (`1.0f` if HW unsupported, else clamped to
/// `[1..hw_max]`) for Bindless immutable wrap samplers `0..3` from `BbSettings::anisotropic`.
[[nodiscard]] constexpr float ResolveBindlessAnisoLevel(int setting_af, bool hw_supported,
                                                        float hw_max_aniso) noexcept {
    if (!hw_supported || hw_max_aniso <= 1.0f) {
        return 1.0f;
    }
    const float req =
        (setting_af <= 1) ? kBindlessPs4NativeAniso : static_cast<float>(setting_af);
    return (req < hw_max_aniso) ? req : hw_max_aniso;
}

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

/// Resolves effective Bindless mode: honors explicit `BB_GPU_BINDLESS` when set; when unset/empty,
/// tracks `BB_GPU_GBUF_MDI` (which defaults to `Active (1)` on `beta`: `0` -> Off, `2` -> DryRunAudit,
/// unset or `1` -> Active).
[[nodiscard]] inline BindlessMode ResolveEffectiveBindlessMode(const char* bindless_env,
                                                               const char* gbuf_mdi_env) noexcept {
    if (bindless_env && bindless_env[0]) {
        return ParseBindlessModeEnv(bindless_env);
    }
    if (gbuf_mdi_env && gbuf_mdi_env[0]) {
        const int gv = std::atoi(gbuf_mdi_env);
        if (gv == 0) {
            return BindlessMode::Off;
        }
        if (gv == 2) {
            return BindlessMode::DryRunAudit;
        }
        return BindlessMode::Active;
    }
    return BindlessMode::Active;
}

[[nodiscard]] inline BindlessMode GetBindlessMode() noexcept {
    static const BindlessMode mode =
        ResolveEffectiveBindlessMode(std::getenv("BB_GPU_BINDLESS"), std::getenv("BB_GPU_GBUF_MDI"));
    return mode;
}

/// Sealed from real Bloodborne FLVER2 maps (2,767 files, 13,586 meshes) and all 71 .spx stems
/// in `allmaterialbnd.mtdbnd.dcx`: Static G-Buffer PSO buckets for Tier 2 Module 3.
enum class GbufPsoBucket : uint8_t {
    Fallback = 0u,         ///< Grass/Cloth/Water/Displacement/SOPos/Hair/Snow/Pom/Emi/SSS/unsupported layout
    Opaque1Layer = 1u,     ///< 1-layer DOL opaque (GXFlver_ColDifSpcBumpDOL -> ps_bb10e440_gbuf; excludes Ibl/Detail/GI/Env)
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
    BoneOrObj = 6u,
    Other = 7u,
    Count = 8u,
};

// Gate failure counters for `extractMaterialTexturesFromResolvedMat` (`BB_GPU_BINDLESS=2` diagnostics).
inline constexpr size_t kTexExtractDiagCount = 8u;
inline constexpr size_t kTexDiagBadMat = 0u;
inline constexpr size_t kTexDiagEmptyList = 1u;
inline constexpr size_t kTexDiagSemMiss = 2u;
inline constexpr size_t kTexDiagBadSlotObj = 3u;
inline constexpr size_t kTexDiagBadTexWrap = 4u;
inline constexpr size_t kTexDiagBadSrvVtbl = 5u;
inline constexpr size_t kTexDiagBadImgType = 6u;
inline constexpr size_t kTexDiagZeroVa = 7u;

// `GpuMaterialEntry::flags` bits (low 8 bits store `GbufPsoBucket`).
inline constexpr uint32_t kGpuMatFlagAlphaTest = 1u << 8;
inline constexpr uint32_t kGpuMatFlagHasLightmap = 1u << 9;
inline constexpr uint32_t kGpuMatFlagHasEnvMap = 1u << 10;
inline constexpr uint32_t kGpuMatFlagTwoLayer = 1u << 11;
inline constexpr uint32_t kGpuMatFlagHasDetailBump = 1u << 12;
inline constexpr uint32_t kGpuMatFlagCullNone = 1u << 13;
inline constexpr uint32_t kGpuMatFlagEmissive = 1u << 14; ///< PT-2B: Emi SPX / g_EmissiveTexture in slot 10

// Texture slot indices inside `GpuMaterialEntry::tex_slots[12]` (sealed from eboot 0x5360720).
inline constexpr uint32_t kMatTexDiffuse0 = 0u;     // PS slot 0  (g_DiffuseTexture)
inline constexpr uint32_t kMatTexNormal0 = 1u;      // PS slot 3  (g_BumpmapTexture)
inline constexpr uint32_t kMatTexSpec0 = 2u;        // PS slot 1  (g_SpecularTexture)
inline constexpr uint32_t kMatTexShininess0 = 3u;   // PS slot 2  (g_ShininessTexture)
inline constexpr uint32_t kMatTexDiffuse1 = 4u;     // PS slot 7  (g_DiffuseTexture2)
inline constexpr uint32_t kMatTexNormal1 = 5u;      // PS slot 10 (g_BumpmapTexture2)
inline constexpr uint32_t kMatTexSpec1 = 6u;        // PS slot 8  (g_SpecularTexture2)
inline constexpr uint32_t kMatTexShininess1 = 7u;   // PS slot 9  (g_ShininessTexture2)
inline constexpr uint32_t kMatTexBlendMask = 8u;    // PS slot 14 (g_BlendMaskTexture, tex_type=9)
inline constexpr uint32_t kMatTexDetailBump = 9u;   // PS slot 4  (g_DetailBumpmapTexture)
inline constexpr uint32_t kMatTexLightmapDol1 = 10u; // PS slot 26 (g_DOLTexture1 / g_GITexture)
inline constexpr uint32_t kMatTexEmissive = 10u;     // Aliased with DOL1 when kGpuMatFlagEmissive is set (0/47 emissive MTDs use DOL)
inline constexpr uint32_t kMatTexLightmapDol2 = 11u; // PS slot 27 (g_DOLTexture2 / g_EmissiveTexture2)
inline constexpr uint32_t kMatTexSlotCount = 12u;

[[nodiscard]] constexpr uint16_t DefaultFallbackTexSlotForIndex(uint32_t tex_idx) noexcept {
    switch (tex_idx) {
    case kMatTexDiffuse0:
    case kMatTexDiffuse1:
        return static_cast<uint16_t>(kBindlessTexFallbackWhite);
    case kMatTexNormal0:
    case kMatTexNormal1:
    case kMatTexDetailBump:
        return static_cast<uint16_t>(kBindlessTexFallbackFlatNormal);
    case kMatTexSpec0:
    case kMatTexShininess0:
    case kMatTexSpec1:
    case kMatTexShininess1:
        return static_cast<uint16_t>(kBindlessTexFallbackDefaultRoughSpec);
    case kMatTexBlendMask:
    case kMatTexLightmapDol1:
    case kMatTexLightmapDol2:
    default:
        return static_cast<uint16_t>(kBindlessTexFallbackBlack);
    }
}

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
    uint32_t mat_key_hash{0u};                  // +0x28: deterministic content-only GXFlverMaterial hash
    float alpha_cutoff{0.0f};                            // +0x2c: cbData[20] alpha_ref (0.0f opaque, else cutout)
    float albedo_scale[4]{1.0f, 1.0f, 1.0f, 0.0f};       // +0x30: {diffuse_tint.rgb, alpha_pass} (flverMat+0x128)
    float spec_rough_params[4]{1.0f, 1.0f, 1.0f, 0.0f};  // +0x40: {spec_tint.rgb, gloss_raw * 0.00390625f}
    float uv_scale01[4]{1.0f, 1.0f, 1.0f, 1.0f};         // +0x50: {diff0_sx, diff0_sy, diff1_sx, diff1_sy} (off=(1-s)*0.5)
    float uv_scale23[4]{1.0f, 1.0f, 1.0f, 1.0f};         // +0x60: {norm0_sx, norm0_sy, mask_sx, mask_sy}
    float extra_params[4]{0.0f, 0.0f, 0.0f, 0.0f};       // +0x70: {subsurf_scale, mask_scale, mask_offset, dither_scale}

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

/// Stable content-only deduplication key for `BindlessMaterialTable` (decoupled from live
/// `tex_slots[]` patching so streaming textures never invalidate material deduplication).
struct BindlessMaterialKey {
    GpuMaterialEntry base_entry{}; // Always has default fallback tex_slots[] for stable hashing
    std::array<uint64_t, kMatTexSlotCount> tex_guest_addrs{};
    uint16_t tex_srgb_mask{0u};
    uint16_t tex_present_mask{0u};
    uint32_t pad[3]{0u, 0u, 0u}; // Explicit 12-byte tail pad so sizeof == 240 with 0 implicit padding

    [[nodiscard]] bool operator==(const BindlessMaterialKey& rhs) const noexcept {
        return base_entry == rhs.base_entry && tex_guest_addrs == rhs.tex_guest_addrs &&
               tex_srgb_mask == rhs.tex_srgb_mask && tex_present_mask == rhs.tex_present_mask;
    }

    [[nodiscard]] uint64_t Hash() const noexcept {
        uint64_t h = base_entry.Hash();
        for (uint64_t va : tex_guest_addrs) {
            h ^= va + 0x9e3779b97f4a7c15ULL + (h << 6u) + (h >> 2u);
        }
        h ^= (static_cast<uint64_t>(tex_srgb_mask) << 16u) | tex_present_mask;
        h ^= h >> 33u;
        h *= 0xff51afd7ed558ccdULL;
        h ^= h >> 33u;
        return h;
    }
};
static_assert(sizeof(BindlessMaterialKey) == 240u,
              "BindlessMaterialKey must remain 240 B (16-byte aligned, zero implicit tail padding)");
static_assert(offsetof(BindlessMaterialKey, pad) + sizeof(BindlessMaterialKey::pad) ==
                  sizeof(BindlessMaterialKey),
              "BindlessMaterialKey must have zero unnamed tail padding bytes");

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

    template <typename IsFreePred, typename OnReclaimFn>
    uint32_t ReclaimCompletedIf(IsFreePred&& is_free, OnReclaimFn&& on_reclaimed) {
        uint32_t reclaimed = 0u;
        if (!has_unsorted_ticks_) {
            while (!quarantine_.empty() && is_free(quarantine_.front().retire_tick)) {
                const uint32_t slot = quarantine_.front().slot;
                quarantine_.pop_front();
                if (slot >= reserved_slots_ && slot < capacity_ && slot_state_[slot] == 2u) {
                    slot_state_[slot] = 0u;
                    on_reclaimed(slot);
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
                    on_reclaimed(item.slot);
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

    template <typename IsFreePred>
    uint32_t ReclaimCompletedIf(IsFreePred&& is_free) {
        return ReclaimCompletedIf(std::forward<IsFreePred>(is_free), [](uint32_t) noexcept {});
    }

    uint32_t ReclaimCompleted(uint64_t completed_tick) {
        return ReclaimCompletedIf([completed_tick](uint64_t retire_tick) {
            return retire_tick <= completed_tick;
        });
    }

    [[nodiscard]] bool IsSlotLive(uint32_t slot) const noexcept {
        return slot < capacity_ && slot_state_[slot] == 1u;
    }
    [[nodiscard]] uint8_t SlotState(uint32_t slot) const noexcept {
        return slot < capacity_ ? slot_state_[slot] : 0u;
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
// Pure CPU Multi-View (guest_addr, is_srgb) Texture Lookup Index
// ============================================================================

struct BindlessTexLookupKey {
    uint64_t guest_addr{0u};
    bool is_srgb{false};

    [[nodiscard]] bool operator==(const BindlessTexLookupKey& rhs) const noexcept {
        return guest_addr == rhs.guest_addr && is_srgb == rhs.is_srgb;
    }
};

struct BindlessTexLookupKeyHash {
    size_t operator()(const BindlessTexLookupKey& k) const noexcept {
        uint64_t h = k.guest_addr * 0x9e3779b97f4a7c15ULL;
        h ^= k.is_srgb ? 0xbf58476d1ce4e5b9ULL : 0x94d049bb133111ebULL;
        h ^= h >> 30u;
        h *= 0xbf58476d1ce4e5b9ULL;
        h ^= h >> 27u;
        return static_cast<size_t>(h);
    }
};

/// Tracks all live eligible sampled 2D views per `(guest_addr, is_srgb)` with priority ordering
/// (`2` = full mip-chain, `1` = mip-skipped world chain). Deleting a lower/higher view cleanly
/// falls back to the best remaining live view without losing the key or confusing sRGB/UNORM.
class BindlessTextureLookupIndex {
public:
    void Clear() { map_.clear(); }

    /// Inserts `(slot, priority)` under `(guest_addr, is_srgb)`. Returns true if the active
    /// winning slot for this key changed, and sets `out_active_slot` to the current winner.
    bool Insert(uint64_t guest_addr, bool is_srgb, uint32_t slot, uint8_t priority,
                uint32_t& out_active_slot) {
        out_active_slot = kInvalidBindlessSlot;
        if (guest_addr == 0u || slot == kInvalidBindlessSlot) {
            return false;
        }
        auto& vec = map_[BindlessTexLookupKey{guest_addr, is_srgb}];
        const uint32_t prev_best = vec.empty() ? kInvalidBindlessSlot : vec.front().slot;
        for (auto& e : vec) {
            if (e.slot == slot) {
                e.priority = std::max(e.priority, priority);
                e.seq = next_seq_++;
                SortDescending(vec);
                out_active_slot = vec.front().slot;
                return out_active_slot != prev_best;
            }
        }
        vec.push_back(Entry{slot, priority, next_seq_++});
        SortDescending(vec);
        out_active_slot = vec.front().slot;
        return out_active_slot != prev_best;
    }

    /// Removes `slot` from `(guest_addr, is_srgb)`. Returns true if the active winning slot
    /// changed; `out_fallback_slot` is the best remaining live slot or `kInvalidBindlessSlot`.
    bool Remove(uint64_t guest_addr, bool is_srgb, uint32_t slot, uint32_t& out_fallback_slot) {
        out_fallback_slot = kInvalidBindlessSlot;
        if (guest_addr == 0u || slot == kInvalidBindlessSlot) {
            return false;
        }
        auto it = map_.find(BindlessTexLookupKey{guest_addr, is_srgb});
        if (it == map_.end()) {
            return false;
        }
        auto& vec = it->second;
        const uint32_t prev_best = vec.empty() ? kInvalidBindlessSlot : vec.front().slot;
        auto rm = std::find_if(vec.begin(), vec.end(),
                               [slot](const Entry& e) { return e.slot == slot; });
        if (rm == vec.end()) {
            out_fallback_slot = prev_best;
            return false;
        }
        vec.erase(rm);
        if (vec.empty()) {
            map_.erase(it);
            out_fallback_slot = kInvalidBindlessSlot;
            return prev_best != kInvalidBindlessSlot;
        }
        SortDescending(vec);
        out_fallback_slot = vec.front().slot;
        return out_fallback_slot != prev_best;
    }

    [[nodiscard]] uint32_t Lookup(uint64_t guest_addr, bool is_srgb) const noexcept {
        if (guest_addr == 0u) {
            return kInvalidBindlessSlot;
        }
        auto it = map_.find(BindlessTexLookupKey{guest_addr, is_srgb});
        if (it == map_.end() || it->second.empty()) {
            return kInvalidBindlessSlot;
        }
        return it->second.front().slot;
    }

    [[nodiscard]] uint32_t KeyDepth(uint64_t guest_addr, bool is_srgb) const noexcept {
        if (guest_addr == 0u) {
            return 0u;
        }
        auto it = map_.find(BindlessTexLookupKey{guest_addr, is_srgb});
        return (it != map_.end()) ? static_cast<uint32_t>(it->second.size()) : 0u;
    }

    [[nodiscard]] size_t KeyCount() const noexcept { return map_.size(); }

private:
    struct Entry {
        uint32_t slot{kInvalidBindlessSlot};
        uint8_t priority{0u};
        uint64_t seq{0u};
    };

    static void SortDescending(std::vector<Entry>& vec) noexcept {
        // Higher priority wins (`2` full-mip > `1` mip-skipped > `0` alias); among equal-priority
        // views at the same `(guest_addr, is_srgb)`, prefer the NEWEST registration (`seq` desc),
        // matching `TextureCache::FindImage` (last match wins) & `direct_assets_by_addr` semantics.
        std::sort(vec.begin(), vec.end(), [](const Entry& a, const Entry& b) {
            if (a.priority != b.priority) {
                return a.priority > b.priority;
            }
            return a.seq > b.seq;
        });
    }

    uint64_t next_seq_{1u};
    std::unordered_map<BindlessTexLookupKey, std::vector<Entry>, BindlessTexLookupKeyHash> map_;
};

/// Compact per-texture-slot diagnostic & RT-eligibility metadata indexed by Bindless slot.
struct BindlessTexSlotMeta {
    uint64_t guest_addr{0u};
    uint64_t vk_view_handle{0u};
    uint32_t width{0u};
    uint32_t height{0u};
    uint32_t vk_format{0u};
    uint8_t is_srgb{0u};
    uint8_t is_gpu_rt{0u};
    uint8_t lookup_eligible{0u};
    uint8_t live{0u};
};

/// Pure predicate mirroring `VideoCore::Image::IsBindlessGpuRenderTarget()`:
/// excludes real GPU render/depth/storage targets while allowing CPU->GPU streamed world textures
/// uploaded via `DirectUploadTextureSubresource` (`cpu_uploaded_tex == true`).
[[nodiscard]] constexpr bool IsBindlessImageGpuRt(bool usage_rt, bool usage_storage,
                                                  bool usage_depth, bool binding_target,
                                                  bool gpu_modified,
                                                  bool cpu_uploaded_tex) noexcept {
    return usage_rt || usage_storage || usage_depth || binding_target ||
           (gpu_modified && !cpu_uploaded_tex);
}

/// Non-destructively promotes an existing live Bindless texture slot registered while
/// `ImageFlagBits::GpuModified` was temporarily set (e.g., `DirectUploadTextureSubresource`)
/// into `tex_lookup_` once `MarkDirectImmutableAsset` clears `GpuModified`.
/// Returns true if the slot was promoted (caller must update `ImageView::bindless_guest_addr`
/// and, when `out_active_changed` is true, repatch subscribed materials to `out_active_slot`).
[[nodiscard]] inline bool PromoteTexSlotFromGpuRt(
    uint32_t slot, uint64_t guest_addr, bool is_srgb, uint8_t lookup_priority,
    const BindlessSlotAllocator& alloc, std::vector<BindlessTexSlotMeta>& slot_meta,
    BindlessTextureLookupIndex& tex_lookup, uint32_t& out_active_slot,
    bool& out_active_changed) noexcept {
    out_active_slot = kInvalidBindlessSlot;
    out_active_changed = false;
    if (guest_addr == 0u || !alloc.IsSlotLive(slot) || alloc.IsSlotReserved(slot) ||
        slot >= slot_meta.size()) {
        return false;
    }
    auto& meta = slot_meta[slot];
    if (meta.is_gpu_rt == 0u) {
        return false;
    }
    meta.is_gpu_rt = 0u;
    meta.guest_addr = guest_addr;
    meta.is_srgb = is_srgb ? uint8_t{1u} : uint8_t{0u};
    meta.lookup_eligible = 1u;
    out_active_changed =
        tex_lookup.Insert(guest_addr, is_srgb, slot, lookup_priority, out_active_slot);
    return true;
}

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

    template <typename IsFreePred, typename OnReclaimFn>
    uint32_t ReclaimCompletedIf(IsFreePred&& is_free, OnReclaimFn&& on_reclaimed) {
        return alloc_.ReclaimCompletedIf(std::forward<IsFreePred>(is_free),
                                         std::forward<OnReclaimFn>(on_reclaimed));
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
// Pure CPU Refcounted Material Table (BindlessSlotAllocator + gpu_timeline quarantine)
// ============================================================================

class BindlessMaterialTable {
public:
    BindlessMaterialTable() = default;
    explicit BindlessMaterialTable(uint32_t capacity) {
        Reset(capacity);
    }

    void Reset(uint32_t capacity) {
        const uint32_t cap = std::max(capacity, 2u);
        alloc_.Reset(cap, 1u); // Slot 0 = immutable default fallback material
        entries_.assign(cap, MakeDefaultGpuMaterialEntry());
        ref_counts_.assign(cap, 0u);
        slot_keys_.clear();
        slot_keys_.resize(cap);
        slot_dirty_.assign(cap, 0u);
        dirty_queue_.clear();
        dedup_.clear();
        dedup_hits_ = 0u;
        MarkDirty(kBindlessDefaultMaterialSlot);
    }

    /// Acquires or deduplicates a material by its immutable content key.
    /// Increments refcount on dedup hit; allocates a fresh or reclaimed slot on miss.
    [[nodiscard]] uint32_t Acquire(const BindlessMaterialKey& key, bool& out_newly_allocated) {
        out_newly_allocated = false;
        if (entries_.empty()) {
            Reset(kBindlessMaxMaterialsDefault);
        }
        auto it = dedup_.find(key);
        if (it != dedup_.end()) {
            const uint32_t id = it->second;
            if (alloc_.IsSlotLive(id) && ref_counts_[id] > 0u) {
                ++ref_counts_[id];
                ++dedup_hits_;
                return id;
            }
            // Defense-in-depth: never resurrect a quarantined/free slot from a stale dedup node.
            dedup_.erase(it);
        }
        const uint32_t id = alloc_.Allocate();
        if (id == kInvalidBindlessSlot) {
            return kBindlessDefaultMaterialSlot;
        }
        entries_[id] = key.base_entry;
        ref_counts_[id] = 1u;
        slot_keys_[id] = key;
        dedup_.insert_or_assign(key, id);
        MarkDirty(id);
        out_newly_allocated = true;
        return id;
    }

    /// Releases one reference to `mat_id`. When refcount reaches 0, erases from dedup, resets to
    /// safe default, and quarantines `mat_id` until `retire_tick` completes on GPU.
    /// Returns true ONLY when the final reference dropped to 0 and the slot entered quarantine.
    bool Release(uint32_t mat_id, uint64_t retire_tick) {
        if (mat_id == kBindlessDefaultMaterialSlot || mat_id >= entries_.size()) {
            return false;
        }
        if (ref_counts_[mat_id] == 0u) {
            return false;
        }
        if (ref_counts_[mat_id] > 1u) {
            --ref_counts_[mat_id];
            return false;
        }
        ref_counts_[mat_id] = 0u;
        if (dedup_.erase(slot_keys_[mat_id]) == 0u) {
            // Defense-in-depth: guarantee zero zombie dedup entries pointing at a freed slot.
            for (auto dit = dedup_.begin(); dit != dedup_.end();) {
                if (dit->second == mat_id) {
                    dit = dedup_.erase(dit);
                } else {
                    ++dit;
                }
            }
        }
        slot_keys_[mat_id] = {};
        entries_[mat_id] = MakeDefaultGpuMaterialEntry();
        MarkDirty(mat_id);
        return alloc_.Retire(mat_id, retire_tick);
    }

    void UpdateEntry(uint32_t mat_id, const GpuMaterialEntry& entry) {
        if (mat_id == kBindlessDefaultMaterialSlot || mat_id >= entries_.size() ||
            ref_counts_[mat_id] == 0u) {
            return;
        }
        if (!(entries_[mat_id] == entry)) {
            entries_[mat_id] = entry;
            MarkDirty(mat_id);
        }
    }

    bool PatchTexSlot(uint32_t mat_id, uint32_t tex_idx, uint16_t new_slot) {
        if (mat_id == kBindlessDefaultMaterialSlot || mat_id >= entries_.size() ||
            ref_counts_[mat_id] == 0u || tex_idx >= kMatTexSlotCount) {
            return false;
        }
        if (entries_[mat_id].tex_slots[tex_idx] == new_slot) {
            return false;
        }
        entries_[mat_id].tex_slots[tex_idx] = new_slot;
        MarkDirty(mat_id);
        return true;
    }

    [[nodiscard]] bool HasDirtySlots() const noexcept { return !dirty_queue_.empty(); }
    [[nodiscard]] bool IsDirty(uint32_t mat_id) const noexcept {
        return mat_id < slot_dirty_.size() && slot_dirty_[mat_id] != 0u;
    }

    /// Pops up to `max_entries` dirty slot IDs (sorted ascending for contiguous copy coalescing).
    void PopDirtyBatch(uint32_t max_entries, std::vector<uint32_t>& out_ids) {
        out_ids.clear();
        if (dirty_queue_.empty() || max_entries == 0u) {
            return;
        }
        const size_t n = std::min<size_t>(dirty_queue_.size(), max_entries);
        out_ids.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            const uint32_t id = dirty_queue_.front();
            dirty_queue_.pop_front();
            if (id < slot_dirty_.size()) {
                slot_dirty_[id] = 0u;
            }
            out_ids.push_back(id);
        }
        std::sort(out_ids.begin(), out_ids.end());
    }

    template <typename IsFreePred, typename OnReclaimFn>
    uint32_t ReclaimCompletedIf(IsFreePred&& is_free, OnReclaimFn&& on_reclaimed) {
        return alloc_.ReclaimCompletedIf(std::forward<IsFreePred>(is_free),
                                         std::forward<OnReclaimFn>(on_reclaimed));
    }

    template <typename IsFreePred>
    uint32_t ReclaimCompletedIf(IsFreePred&& is_free) {
        return alloc_.ReclaimCompletedIf(std::forward<IsFreePred>(is_free));
    }

    uint32_t ReclaimCompleted(uint64_t completed_tick) {
        return alloc_.ReclaimCompleted(completed_tick);
    }

    [[nodiscard]] const GpuMaterialEntry& EntryAt(uint32_t mat_id) const noexcept {
        return entries_[mat_id];
    }
    [[nodiscard]] const BindlessMaterialKey& KeyAt(uint32_t mat_id) const noexcept {
        return slot_keys_[mat_id];
    }
    [[nodiscard]] bool IsLive(uint32_t mat_id) const noexcept {
        return mat_id < ref_counts_.size() && ref_counts_[mat_id] > 0u;
    }
    [[nodiscard]] uint32_t RefCountAt(uint32_t mat_id) const noexcept {
        return mat_id < ref_counts_.size() ? ref_counts_[mat_id] : 0u;
    }
    [[nodiscard]] uint8_t SlotStateAt(uint32_t mat_id) const noexcept {
        return alloc_.SlotState(mat_id);
    }
    [[nodiscard]] uint32_t LiveCount() const noexcept {
        return alloc_.LiveCount() + 1u; // +1 for immutable slot 0 default material
    }
    [[nodiscard]] uint32_t Capacity() const noexcept { return alloc_.Capacity(); }
    [[nodiscard]] size_t QuarantinedCount() const noexcept { return alloc_.QuarantinedCount(); }
    [[nodiscard]] uint64_t TotalReclaimed() const noexcept { return alloc_.TotalReclaimed(); }
    [[nodiscard]] uint64_t DedupHits() const noexcept { return dedup_hits_; }

private:
    struct KeyHash {
        size_t operator()(const BindlessMaterialKey& k) const noexcept {
            return static_cast<size_t>(k.Hash());
        }
    };

    void MarkDirty(uint32_t id) {
        if (id < slot_dirty_.size() && slot_dirty_[id] == 0u) {
            slot_dirty_[id] = 1u;
            dirty_queue_.push_back(id);
        }
    }

    BindlessSlotAllocator alloc_;
    std::vector<GpuMaterialEntry> entries_;
    std::vector<uint32_t> ref_counts_;
    std::vector<BindlessMaterialKey> slot_keys_;
    std::vector<uint8_t> slot_dirty_;
    std::deque<uint32_t> dirty_queue_;
    std::unordered_map<BindlessMaterialKey, uint32_t, KeyHash> dedup_;
    uint64_t dedup_hits_{0u};
};

/// Pure CPU 4-slot staging ring scheduler helper (prevents overwriting in-flight vkCmdCopyBuffer).
template <uint32_t kSlots = kBindlessStagingRingSlots>
class BindlessStagingRingTracker {
public:
    void Reset() noexcept {
        ticks_.fill(0u);
        cursor_ = 0u;
    }

    template <typename IsFreePred>
    [[nodiscard]] uint32_t TryAcquire(IsFreePred&& is_free) noexcept {
        for (uint32_t step = 0u; step < kSlots; ++step) {
            const uint32_t idx = (cursor_ + step) % kSlots;
            if (ticks_[idx] == 0u || is_free(ticks_[idx])) {
                cursor_ = (idx + 1u) % kSlots;
                return idx;
            }
        }
        return kInvalidBindlessSlot;
    }

    void MarkSubmitted(uint32_t idx, uint64_t submit_tick) noexcept {
        if (idx < kSlots) {
            ticks_[idx] = submit_tick;
        }
    }

    [[nodiscard]] uint64_t LastTick(uint32_t idx) const noexcept {
        return idx < kSlots ? ticks_[idx] : 0u;
    }

    [[nodiscard]] uint64_t OldestInFlightTick() const noexcept {
        uint64_t oldest = 0u;
        for (uint32_t i = 0u; i < kSlots; ++i) {
            if (ticks_[i] != 0u && (oldest == 0u || ticks_[i] < oldest)) {
                oldest = ticks_[i];
            }
        }
        return oldest;
    }

private:
    std::array<uint64_t, kSlots> ticks_{};
    uint32_t cursor_{0u};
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

    [[nodiscard]] uint64_t MapStaticTotalSubmeshes() const noexcept {
        const uint64_t bone_obj =
            fallback_reasons[static_cast<size_t>(GbufFallbackReason::BoneOrObj)];
        return (total_static_submeshes > bone_obj) ? (total_static_submeshes - bone_obj) : 0u;
    }

    [[nodiscard]] double MapStaticCoveragePercent() const noexcept {
        const uint64_t map_tot = MapStaticTotalSubmeshes();
        return map_tot > 0u
                   ? (100.0 * static_cast<double>(CoveredSubmeshes()) / static_cast<double>(map_tot))
                   : 0.0;
    }
};

/// Pure C++20 deduplicated FIFO queue for self-sufficient Bindless `T#` -> `TextureCache`
/// materialization on CPU 3 (prevents white textures in Module 3 when legacy G-Buffer draws are skipped).
class BindlessPendingMaterializeQueue {
public:
    static constexpr size_t kMaxCachedTSharps = 16384u;
    static constexpr uint8_t kMaxRetries = 32u;

    struct BatchItem {
        BindlessTexLookupKey key{};
        std::array<uint32_t, 8> tsharp{};
        uint8_t retries{0u};
    };

    void Clear() noexcept {
        tsharp_cache_.clear();
        in_queue_.clear();
        queue_.clear();
    }

    /// Caches raw 8-dword GCN `T#` for `(guest_addr, is_srgb)`. Returns true if newly inserted.
    bool CacheTSharp(const BindlessTexLookupKey& key,
                     const std::array<uint32_t, 8>& tsharp) noexcept {
        if (key.guest_addr == 0u) {
            return false;
        }
        auto it = tsharp_cache_.find(key);
        if (it != tsharp_cache_.end()) {
            it->second = tsharp;
            return false;
        }
        if (tsharp_cache_.size() >= kMaxCachedTSharps) {
            // Evict one arbitrary non-queued entry to keep host RAM strictly bounded.
            for (auto ev = tsharp_cache_.begin(); ev != tsharp_cache_.end(); ++ev) {
                if (in_queue_.find(ev->first) == in_queue_.end()) {
                    tsharp_cache_.erase(ev);
                    break;
                }
            }
        }
        tsharp_cache_.emplace(key, tsharp);
        return true;
    }

    /// Enqueues `key` for materialization if not already queued (even if T# arrives slightly later).
    bool Enqueue(const BindlessTexLookupKey& key, uint8_t retries = 0u) noexcept {
        if (key.guest_addr == 0u || retries >= kMaxRetries) {
            return false;
        }
        if (!in_queue_.emplace(key, retries).second) {
            return false;
        }
        queue_.push_back(key);
        return true;
    }

    /// Pops up to `max_items` items that still satisfy `should_materialize(key)` and have a cached T#.
    template <typename Pred>
    void PopBatch(uint32_t max_items, Pred&& should_materialize,
                  std::vector<BatchItem>& out) noexcept {
        out.clear();
        if (max_items == 0u) {
            return;
        }
        out.reserve(std::min<size_t>(max_items, queue_.size()));
        while (!queue_.empty() && out.size() < max_items) {
            const BindlessTexLookupKey key = queue_.front();
            queue_.pop_front();
            auto qit = in_queue_.find(key);
            if (qit == in_queue_.end()) {
                continue;
            }
            const uint8_t retries = qit->second;
            in_queue_.erase(qit);
            if (!should_materialize(key)) {
                continue;
            }
            auto tit = tsharp_cache_.find(key);
            if (tit == tsharp_cache_.end()) {
                continue;
            }
            out.push_back(BatchItem{key, tit->second, retries});
        }
    }

    /// Re-enqueues an item whose guest memory page wasn't mapped yet (capped at `kMaxRetries`).
    bool RequeueForRetry(const BindlessTexLookupKey& key, uint8_t prev_retries) noexcept {
        const uint8_t next = static_cast<uint8_t>(prev_retries + 1u);
        return Enqueue(key, next);
    }

    /// Removes cached `T#` and cancels any pending queue entry when a texture has zero subscribers.
    void EraseKey(const BindlessTexLookupKey& key) noexcept {
        in_queue_.erase(key);
        tsharp_cache_.erase(key);
    }

    /// Removes all cached `T#` and pending queue entries whose `guest_addr` falls in `[addr, addr + size)`.
    /// Used on `DirectTextures::EventKind::RetireRange` so freed GARLIC blocks never resurrect.
    size_t EraseRange(uint64_t addr, uint64_t size) noexcept {
        if (addr == 0u || size == 0u) {
            return 0u;
        }
        const uint64_t end = (UINT64_MAX - addr < size) ? UINT64_MAX : (addr + size);
        size_t erased = 0u;
        for (auto it = tsharp_cache_.begin(); it != tsharp_cache_.end();) {
            if (it->first.guest_addr >= addr && it->first.guest_addr < end) {
                it = tsharp_cache_.erase(it);
                ++erased;
            } else {
                ++it;
            }
        }
        for (auto it = in_queue_.begin(); it != in_queue_.end();) {
            if (it->first.guest_addr >= addr && it->first.guest_addr < end) {
                it = in_queue_.erase(it);
                ++erased;
            } else {
                ++it;
            }
        }
        if (in_queue_.empty()) {
            queue_.clear();
        }
        return erased;
    }

    /// Checks whether a cached raw 8-dword `T#` exists for `key`.
    [[nodiscard]] bool HasCachedTSharp(const BindlessTexLookupKey& key) const noexcept {
        return tsharp_cache_.find(key) != tsharp_cache_.end();
    }

    /// Looks up a cached raw 8-dword `T#` for `key` (used for diagnostics / audit).
    [[nodiscard]] bool TryGetCachedTSharp(const BindlessTexLookupKey& key,
                                          std::array<uint32_t, 8>& out) const noexcept {
        auto it = tsharp_cache_.find(key);
        if (it == tsharp_cache_.end()) {
            return false;
        }
        out = it->second;
        return true;
    }

    [[nodiscard]] bool Empty() const noexcept { return in_queue_.empty(); }
    [[nodiscard]] size_t PendingCount() const noexcept { return in_queue_.size(); }
    [[nodiscard]] size_t CachedTSharpCount() const noexcept { return tsharp_cache_.size(); }

private:
    std::unordered_map<BindlessTexLookupKey, std::array<uint32_t, 8>, BindlessTexLookupKeyHash>
        tsharp_cache_;
    std::unordered_map<BindlessTexLookupKey, uint8_t, BindlessTexLookupKeyHash> in_queue_;
    std::deque<BindlessTexLookupKey> queue_;
};

// ============================================================================
// Pure CPU Reactive Entity DOL1/DOL2 Bindless Slot Tracker (Zero-Lag Evict/Rebind)
// ============================================================================

/// Validates whether a resident Bindless texture slot's Vulkan format + dimensions can legally
/// represent a Bloodborne DOL1/DOL2 lightmap (sealed across all 14 `gi_env_*.tpfbdt` archives:
/// 100% `VK_FORMAT_BC7_UNORM_BLOCK` = 145, plus BC6H HDR = 143/144, HDR float = 97/109/122, or
/// 1x1 engine default `RGBA8`/`BGRA8` = 37/44). Rejects BC1 (131..134), BC2 (135..136),
/// BC3 (137..138), BC4 (139..140), BC5 (141..142), BC7_SRGB (146), and non-1x1 RGBA8/BGRA8 so a
/// recycled VRAM address belonging to a regular albedo/normal texture can never corrupt DOL lighting.
[[nodiscard]] constexpr bool IsValidDolTextureFormat(uint32_t vk_format, uint32_t width,
                                                     uint32_t height) noexcept {
    switch (vk_format) {
    case 145u: // VK_FORMAT_BC7_UNORM_BLOCK (100% of Bloodborne gi_env DOL1/DOL2 lightmaps)
    case 143u: // VK_FORMAT_BC6H_UFLOAT_BLOCK
    case 144u: // VK_FORMAT_BC6H_SFLOAT_BLOCK
    case 97u:  // VK_FORMAT_R16G16B16A16_SFLOAT
    case 109u: // VK_FORMAT_R32G32B32A32_SFLOAT
    case 122u: // VK_FORMAT_B10G11R11_UFLOAT_PACK32
        return true;
    case 37u:  // VK_FORMAT_R8G8B8A8_UNORM (1x1 engine default fallback only)
    case 44u:  // VK_FORMAT_B8G8R8A8_UNORM (1x1 engine default fallback only)
        return width <= 1u && height <= 1u;
    default:
        return false;
    }
}

struct BindlessTexSlotEvent {
    BindlessTexLookupKey key{};
    uint32_t active_slot{kInvalidBindlessSlot};
};

/// Bidirectional reactive DOL1/DOL2 bindless slot subscription tracker for `GpuStaticEntityGbufCold`.
/// Guarantees that whenever a DOL texture view is evicted/reclaimed in `BindlessRegistry`, every
/// subscribed entity immediately resets its `dol1_slot`/`dol2_slot` to `0xFFFFu` (never sampling a
/// reused slot belonging to another texture) and re-enqueues the key for self-healing materialization.
class EntityDolSlotTracker {
public:
    struct EntityDolSub {
        uint32_t entity_slot{0u};
        uint8_t dol_idx{0u}; // 0 = dol1_slot, 1 = dol2_slot
    };

    void Reset(uint32_t max_entities) {
        entity_keys_.assign(max_entities,
                            std::array<BindlessTexLookupKey, 2>{BindlessTexLookupKey{},
                                                                BindlessTexLookupKey{}});
        key_to_subs_.clear();
        pending_entities_.clear();
    }

    template <typename UnsubFn>
    void ClearEntity(uint32_t eslot, UnsubFn&& on_key_unsubscribed) noexcept {
        if (eslot >= entity_keys_.size()) {
            return;
        }
        auto& keys = entity_keys_[eslot];
        for (uint8_t d = 0u; d < 2u; ++d) {
            const BindlessTexLookupKey k = keys[d];
            if (k.guest_addr == 0u) {
                continue;
            }
            keys[d] = BindlessTexLookupKey{};
            auto it = key_to_subs_.find(k);
            if (it != key_to_subs_.end()) {
                auto& subs = it->second;
                for (size_t i = 0; i < subs.size();) {
                    if (subs[i].entity_slot == eslot && subs[i].dol_idx == d) {
                        subs[i] = subs.back();
                        subs.pop_back();
                    } else {
                        ++i;
                    }
                }
                if (subs.empty()) {
                    key_to_subs_.erase(it);
                }
            }
            on_key_unsubscribed(k);
        }
        pending_entities_.erase(eslot);
    }

    template <typename ColdEntry, typename LookupFn, typename SubFn, typename UnsubFn,
              typename EnqueueFn, typename ValidateSlotFn, typename OnAlienEntityFn>
    void SetEntityDolsChecked(uint32_t eslot, uint64_t dol1_va, bool dol1_srgb, uint64_t dol2_va,
                              bool dol2_srgb, ColdEntry& cold, LookupFn&& lookup,
                              SubFn&& on_key_subscribed, UnsubFn&& on_key_unsubscribed,
                              EnqueueFn&& enqueue, ValidateSlotFn&& is_dol_slot_valid,
                              OnAlienEntityFn&& on_alien_entity) {
        if (eslot >= entity_keys_.size()) {
            return;
        }
        ClearEntity(eslot, on_key_unsubscribed);
        const uint64_t vas[2] = {dol1_va, dol2_va};
        const bool srgbs[2] = {dol1_srgb, dol2_srgb};
        cold.dol1_slot = 0xFFFFu;
        cold.dol2_slot = 0xFFFFu;
        bool any_pending = false;
        bool alien_hit = false;
        for (uint8_t d = 0u; d < 2u; ++d) {
            if (vas[d] == 0u) {
                continue;
            }
            const BindlessTexLookupKey k{vas[d], srgbs[d]};
            entity_keys_[eslot][d] = k;
            key_to_subs_[k].push_back(EntityDolSub{eslot, d});
            on_key_subscribed(k);
            const uint32_t s = lookup(k.guest_addr, k.is_srgb);
            if (s != kInvalidBindlessSlot && s <= 0xFFFFu) {
                if (is_dol_slot_valid(s)) {
                    if (d == 0u) {
                        cold.dol1_slot = static_cast<uint16_t>(s);
                    } else {
                        cold.dol2_slot = static_cast<uint16_t>(s);
                    }
                } else {
                    alien_hit = true;
                }
            } else {
                enqueue(k.guest_addr, k.is_srgb);
                any_pending = true;
            }
        }
        if (alien_hit) {
            on_alien_entity(eslot);
        } else if (any_pending) {
            pending_entities_[eslot] = 1u;
        }
    }

    template <typename ColdEntry, typename LookupFn, typename SubFn, typename UnsubFn,
              typename EnqueueFn>
    void SetEntityDols(uint32_t eslot, uint64_t dol1_va, bool dol1_srgb, uint64_t dol2_va,
                       bool dol2_srgb, ColdEntry& cold, LookupFn&& lookup, SubFn&& on_key_subscribed,
                       UnsubFn&& on_key_unsubscribed, EnqueueFn&& enqueue) {
        SetEntityDolsChecked(
            eslot, dol1_va, dol1_srgb, dol2_va, dol2_srgb, cold, std::forward<LookupFn>(lookup),
            std::forward<SubFn>(on_key_subscribed), std::forward<UnsubFn>(on_key_unsubscribed),
            std::forward<EnqueueFn>(enqueue), [](uint32_t) noexcept { return true; },
            [](uint32_t) noexcept {});
    }

    /// Collects all subscribed `entity_slot`s for `key` (used when `NoteGuestTextureRangeRetired`
    /// frees a DOL1/DOL2 VRAM range so affected entities immediately retire on CPU 1).
    void CollectEntitiesForKey(const BindlessTexLookupKey& key,
                               std::vector<uint32_t>& out_eslots) const {
        auto it = key_to_subs_.find(key);
        if (it == key_to_subs_.end()) {
            return;
        }
        for (const auto& sub : it->second) {
            out_eslots.push_back(sub.entity_slot);
        }
    }

    /// Immediately resets `dol1_slot`/`dol2_slot = 0xFFFFu` on every entity subscribed to a
    /// retired DOL `key`, clears them from `pending_entities_`, and appends affected `entity_slot`s
    /// to `out_eslots`.
    template <typename ColdEntry>
    uint32_t ResetRetiredKeySubscribers(const BindlessTexLookupKey& key,
                                        std::vector<ColdEntry>& cpu_cold, uint32_t& dirty_min,
                                        uint32_t& dirty_max, std::vector<uint32_t>& out_eslots,
                                        std::vector<uint32_t>* out_dirty_eslots = nullptr) noexcept {
        auto it = key_to_subs_.find(key);
        if (it == key_to_subs_.end()) {
            return 0u;
        }
        uint32_t reset_cnt = 0u;
        for (const auto& sub : it->second) {
            out_eslots.push_back(sub.entity_slot);
            pending_entities_.erase(sub.entity_slot);
            if (sub.entity_slot >= cpu_cold.size()) {
                continue;
            }
            auto& cold = cpu_cold[sub.entity_slot];
            uint16_t& field = (sub.dol_idx == 0u) ? cold.dol1_slot : cold.dol2_slot;
            if (field != 0xFFFFu) {
                field = 0xFFFFu;
                dirty_min = std::min(dirty_min, sub.entity_slot);
                dirty_max = std::max(dirty_max, sub.entity_slot + 1u);
                if (out_dirty_eslots) {
                    out_dirty_eslots->push_back(sub.entity_slot);
                }
                ++reset_cnt;
            }
        }
        return reset_cnt;
    }

    template <typename ColdEntry, typename EnqueueFn, typename ValidateSlotFn,
              typename OnAlienEntityFn>
    uint32_t ApplyTexSlotChangeChecked(const BindlessTexLookupKey& key, uint32_t active_slot,
                                       std::vector<ColdEntry>& cpu_cold, uint32_t& dirty_min,
                                       uint32_t& dirty_max, EnqueueFn&& enqueue,
                                       ValidateSlotFn&& is_dol_slot_valid,
                                       OnAlienEntityFn&& on_alien_entity,
                                       std::vector<uint32_t>* out_dirty_eslots = nullptr) noexcept {
        auto it = key_to_subs_.find(key);
        if (it == key_to_subs_.end()) {
            return 0u;
        }
        const bool slot_in_range = (active_slot != kInvalidBindlessSlot && active_slot <= 0xFFFFu);
        const bool alien_format = slot_in_range && !is_dol_slot_valid(active_slot);
        const bool valid = slot_in_range && !alien_format;
        const uint16_t dst_slot = valid ? static_cast<uint16_t>(active_slot) : uint16_t{0xFFFFu};
        uint32_t patched = 0u;
        for (const auto& sub : it->second) {
            if (sub.entity_slot >= cpu_cold.size()) {
                continue;
            }
            auto& cold = cpu_cold[sub.entity_slot];
            uint16_t& field = (sub.dol_idx == 0u) ? cold.dol1_slot : cold.dol2_slot;
            if (field != dst_slot) {
                field = dst_slot;
                dirty_min = std::min(dirty_min, sub.entity_slot);
                dirty_max = std::max(dirty_max, sub.entity_slot + 1u);
                if (out_dirty_eslots) {
                    out_dirty_eslots->push_back(sub.entity_slot);
                }
                ++patched;
            }
            if (alien_format) {
                pending_entities_.erase(sub.entity_slot);
                on_alien_entity(sub.entity_slot);
            } else if (!valid) {
                pending_entities_[sub.entity_slot] = 1u;
            } else {
                const auto& ek = entity_keys_[sub.entity_slot];
                const bool p0 = (ek[0].guest_addr != 0u && cold.dol1_slot == 0xFFFFu);
                const bool p1 = (ek[1].guest_addr != 0u && cold.dol2_slot == 0xFFFFu);
                if (!p0 && !p1) {
                    pending_entities_.erase(sub.entity_slot);
                }
            }
        }
        if (!slot_in_range) {
            enqueue(key.guest_addr, key.is_srgb);
        }
        return patched;
    }

    template <typename ColdEntry, typename EnqueueFn>
    uint32_t ApplyTexSlotChange(const BindlessTexLookupKey& key, uint32_t active_slot,
                                std::vector<ColdEntry>& cpu_cold, uint32_t& dirty_min,
                                uint32_t& dirty_max, EnqueueFn&& enqueue) noexcept {
        return ApplyTexSlotChangeChecked(
            key, active_slot, cpu_cold, dirty_min, dirty_max, std::forward<EnqueueFn>(enqueue),
            [](uint32_t) noexcept { return true; }, [](uint32_t) noexcept {});
    }

    template <typename ColdEntry, typename LookupFn, typename ValidateSlotFn,
              typename OnAlienEntityFn>
    uint32_t ResolvePendingChecked(std::vector<ColdEntry>& cpu_cold, uint32_t& dirty_min,
                                   uint32_t& dirty_max, LookupFn&& lookup,
                                   ValidateSlotFn&& is_dol_slot_valid,
                                   OnAlienEntityFn&& on_alien_entity,
                                   std::vector<uint32_t>* out_dirty_eslots = nullptr) noexcept {
        uint32_t patched = 0u;
        for (auto it = pending_entities_.begin(); it != pending_entities_.end();) {
            const uint32_t eslot = it->first;
            if (eslot >= entity_keys_.size() || eslot >= cpu_cold.size()) {
                it = pending_entities_.erase(it);
                continue;
            }
            auto& cold = cpu_cold[eslot];
            const auto& ek = entity_keys_[eslot];
            bool still_pending = false;
            bool alien_hit = false;
            for (uint8_t d = 0u; d < 2u; ++d) {
                if (ek[d].guest_addr == 0u) {
                    continue;
                }
                uint16_t& field = (d == 0u) ? cold.dol1_slot : cold.dol2_slot;
                if (field == 0xFFFFu) {
                    const uint32_t s = lookup(ek[d].guest_addr, ek[d].is_srgb);
                    if (s != kInvalidBindlessSlot && s <= 0xFFFFu) {
                        if (is_dol_slot_valid(s)) {
                            field = static_cast<uint16_t>(s);
                            dirty_min = std::min(dirty_min, eslot);
                            dirty_max = std::max(dirty_max, eslot + 1u);
                            if (out_dirty_eslots) {
                                out_dirty_eslots->push_back(eslot);
                            }
                            ++patched;
                        } else {
                            alien_hit = true;
                        }
                    } else {
                        still_pending = true;
                    }
                }
            }
            if (alien_hit) {
                on_alien_entity(eslot);
                it = pending_entities_.erase(it);
            } else if (!still_pending) {
                it = pending_entities_.erase(it);
            } else {
                ++it;
            }
        }
        return patched;
    }

    template <typename ColdEntry, typename LookupFn>
    uint32_t ResolvePending(std::vector<ColdEntry>& cpu_cold, uint32_t& dirty_min,
                            uint32_t& dirty_max, LookupFn&& lookup) noexcept {
        return ResolvePendingChecked(
            cpu_cold, dirty_min, dirty_max, std::forward<LookupFn>(lookup),
            [](uint32_t) noexcept { return true; }, [](uint32_t) noexcept {});
    }

    [[nodiscard]] size_t PendingEntityCount() const noexcept { return pending_entities_.size(); }
    [[nodiscard]] size_t TrackedKeyCount() const noexcept { return key_to_subs_.size(); }

private:
    std::vector<std::array<BindlessTexLookupKey, 2>> entity_keys_;
    std::unordered_map<BindlessTexLookupKey, std::vector<EntityDolSub>, BindlessTexLookupKeyHash>
        key_to_subs_;
    std::unordered_map<uint32_t, uint8_t> pending_entities_;
};

// ============================================================================
// Lock-Free Generation-Safe Per-Entity Retired Bitset (16,384 entities)
// ============================================================================
// Bridges CPU 3 (`BindlessRegistry` / `StaticMeshRegistry` texture, DOL, VB/IB, and
// duplicate-entity retirements) back to CPU 1 (`dantelion_gx`) with O(1) idle overhead
// (single atomic load), zero mutex contention, and monotonic generation stamping so a
// delayed retirement bit can NEVER clobber a freshly recycled occupant with a newer gen.
struct RetiredEntityBitset {
    static constexpr uint32_t kMaxEntities = 16384u;
    static constexpr uint32_t kWords = kMaxEntities / 64u; // 256 words = 2 KiB

    std::array<std::atomic<uint64_t>, kWords> words{};
    // Monotonic highest retired generation per slot (`0u` = wildcard / unspecified gen).
    std::array<std::atomic<uint32_t>, kMaxEntities> expected_gen{};
    std::atomic<bool> has_any{false};

    void ClearAll() noexcept {
        for (auto& w : words) {
            w.store(0ULL, std::memory_order_relaxed);
        }
        for (auto& g : expected_gen) {
            g.store(0u, std::memory_order_relaxed);
        }
        has_any.store(false, std::memory_order_release);
    }

    void Mark(uint32_t eslot, uint32_t gen = 0u) noexcept {
        if (eslot >= kMaxEntities) {
            return;
        }
        if (gen == 0u) {
            expected_gen[eslot].store(0u, std::memory_order_release);
        } else {
            uint32_t cur = expected_gen[eslot].load(std::memory_order_acquire);
            while (cur < gen &&
                   !expected_gen[eslot].compare_exchange_weak(
                       cur, gen, std::memory_order_acq_rel, std::memory_order_acquire)) {
            }
        }
        const uint32_t word_idx = eslot >> 6u;
        const uint64_t bit = 1ULL << (eslot & 63u);
        words[word_idx].fetch_or(bit, std::memory_order_release);
        has_any.store(true, std::memory_order_release);
    }

    [[nodiscard]] bool HasAny() const noexcept {
        return has_any.load(std::memory_order_acquire);
    }

    /// Generation-safe fast-path check: returns true and clears the bit ONLY if `cur_gen == 0u`
    /// (wildcard) OR `expected_gen[eslot] == 0u` OR `cur_gen <= expected_gen[eslot]`. Never
    /// clears or triggers on a newer generation (`cur_gen > expected_gen[eslot]`).
    [[nodiscard]] bool TestAndClear(uint32_t eslot, uint32_t cur_gen = 0u) noexcept {
        if (eslot >= kMaxEntities || !has_any.load(std::memory_order_acquire)) {
            return false;
        }
        const uint32_t word_idx = eslot >> 6u;
        const uint64_t bit = 1ULL << (eslot & 63u);
        if ((words[word_idx].load(std::memory_order_acquire) & bit) == 0ULL) {
            return false;
        }
        if (cur_gen != 0u) {
            const uint32_t req_gen = expected_gen[eslot].load(std::memory_order_acquire);
            if (req_gen != 0u && cur_gen > req_gen) {
                return false;
            }
        }
        const uint64_t prev = words[word_idx].fetch_and(~bit, std::memory_order_acq_rel);
        return (prev & bit) != 0ULL;
    }

    uint32_t Drain(uint32_t* out_eslots, uint32_t max_count,
                   uint32_t* out_gens = nullptr) noexcept {
        if (!out_eslots || max_count == 0u || !has_any.exchange(false, std::memory_order_acq_rel)) {
            return 0u;
        }
        uint32_t written = 0u;
        bool remaining = false;
        for (uint32_t wi = 0u; wi < kWords; ++wi) {
            uint64_t cur = words[wi].load(std::memory_order_acquire);
            if (cur == 0ULL) {
                continue;
            }
            if (written >= max_count) {
                remaining = true;
                break;
            }
            const uint32_t avail = max_count - written;
            uint64_t take_mask = 0ULL;
            if (avail >= 64u) {
                take_mask = words[wi].exchange(0ULL, std::memory_order_acq_rel);
            } else {
                uint64_t tmp = cur;
                uint32_t cnt = 0u;
                while (tmp != 0ULL && cnt < avail) {
                    const uint64_t lsb = tmp & (~tmp + 1ULL);
                    take_mask |= lsb;
                    tmp ^= lsb;
                    ++cnt;
                }
                if (take_mask != 0ULL) {
                    const uint64_t prev =
                        words[wi].fetch_and(~take_mask, std::memory_order_acq_rel);
                    take_mask &= prev;
                    if ((prev & ~take_mask) != 0ULL) {
                        remaining = true;
                    }
                }
            }
            while (take_mask != 0ULL) {
                const uint32_t bit_idx = static_cast<uint32_t>(__builtin_ctzll(take_mask));
                take_mask &= (take_mask - 1ULL);
                const uint32_t eslot = (wi << 6u) | bit_idx;
                out_eslots[written] = eslot;
                if (out_gens) {
                    out_gens[written] = expected_gen[eslot].load(std::memory_order_acquire);
                }
                ++written;
            }
        }
        if (remaining) {
            has_any.store(true, std::memory_order_release);
        }
        return written;
    }
};

/// Reentrancy-safe state machine for live Bindless immutable-sampler AF updates (Wave 0 hotfix):
///   1. Fast no-op when `syncing_guard == true` (blocks any recursive re-entry) or `desired == active`.
///   2. RAII guard guarantees `syncing_guard` resets on every exit path (including creation failure).
///   3. Strictly enforces ordering: `create_fn` -> `finish_fn` (GPU idle) -> `update_desc_fn` ->
///      `commit_fn` (swap/destroy old samplers strictly post-Finish and post-updateDescriptorSets).
template <typename CreateFn, typename FinishFn, typename UpdateDescFn, typename CommitFn>
inline bool TrySyncBindlessAniso(bool& syncing_guard, float& active_aniso, float desired_aniso,
                                 CreateFn&& create_fn, FinishFn&& finish_fn,
                                 UpdateDescFn&& update_desc_fn, CommitFn&& commit_fn) {
    if (syncing_guard || desired_aniso == active_aniso) {
        return false;
    }
    syncing_guard = true;
    struct ReentrancyGuardReset {
        bool& flag;
        ~ReentrancyGuardReset() noexcept { flag = false; }
    } reset_guard{syncing_guard};

    if (!create_fn(desired_aniso)) {
        return false;
    }
    finish_fn();
    update_desc_fn();
    commit_fn();
    active_aniso = desired_aniso;
    return true;
}

} // namespace Vulkan

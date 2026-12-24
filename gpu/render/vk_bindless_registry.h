// SPDX-License-Identifier: GPL-2.0-or-later
// GPU-Driven Tier 2 (Module 2): Bindless Textures & Materials Registry (`Set 2`).
//
// Owns:
//   - Set 2 `VkDescriptorSetLayout` / `VkDescriptorPool` / `VkDescriptorSet`:
//       * binding 0: `texture2D[]` (UPDATE_AFTER_BIND | PARTIALLY_BOUND, up to 32768 / 8192 low-VRAM)
//       * binding 1: `sampler[]`   (UPDATE_AFTER_BIND | PARTIALLY_BOUND, up to 1024 deduplicated)
//       * binding 2: `GpuMaterialEntry[]` SSBO (128 B each, deduplicated)
//   - 4 immutable 1x1 fallback textures (white, flat normal, black, default rough/spec) + 1 default sampler.
//   - Strict `gpu_timeline` quarantine (`scheduler.IsFree(retire_tick)`) with immediate fallback overwrite
//     on ImageView/Sampler destruction so zero descriptors ever reference a destroyed handle.
//   - Strictly `0 B` VRAM and `0.000 ms` CPU when `BB_GPU_BINDLESS=0` (default) or unsupported GPU.
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "render/bindless_registry_types.h"
#include "textures/image.h"
#include "vulkan/vk_common.h"

namespace VideoCore {
struct Buffer;
} // namespace VideoCore

namespace Vulkan {

class Instance;
class Scheduler;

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
    u32 material_count = 0;
    u32 material_cap = 0;
    u64 material_dedup_hits = 0;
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
    /// Returns its bindless texture slot in `[4 .. max_textures-1]`, or `kInvalidBindlessSlot`.
    [[nodiscard]] static u32 RegisterSampledImageViewGlobal(vk::ImageView view,
                                                            VAddr guest_addr) noexcept;

    /// Immediately overwrites `slot` with fallback slot 0 and quarantines it until `gpu_timeline`
    /// completes. Safe to call during shutdown after `~BindlessRegistry()`.
    static void UnregisterSampledImageViewGlobal(u32 slot, VAddr guest_addr) noexcept;

    /// Registers/deduplicates a live `VkSampler` by its state hash `sampler_key`.
    /// Returns its bindless sampler slot in `[1 .. max_samplers-1]`, or `kInvalidBindlessSlot`.
    [[nodiscard]] static u32 RegisterSamplerGlobal(u64 sampler_key, vk::Sampler sampler) noexcept;

    /// Releases a `VkSampler` reference; if other live `VideoCore::Sampler` objects share `sampler_key`,
    /// seamlessly rebinds the slot to a remaining live handle; otherwise overwrites with fallback slot 0
    /// and quarantines until `gpu_timeline` completes.
    static void UnregisterSamplerGlobal(u64 sampler_key, vk::Sampler sampler) noexcept;

    /// Optional fast lookup for a currently-resident sampled 2D texture slot by guest GPU address.
    [[nodiscard]] u32 LookupTextureSlotByGuestAddr(VAddr guest_addr) const noexcept;

    // ------------------------------------------------------------------------
    // Material Table & G-Buffer Static Coverage Audit
    // ------------------------------------------------------------------------

    [[nodiscard]] u32 InternMaterial(const GpuMaterialEntry& entry) noexcept;
    void NoteGbufSubmeshAudit(GbufPsoBucket bucket, GbufFallbackReason fb_reason) noexcept;
    void NoteGbufFallbackSubmeshes(u32 count, GbufFallbackReason fb_reason) noexcept;

    // ------------------------------------------------------------------------
    // Per-submission maintenance (strictly outside RenderPass on CPU 3)
    // ------------------------------------------------------------------------

    /// Transitions & uploads the 4 1x1 fallback textures on first call, flushes dirty
    /// `GpuMaterialEntry[]` ranges to `material_ssbo_`, reclaims completed quarantine slots via
    /// `scheduler.IsFree(tick)`, and emits periodic `[VkBindlessRegistry][5s]` audit telemetry.
    void ProcessFrameMaintenance();

    [[nodiscard]] bool IsAvailable() const noexcept {
        return supported_ && mode_ != BindlessMode::Off && initialized_;
    }
    [[nodiscard]] BindlessMode Mode() const noexcept { return mode_; }
    [[nodiscard]] vk::DescriptorSetLayout SetLayout() const noexcept { return *set_layout_; }
    [[nodiscard]] vk::DescriptorSet DescriptorSet() const noexcept { return set2_; }
    [[nodiscard]] vk::Buffer MaterialBuffer() const noexcept;

    [[nodiscard]] BindlessRegistrySnapshot SnapshotStats() const noexcept;
    void LogAuditSummary(const char* reason = "periodic") const;

private:
    bool InitVulkanResources();
    void RecordFallbackTextureInit();
    void FlushDirtyMaterials();
    void WriteTextureDescriptorLocked(u32 slot, vk::ImageView view) noexcept;
    void WriteSamplerDescriptorLocked(u32 slot, vk::Sampler sampler) noexcept;

    u32 RegisterSampledImageView(vk::ImageView view, VAddr guest_addr) noexcept;
    void UnregisterSampledImageView(u32 slot, VAddr guest_addr) noexcept;
    u32 RegisterSampler(u64 sampler_key, vk::Sampler sampler) noexcept;
    void UnregisterSampler(u64 sampler_key, vk::Sampler sampler) noexcept;

    const Instance& instance_;
    Scheduler& scheduler_;
    BindlessMode mode_{BindlessMode::Off};
    bool supported_{false};
    bool initialized_{false};
    bool fallback_textures_uploaded_{false};

    u32 max_textures_{0u};
    u32 max_samplers_{0u};
    u32 max_materials_{0u};

    vk::UniqueDescriptorSetLayout set_layout_;
    vk::UniqueDescriptorPool descriptor_pool_;
    vk::DescriptorSet set2_{};

    std::array<VideoCore::HostImage, kBindlessReservedTextureSlots> fallback_images_{};
    std::array<vk::UniqueImageView, kBindlessReservedTextureSlots> fallback_views_{};
    vk::UniqueSampler fallback_sampler_;
    std::unique_ptr<VideoCore::Buffer> fallback_init_staging_;
    u64 fallback_init_tick_{0u};

    std::unique_ptr<VideoCore::Buffer> material_ssbo_;
    std::unique_ptr<VideoCore::Buffer> material_staging_;

    mutable std::mutex mutex_;
    BindlessSlotAllocator tex_alloc_;
    BindlessSamplerTable sampler_table_;
    BindlessMaterialTable material_table_;
    BindlessGbufAuditStats gbuf_audit_;

    // Maps guest texture base VA -> active bindless texture slot (0 extra VRAM).
    std::unordered_map<VAddr, u32> guest_addr_to_tex_slot_;
    // Tracks live VkSampler handles per deduplicated sampler_key to prevent handle UAF when
    // two VideoCore::Sampler instances share a key and the first one is destroyed.
    struct SamplerSlotLiveHandles {
        vk::Sampler bound{};
        std::vector<vk::Sampler> live;
    };
    std::unordered_map<u64, SamplerSlotLiveHandles> sampler_key_handles_;

    std::chrono::steady_clock::time_point last_log_tp_{};

    static inline std::atomic<BindlessRegistry*> s_active_instance_{nullptr};
};

} // namespace Vulkan

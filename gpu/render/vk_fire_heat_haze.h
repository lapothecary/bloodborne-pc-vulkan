// SPDX-License-Identifier: GPL-2.0-or-later
// True 3D depth-tested bonfire/world-fire thermal heat haze anchor tracker.
//
// Extracts exact 0-frame-lag 3D world-space flame positions and extents from Bloodborne's
// warm GXFfx fire draws (`VS=0x4cd21a0f / 0x4dde1a10`, `PS=0xd729c469 / 0x20739372`),
// deduplicates against fires that already emit native `GXFfxdistortionBump` (`VS=0x65dd13b5`,
// `PS=0x0150b093`, e.g. the Hunter's Torch), clusters nearby flame particles into coherent
// thermal columns (handling both large bonfire cores and smaller flickering flame pockets),
// and applies frame-rate-independent temporal smoothing for artifact-free rising air refraction.
#pragma once

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <mutex>
#include <span>
#include <vector>

#include "common/types.h"
#include "gcn/sharps.h"
#include "vulkan/vk_common.h"

namespace VideoCore::DirectBuffers {
class Manager;
}

namespace Vulkan {

class ConstantRing;

struct alignas(16) GpuFireHeatPlume {
    float base_radius[4];    // xyz = world base center, w = plume horizontal half-width (meters)
    float height_params[4];  // x = plume height (meters), y = strength [0..1.5], z = speed_mult, w = seed
};
static_assert(sizeof(GpuFireHeatPlume) == 32);

struct WarmFireLight {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float radius = 0.0f;
};

class FireHeatHazeTracker {
public:
    static constexpr u32 kMaxPlumes = 32u;

    static constexpr u64 kFfxFireVsA = 0x000000004cd21a0fULL;
    static constexpr u64 kFfxFireVsB = 0x000000004dde1a10ULL;
    static constexpr u64 kFfxFirePsFull = 0x00000000d729c469ULL;
    static constexpr u64 kFfxFirePsHalf = 0x0000000020739372ULL;
    static constexpr u64 kVanillaDistortVs = 0x0000000065dd13b5ULL;
    static constexpr u64 kVanillaDistortPs = 0x000000000150b093ULL;

    static FireHeatHazeTracker& Get() noexcept;

    [[nodiscard]] static constexpr bool IsFireFlameDraw(u64 vs_hash, u64 ps_hash) noexcept {
        return (vs_hash == kFfxFireVsA || vs_hash == kFfxFireVsB) &&
               (ps_hash == kFfxFirePsFull || ps_hash == kFfxFirePsHalf);
    }

    [[nodiscard]] static constexpr bool IsVanillaDistortDraw(u64 vs_hash, u64 ps_hash) noexcept {
        return vs_hash == kVanillaDistortVs && ps_hash == kVanillaDistortPs;
    }

    [[nodiscard]] static constexpr bool IsTrackedDraw(u64 vs_hash, u64 ps_hash) noexcept {
        return IsFireFlameDraw(vs_hash, ps_hash) || IsVanillaDistortDraw(vs_hash, ps_hash);
    }

    /// True for genuinely warm orange-amber linear HDR fire PointLights (bonfires, braziers,
    /// torches, fireplaces, sconces), rejecting pale ivory/white item-loot glows and cool lights.
    [[nodiscard]] static inline bool IsWarmFirePointLight(float r, float g, float b,
                                                          float radius) noexcept {
        if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b) ||
            !std::isfinite(radius)) {
            return false;
        }
        if (!(radius > 0.35f) || !(r > 0.05f)) {
            return false;
        }
        const float g_pos = g > 0.0f ? g : 0.0f;
        const float b_pos = b > 0.0f ? b : 0.0f;
        return (r > b_pos * 1.75f) && (r > g_pos * 1.15f);
    }

    /// True for flame particles tinted strongly orange-amber in vertex color (e.g. grayscale fire
    /// flipbooks, Molotovs, Fire Paper), distinguishing them from neutral/ivory non-fire wisps
    /// (such as corpse item loot drops) that require warm PointLight corroboration.
    [[nodiscard]] static inline bool IsStronglyWarmFlameColor(float r, float g, float b) noexcept {
        if (!std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
            return false;
        }
        if (!(r > 0.08f)) {
            return false;
        }
        const float g_pos = g > 0.0f ? g : 0.0f;
        const float b_pos = b > 0.0f ? b : 0.0f;
        return (r > b_pos * 1.65f) && (r > g_pos * 1.15f);
    }

    /// Updates the current frame's active warm fire PointLights captured on CPU 1 so pre-colored
    /// orange bonfire flipbooks with white vertex colors stay active while unlit white/ivory
    /// wisps (e.g. corpse item loot drops) never spawn false thermal heat haze.
    void UpdateWarmFireLights(std::span<const WarmFireLight> lights) noexcept;

    /// True when bonfire 3D heat haze tracking should inspect fire draws (NativePostFX + Fire Heat Haze).
    [[nodiscard]] static bool Active() noexcept;

    /// True on frames scheduled to rescan fire vertex buffers (~60 Hz cadence; skipped frames reuse
    /// temporally smoothed plumes projected with the live camera for 0-frame camera lag).
    [[nodiscard]] bool ShouldInspectThisFrame() const noexcept {
        return scan_this_frame_.load(std::memory_order_relaxed);
    }

    /// Inspects a single fire or vanilla distortion draw call and stages world-space particles.
    /// Thread-safe: callable from both the main recording thread and MT DirectVk worker threads.
    void InspectDraw(u64 vs_hash, u64 ps_hash, u32 num_indices, u32 first_vertex,
                     u32 num_instances, u32 first_instance, bool is_indexed, VAddr index_va,
                     bool index16, bool prim_restart, u32 prim_restart_idx,
                     std::span<const vk::VertexInputAttributeDescription2EXT> attrs,
                     std::span<const vk::VertexInputBindingDescription2EXT> bindings,
                     std::span<const Gcn::Buffer> guest_vbs, ConstantRing* constant_ring,
                     u64 const_ring_vbase, VideoCore::DirectBuffers::Manager* direct_buffers) noexcept;

    /// Consumes staged particles for the current frame, updates temporal smoothing, deduplicates
    /// against vanilla distortion billboards, and writes up to `kMaxPlumes` back-to-front sorted
    /// plumes into `out_plumes`. Returns the number of visible plumes written.
    u32 BuildRenderPlumes(const std::array<float, 12>& view_row,
                          const std::array<float, 4>& proj,
                          std::array<GpuFireHeatPlume, kMaxPlumes>& out_plumes) noexcept;

    /// Clears staged and tracked state (e.g. when Fire Heat Haze is turned Off).
    void Clear() noexcept;

private:
    struct RawParticle {
        float x, y, z;
        float half_w, half_h;
        float energy;
        bool is_large_core;
        bool strongly_warm;
    };

    struct VanillaHazeCenter {
        float x, y, z;
    };

    struct TrackedPlume {
        u32 id = 0;
        std::array<float, 3> base_pos{};
        float radius_xz = 0.4f;
        float height_y = 0.8f;
        float max_size = 0.4f;
        float fade = 0.0f;
        float vanilla_suppress = 1.0f;
        float missing_sec = 0.0f;
        u32 seen_frames = 0;
        bool is_large_core = false;
        bool matched_this_frame = false;
    };

    std::mutex stage_mu_;
    std::vector<RawParticle> stage_particles_;
    std::vector<VanillaHazeCenter> stage_vanilla_;

    std::mutex lights_mu_;
    std::vector<WarmFireLight> warm_lights_;
    bool has_warm_lights_snapshot_ = false;

    std::mutex track_mu_;
    std::vector<TrackedPlume> tracked_;
    u32 next_id_ = 1u;
    u64 last_ns_ = 0u;
    u64 last_frame_ns_ = 0u;
    std::atomic<bool> scan_this_frame_{true};
};

} // namespace Vulkan

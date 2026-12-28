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

    std::mutex track_mu_;
    std::vector<TrackedPlume> tracked_;
    u32 next_id_ = 1u;
    u64 last_ns_ = 0u;
    u64 last_frame_ns_ = 0u;
    std::atomic<bool> scan_this_frame_{true};
};

} // namespace Vulkan

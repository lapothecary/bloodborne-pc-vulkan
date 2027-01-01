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

/// Active BTL / Clustered PointLight or SpotLight captured on CPU 1 for PT-2B Mode 6 debug overlay.
struct ScenePointLight {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    float radius = 1.0f;
    float r = 1.0f;
    float g = 1.0f;
    float b = 1.0f;
    bool is_spot = false;
};

/// Live 3D fire / torch / 2-MRT glowing VFX emitter exported to `VkRtEmissivePool` (PT-2B -> PT-2C).
struct EmissiveFireEmitter {
    float center[3]{0.0f, 0.0f, 0.0f};
    float radius{0.25f};
    float half_height{0.35f};
    float radiance[3]{8.0f, 3.0f, 0.55f};
    u32 kind{1u}; ///< 1 = FirePlume, 2 = Torch, 3 = VfxGlow (2-MRT candles/headstones/magic)
};

class FireHeatHazeTracker {
public:
    static constexpr u32 kMaxPlumes = 32u;

    static constexpr u64 kFfxFireVsA = 0x000000004cd21a0fULL;
    static constexpr u64 kFfxFireVsB = 0x000000004dde1a10ULL;
    static constexpr u64 kFfxQuadVs  = 0x0000000041ae600fULL;
    static constexpr u64 kFfxFirePsFull = 0x00000000d729c469ULL;
    static constexpr u64 kFfxFirePsHalf = 0x0000000020739372ULL;
    static constexpr u64 kFfxEmissiveQuadPs = 0x00000000898dabb3ULL; // 2-MRT bloom VFX (candles/headstones/lanterns)
    static constexpr u64 kFfxEmissiveTessPs = 0x0000000044a82ffbULL; // 2-MRT bloom tessellated VFX (wisps/magic)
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

    [[nodiscard]] static constexpr bool IsEmissiveVfxQuadDraw(u64 vs_hash, u64 ps_hash) noexcept {
        return vs_hash == kFfxQuadVs &&
               (ps_hash == kFfxEmissiveQuadPs || ps_hash == kFfxFirePsFull ||
                ps_hash == kFfxFirePsHalf);
    }

    [[nodiscard]] static constexpr bool IsEmissiveVfxTessDraw(u64 vs_hash, u64 ps_hash) noexcept {
        return (vs_hash == kFfxFireVsA || vs_hash == kFfxFireVsB) &&
               ps_hash == kFfxEmissiveTessPs;
    }

    [[nodiscard]] static constexpr bool IsTrackedDraw(u64 vs_hash, u64 ps_hash) noexcept {
        return IsFireFlameDraw(vs_hash, ps_hash) || IsVanillaDistortDraw(vs_hash, ps_hash) ||
               IsEmissiveVfxQuadDraw(vs_hash, ps_hash) || IsEmissiveVfxTessDraw(vs_hash, ps_hash);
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

    /// Updates all active non-muted local BTL PointLights & SpotLights captured on CPU 1 when
    /// `RtEmissiveActive()` is true (used strictly by PT-2B Mode 6 visualizer).
    void UpdateScenePointLights(std::span<const ScenePointLight> lights) noexcept;

    /// Copies active BTL PointLights & SpotLights within `max_dist_m` of `cam_eye`.
    u32 SnapshotScenePointLights(const float (&cam_eye)[3], float max_dist_m,
                                 std::vector<ScenePointLight>& out, u32 max_count) noexcept;

    /// True when bonfire 3D fire tracking should inspect fire draws (either visual Fire Heat Haze
    /// OR `VkRtEmissivePool` PT-2B emitter extraction is active).
    [[nodiscard]] static bool Active() noexcept;

    /// Enables or disables 3D fire/torch tracking for `VkRtEmissivePool` independently of visual
    /// `Fire Heat Haze` distortion (0 extra heat-haze GPU pass when Fire Heat Haze is Off).
    static void SetRtEmissiveActive(bool active) noexcept;
    [[nodiscard]] static bool RtEmissiveActive() noexcept;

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

    /// Updates the current camera frustum & world eye position so stationary candles and
    /// bonfires stay 100% lit 360-degrees when Bloodborne's CPU frustum culler drops off-screen
    /// VFX draw calls, while clearing cleanly on map warps / teleports (> 28 m jump).
    void UpdateCameraFrustum(const std::array<float, 12>& view_row,
                             const std::array<float, 4>& proj,
                             const float (&cam_eye)[3]) noexcept;

    /// Exports temporally smoothed 3D fire plumes and live torches within `max_dist_m` of
    /// `cam_eye` (360-degree omnidirectional, zero frustum culling) for `VkRtEmissivePool`.
    u32 SnapshotEmissiveLights(const float (&cam_eye)[3], float max_dist_m,
                               std::vector<EmissiveFireEmitter>& out, u32 max_count) noexcept;

    /// Clears staged and tracked state (e.g. when both Fire Heat Haze and RT Emissive Pool are Off).
    void Clear() noexcept;

private:
    void UpdateTrackingLocked() noexcept;
    [[nodiscard]] bool IsClearlyInFrontAndCloseLocked(float x, float y, float z) const noexcept;
    [[nodiscard]] float DistSqToCamLocked(float x, float y, float z) const noexcept;

    struct RawParticle {
        float x, y, z;
        float half_w, half_h;
        float energy;
        float col_r, col_g, col_b;
        bool is_large_core;
        bool strongly_warm;
    };

    struct VanillaHazeCenter {
        float x, y, z;
    };

    struct TrackedPlume {
        u32 id = 0;
        std::array<float, 3> base_pos{};
        std::array<float, 3> anchor_pos{};
        float radius_xz = 0.4f;
        float height_y = 0.8f;
        float max_size = 0.4f;
        float fade = 0.0f;
        float vanilla_suppress = 1.0f;
        float missing_sec = 0.0f;
        float stationary_sec = 0.0f;
        float color_rgb[3]{1.0f, 0.38f, 0.07f};
        float energy = 1.0f;
        u32 seen_frames = 0;
        bool is_large_core = false;
        bool is_stationary = false;
        bool matched_this_frame = false;
    };

    struct TrackedTorch {
        std::array<float, 3> pos{};
        float fade = 1.0f;
        float missing_sec = 0.0f;
        bool matched_this_frame = false;
    };

    struct RawVfxGlow {
        float x, y, z;
        float radius;
        float r, g, b;
        float energy;
    };

    struct TrackedVfxGlow {
        std::array<float, 3> pos{};
        std::array<float, 3> anchor_pos{};
        float radius = 0.12f;
        float half_h = 0.10f;
        float color_rgb[3]{1.0f, 0.72f, 0.35f};
        float energy = 1.0f;
        float fade = 0.0f;
        float missing_sec = 0.0f;
        float stationary_sec = 0.0f;
        u32 seen_frames = 0;
        bool is_stationary = false;
        bool matched_this_frame = false;
    };

    std::mutex stage_mu_;
    std::vector<RawParticle> stage_particles_;
    std::vector<VanillaHazeCenter> stage_vanilla_;
    std::vector<RawVfxGlow> stage_vfx_glow_;

    std::mutex lights_mu_;
    std::vector<WarmFireLight> warm_lights_;
    std::vector<ScenePointLight> scene_point_lights_;
    bool has_warm_lights_snapshot_ = false;

    std::mutex track_mu_;
    std::vector<TrackedPlume> tracked_;
    std::vector<TrackedTorch> tracked_torches_;
    std::vector<TrackedVfxGlow> tracked_vfx_glows_;
    std::array<float, 12> last_cam_view_{};
    std::array<float, 4> last_cam_proj_{};
    std::array<float, 3> last_cam_eye_{};
    bool has_cam_frustum_ = false;
    u32 next_id_ = 1u;
    u64 last_ns_ = 0u;
    u64 last_frame_ns_ = 0u;
    std::atomic<bool> scan_this_frame_{true};
    static std::atomic<bool> s_rt_emissive_active_;
};

} // namespace Vulkan

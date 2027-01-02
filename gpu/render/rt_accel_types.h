// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 2 (v1.3.9-beta): Vulkan Hardware Ray Tracing Acceleration Structure Contracts &
// Pure CPU Helpers (zero Vulkan headers — 100% standalone unit-testable).
//
// Shared across:
//   - `VkRtAccelManager` (`vk_rt_accel.{h,cpp}`): Static BLAS + Async Compaction, Dynamic Skinned
//     BLAS + Refit, Per-Frame 360-degree TLAS, and RT BVH Debug View.
//   - `rt_common.glsl` & `rt_bvh_debug.comp` (and Stage 3A-3D RT Shadows / Reflections / RTAO / GI).
//   - F9 Telemetry HUD (`bb_overlay_telemetry_hud.cpp`) & Developer Debug UI.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <utility>
#include <vector>

#include "common/types.h"

namespace Vulkan {

inline constexpr u32 kRtFramesInFlight = 4u;
inline constexpr u32 kMaxRtTlasInstances = 32768u;
inline constexpr u32 kRtStaticBuildBudgetPerFrame = 64u;
inline constexpr u32 kRtStaticBuildTriBudgetPerFrame = 262144u;
inline constexpr u32 kRtCompactBatchMax = 64u;
inline constexpr float kRtTlasRadiusMeters = 192.0f;
inline constexpr u32 kRtDynamicBlasRetireFrames = 30u;
inline constexpr float kRtDefaultShadowTerminatorAlpha = 0.5f;

/// Parses `BB_HW_RT` kill-switch env var: returns `false` iff explicitly `"0"` (forces non-RT
/// fallback path even on RTX/RDNA2+ hardware).
[[nodiscard]] inline bool ParseHwRtEnabledEnv(const char* raw) noexcept {
    if (!raw || raw[0] == '\0') {
        return true;
    }
    return !(raw[0] == '0' && raw[1] == '\0');
}

/// RT BVH Debug View modes exposed strictly in `Insert -> Developer Debug` (`0.00 ms` when Off).
enum class RtBvhDebugMode : u32 {
    Off = 0u,
    WorldNormals = 1u,
    BindlessAlbedo = 2u,
    AlphaCutoutMasks = 3u,
    RearMirror360 = 4u,
    SmoothNormalTerminator = 5u,
    EmissiveLights = 6u,
    RadianceHashGrid = 7u,
    Count = 8u,
};

/// 8-bit Vulkan `VkAccelerationStructureInstanceKHR::mask` categories.
namespace RtInstanceMask {
inline constexpr u8 StaticOpaque = 0x01u;
inline constexpr u8 StaticCutout = 0x02u;
inline constexpr u8 Skinned      = 0x04u;
inline constexpr u8 DynamicProp  = 0x08u;
inline constexpr u8 Player       = 0x10u; ///< Local PlayerIns body + cloth + equipped weapons (#33)
inline constexpr u8 All          = 0x1Fu;
} // namespace RtInstanceMask

/// Source geometry classification recorded in `RtInstanceMeta::source_kind`.
enum class RtSourceKind : u16 {
    StaticMap = 0u,
    RigidObj = 1u,
    Skinned = 2u,
    DynamicProp = 3u,
};

/// Bit flags in `RtInstanceMeta::flags` (1:1 with `rt_common.glsl`).
inline constexpr u32 kRtMetaFlagIndexU32        = 1u << 0;
inline constexpr u32 kRtMetaFlagSkinned         = 1u << 1;
inline constexpr u32 kRtMetaFlagCutout          = 1u << 2;
inline constexpr u32 kRtMetaFlagCullNone        = 1u << 3;
inline constexpr u32 kRtMetaFlagHasSmoothNormal = 1u << 4;
inline constexpr u32 kRtMetaFlagHasUv           = 1u << 5;
inline constexpr u32 kRtMetaFlagUvPair          = 1u << 6; ///< DXGI 14 (`S16x4`) vs DXGI 38 (`S16x2`)
inline constexpr u32 kRtMetaFlagUvStream1       = 1u << 7; ///< Skinned/Static UV resides in `vb2_bda`
inline constexpr u32 kRtMetaFlagEmissive        = 1u << 8; ///< PT-2B: Emissive map/prop mesh (`g_EmissiveTexture` in slot 10)

/// 64-byte 16-byte-aligned per-TLAS-instance metadata descriptor indexed by
/// `rayQueryGetIntersectionInstanceCustomIndexEXT(rq, committed)` (1:1 with `rt_common.glsl`).
struct alignas(16) RtInstanceMeta {
    u64 vb_bda{0u};         ///< +0x00: Static VB BDA (or Skinned `curr_skinned_vb` + vtx_off * 32)
    u64 ib_bda{0u};         ///< +0x08: Index buffer BDA (already offset to `first_index`)
    u64 vb2_bda{0u};        ///< +0x10: Optional 2nd VB stream (for Skinned: source VB holding UV0)
    u32 index_offset{0u};   ///< +0x18: Additional index offset inside `ib_bda` (0 when pre-folded)
    s32 vertex_offset{0};   ///< +0x1c: Additional base vertex offset (0 when pre-folded)
    u16 vb_stride{0u};      ///< +0x20: Primary VB byte stride (32 for `GpuSkinnedVertex`)
    u16 vb2_stride{0u};     ///< +0x22: Secondary VB byte stride (UV source stride for Skinned)
    u16 normal_offset{0u};  ///< +0x24: Normal byte offset inside primary VB (16 for Skinned)
    u16 uv0_offset{0u};     ///< +0x26: UV0 byte offset inside primary VB (or `vb2_bda` if `UvStream1`)
    u8 normal_fmt{0u};      ///< +0x28: 30 = `R8G8B8A8_UINT` `(u8-127)/127`, 255 = Skinned `snorm16x2`
    u8 uv_fmt{0u};          ///< +0x29: 14 = `S16x4`, 38 = `S16x2` (both `* 1/2048`)
    u16 source_kind{0u};    ///< +0x2a: `RtSourceKind`
    u32 material_id{0u};    ///< +0x2c: `BindlessRegistry` Set 2 `GpuMaterialEntry` index (0 = fallback)
    u32 flags{0u};          ///< +0x30: `kRtMetaFlag*` bitmask
    u32 max_vertex{0u};     ///< +0x34: Highest valid vertex index (`vertex_count - 1`) for safe BDA clamping
    u32 mask_and_alpha{0u}; ///< +0x38: [7:0]=RtInstanceMask, [16:31]=inst_alpha unorm16 (65535 = 1.0)
    u32 reserved{0u};       ///< +0x3c: Reserved / padding to 64 B
};
static_assert(sizeof(RtInstanceMeta) == 64u, "RtInstanceMeta must be exactly 64 bytes");
static_assert(alignof(RtInstanceMeta) == 16u, "RtInstanceMeta must be 16-byte aligned");
static_assert(offsetof(RtInstanceMeta, vb_bda) == 0x00u);
static_assert(offsetof(RtInstanceMeta, ib_bda) == 0x08u);
static_assert(offsetof(RtInstanceMeta, vb2_bda) == 0x10u);
static_assert(offsetof(RtInstanceMeta, index_offset) == 0x18u);
static_assert(offsetof(RtInstanceMeta, vertex_offset) == 0x1cu);
static_assert(offsetof(RtInstanceMeta, vb_stride) == 0x20u);
static_assert(offsetof(RtInstanceMeta, vb2_stride) == 0x22u);
static_assert(offsetof(RtInstanceMeta, normal_offset) == 0x24u);
static_assert(offsetof(RtInstanceMeta, uv0_offset) == 0x26u);
static_assert(offsetof(RtInstanceMeta, normal_fmt) == 0x28u);
static_assert(offsetof(RtInstanceMeta, uv_fmt) == 0x29u);
static_assert(offsetof(RtInstanceMeta, source_kind) == 0x2au);
static_assert(offsetof(RtInstanceMeta, material_id) == 0x2cu);
static_assert(offsetof(RtInstanceMeta, flags) == 0x30u);
static_assert(offsetof(RtInstanceMeta, max_vertex) == 0x34u);
static_assert(offsetof(RtInstanceMeta, mask_and_alpha) == 0x38u);
static_assert(offsetof(RtInstanceMeta, reserved) == 0x3cu);

[[nodiscard]] constexpr u32 PackRtMaskAndAlpha(u8 mask_bits, float inst_alpha) noexcept {
    const float clamped = (inst_alpha < 0.0f) ? 0.0f : ((inst_alpha > 1.0f) ? 1.0f : inst_alpha);
    const u32 a16 = static_cast<u32>(clamped * 65535.0f + 0.5f) & 0xFFFFu;
    return static_cast<u32>(mask_bits) | (a16 << 16u);
}

/// 112-byte UBO for `rt_bvh_debug.comp` (std140, Set 0 binding 3).
struct alignas(16) RtDebugUbo {
    float inv_view_row0[4]{1.0f, 0.0f, 0.0f, 0.0f}; ///< +0x00: View->World row 0 (X + camPos.x)
    float inv_view_row1[4]{0.0f, 1.0f, 0.0f, 0.0f}; ///< +0x10: View->World row 1 (Y + camPos.y)
    float inv_view_row2[4]{0.0f, 0.0f, 1.0f, 0.0f}; ///< +0x20: View->World row 2 (Z + camPos.z)
    float proj[4]{1.0f, -1.0f, 1.0f, 0.0f};         ///< +0x30: `SsrCameraSnapshot::proj` (xscale, yscale, zscale, zoff)
    u32 width{0u};                                  ///< +0x40
    u32 height{0u};                                 ///< +0x44
    u32 debug_mode{0u};                             ///< +0x48: `RtBvhDebugMode`
    u32 flags{0u};                                  ///< +0x4c: bit 0 = has_bindless, bit 1 = z_neg_fwd
    float max_dist{256.0f};                         ///< +0x50
    float terminator_alpha{kRtDefaultShadowTerminatorAlpha}; ///< +0x54
    float pad0{0.0f};                               ///< +0x58
    float pad1{0.0f};                               ///< +0x5c
    float moon_dir[4]{0.0f, 1.0f, 0.0f, 0.0f};      ///< +0x60: xyz = unit dir TOWARD Moon/Sun, w = 0(off)/1(vanilla)/2(aligned)
};
static_assert(sizeof(RtDebugUbo) == 112u, "RtDebugUbo must be exactly 112 bytes");
static_assert(offsetof(RtDebugUbo, proj) == 0x30u);
static_assert(offsetof(RtDebugUbo, width) == 0x40u);
static_assert(offsetof(RtDebugUbo, max_dist) == 0x50u);
static_assert(offsetof(RtDebugUbo, moon_dir) == 0x60u);

/// 80-byte push constants for `rt_omm_bake.comp` (GPU compute Opacity Micromap 4-state baker).
struct alignas(8) RtOmmBakePush {
    u64 vb_bda{0u};            ///< +0x00
    u64 ib_bda{0u};            ///< +0x08
    u64 vb2_bda{0u};           ///< +0x10
    u64 out_raw_bda{0u};       ///< +0x18: 256B-aligned output raw 2-bit OMM states
    u64 out_tri_bda{0u};       ///< +0x20: 256B-aligned output `VkMicromapTriangleEXT[]`
    u32 prim_count{0u};        ///< +0x28
    s32 vertex_offset{0};      ///< +0x2c
    u32 vb_strides_packed{0u}; ///< +0x30: low16 = vb_stride, high16 = vb2_stride
    u32 nrm_uv0_off{0u};       ///< +0x34: high16 = uv0_offset
    u32 material_id{0u};       ///< +0x38: Bindless Set 2 `GpuMaterialEntry` index
    u32 flags{0u};             ///< +0x3c: `kRtMetaFlag*`
    u32 max_vertex{0u};        ///< +0x40
    u32 subdiv_level{2u};      ///< +0x44: 2 (16 micro-tris = 1 u32/tri) or 3 (64 = 4 u32/tri)
    u32 index_offset{0u};      ///< +0x48
    u32 pad0{0u};              ///< +0x4c
};
static_assert(sizeof(RtOmmBakePush) == 80u, "RtOmmBakePush must be exactly 80 bytes");
static_assert(offsetof(RtOmmBakePush, out_raw_bda) == 0x18u);
static_assert(offsetof(RtOmmBakePush, prim_count) == 0x28u);
static_assert(offsetof(RtOmmBakePush, subdiv_level) == 0x44u);

/// Chooses the deterministic 4-state OMM subdivision level (`L=3` for `<= 4096` tris, `L=2` for
/// larger cutout meshes, clamped to device `maxOpacity4StateSubdivisionLevel`).
[[nodiscard]] constexpr u32 SelectRtOmmSubdivLevel(u32 prim_cnt, u32 max_4state_subdiv) noexcept {
    if (prim_cnt == 0u || max_4state_subdiv < 2u) {
        return 0u;
    }
    const u32 want = (prim_cnt <= 4096u) ? 3u : 2u;
    return (want < max_4state_subdiv) ? want : max_4state_subdiv;
}

/// Live telemetry snapshot published for F9 HUD and Insert -> Developer Debug.
struct RtStatsSnapshot {
    bool hw_supported{false};
    bool disabled_by_env{false};
    bool omm_supported{false};
    bool omm_disabled_by_env{false};
    bool active{false};
    u32 debug_mode{0u};

    // Static BLAS cache stats
    u32 static_blas_total{0u};
    u32 static_blas_compacted{0u};
    u32 static_blas_pending_build{0u};
    u32 static_blas_pending_compact{0u};
    u32 static_blas_built_this_frame{0u};
    u32 static_omm_total{0u};
    u32 static_cutout_total{0u};
    u32 static_omm_baked_this_frame{0u};

    // Dynamic Skinned BLAS pool stats
    u32 dynamic_blas_active{0u};
    u32 dynamic_blas_built_this_frame{0u};
    u32 dynamic_blas_refit_this_frame{0u};

    // Per-frame TLAS instance breakdown by RtInstanceMask
    u32 tlas_total{0u};
    u32 tlas_static_opaque{0u};
    u32 tlas_static_cutout{0u};
    u32 tlas_skinned{0u};
    u32 tlas_dynamic_prop{0u};
    u32 deferred_deletions_pending{0u};

    // Exact live VRAM footprint (strictly 0 when Off / released)
    u64 vram_static_blas_bytes{0u};
    u64 vram_dynamic_blas_bytes{0u};
    u64 vram_tlas_bytes{0u};
    u64 vram_scratch_bytes{0u};
    u64 vram_meta_inst_bytes{0u};
    u64 vram_debug_target_bytes{0u};
    u64 vram_omm_bytes{0u};

    // GPU/CPU timings (ms)
    float ms_static_build{0.0f};
    float ms_dynamic_refit{0.0f};
    float ms_tlas_build{0.0f};
    float ms_debug_view{0.0f};

    [[nodiscard]] u64 TotalVramBytes() const noexcept {
        return vram_static_blas_bytes + vram_dynamic_blas_bytes + vram_tlas_bytes +
               vram_scratch_bytes + vram_meta_inst_bytes + vram_debug_target_bytes +
               vram_omm_bytes;
    }

    [[nodiscard]] float TotalMs() const noexcept {
        return ms_static_build + ms_dynamic_refit + ms_tlas_build + ms_debug_view;
    }
};

/// Strict single-LOD selector for TLAS entity emission: given a 3-bit mask of present live LODs
/// (`bit 0 = LOD 0`, `bit 1 = LOD 1`, `bit 2 = LOD 2`), picks strictly ONE LOD preferring highest
/// detail (`LOD 0 -> LOD 1 -> LOD 2`). Never returns multiple LODs for the same entity.
[[nodiscard]] constexpr u8 SelectRtExclusiveLod(u8 present_lod_mask) noexcept {
    if ((present_lod_mask & 1u) != 0u) return 0u;
    if ((present_lod_mask & 2u) != 0u) return 1u;
    if ((present_lod_mask & 4u) != 0u) return 2u;
    return 0xFFu;
}

/// Pure CPU `gpu_timeline`-gated deferred deletion queue for BLAS / TLAS / scratch buffers.
/// Guarantees zero UAF and zero `vkDeviceWaitIdle` during live gameplay, warps, and compaction.
template <typename Resource>
class RtDeferredDeletionQueue {
public:
    struct Entry {
        u64 retire_tick{0u};
        Resource resource{};
    };

    void Enqueue(u64 retire_tick, Resource resource) {
        queue_.push_back(Entry{retire_tick, std::move(resource)});
    }

    /// Destroys every queued resource whose `retire_tick` is reported free by `is_free(tick)`.
    /// Returns the number of destroyed entries.
    template <typename IsFreeFn, typename DestroyFn>
    u32 Drain(IsFreeFn&& is_free, DestroyFn&& destroy_fn) {
        u32 destroyed = 0u;
        // Entries are generally FIFO by tick, but handle arbitrary ordering safely without stalls.
        std::size_t write_idx = 0u;
        const std::size_t n = queue_.size();
        for (std::size_t i = 0u; i < n; ++i) {
            if (is_free(queue_[i].retire_tick)) {
                destroy_fn(queue_[i].resource);
                ++destroyed;
            } else {
                if (write_idx != i) {
                    queue_[write_idx] = std::move(queue_[i]);
                }
                ++write_idx;
            }
        }
        queue_.resize(write_idx);
        return destroyed;
    }

    /// Force-drains all remaining entries (call strictly after `scheduler.Finish()` on shutdown).
    template <typename DestroyFn>
    u32 DrainAll(DestroyFn&& destroy_fn) {
        const u32 count = static_cast<u32>(queue_.size());
        for (auto& e : queue_) {
            destroy_fn(e.resource);
        }
        queue_.clear();
        return count;
    }

    [[nodiscard]] std::size_t Size() const noexcept { return queue_.size(); }
    [[nodiscard]] bool Empty() const noexcept { return queue_.empty(); }

private:
    std::vector<Entry> queue_;
};

/// Pure CPU 1:1 reference of Estevez / Chiang / Kulla (2019) Shadow Terminator Geometry Offset
/// ("Hacking the Shadow Terminator", Ray Tracing Gems II Ch. 4 — Blender/Disney/Unreal standard).
///
/// Given a hit point `P = w*p0 + u*p1 + v*p2` on a flat triangle with unit smooth vertex normals
/// `n0, n1, n2`, projects `P` outward onto each vertex tangent plane (clamped `>= 0` so concave
/// valleys never sink inward) and barycentrically blends the offset scaled by `alpha` (`0.5`
/// matches a circular/spherical arc to second order).
///
/// Exact invariants verified in unit tests:
///   - Flat triangle (`n0 == n1 == n2 == Ng`): returns `(0, 0, 0)`.
///   - Any triangle vertex (`(w,u,v) = (1,0,0)` etc.): returns `(0, 0, 0)` ($C^0$ edge continuity).
///   - Convex curved surface: pushes outward toward the smooth limit surface (`length > 0`).
///   - Concave valley: clamped to `(0, 0, 0)`.
[[nodiscard]] inline std::array<float, 3> ComputeShadowTerminatorOffsetCpu(
    const std::array<float, 3>& p0, const std::array<float, 3>& p1, const std::array<float, 3>& p2,
    const std::array<float, 3>& n0, const std::array<float, 3>& n1, const std::array<float, 3>& n2,
    float bary_u, float bary_v, float alpha = kRtDefaultShadowTerminatorAlpha) noexcept {
    const float w = 1.0f - bary_u - bary_v;
    const float px = w * p0[0] + bary_u * p1[0] + bary_v * p2[0];
    const float py = w * p0[1] + bary_u * p1[1] + bary_v * p2[1];
    const float pz = w * p0[2] + bary_u * p1[2] + bary_v * p2[2];

    auto proj = [&](const std::array<float, 3>& pi, const std::array<float, 3>& ni,
                    float weight) noexcept -> std::array<float, 3> {
        const float dx = pi[0] - px;
        const float dy = pi[1] - py;
        const float dz = pi[2] - pz;
        const float d = dx * ni[0] + dy * ni[1] + dz * ni[2];
        if (d <= 0.0f) {
            return {0.0f, 0.0f, 0.0f};
        }
        const float s = weight * d;
        return {s * ni[0], s * ni[1], s * ni[2]};
    };

    const auto o0 = proj(p0, n0, w);
    const auto o1 = proj(p1, n1, bary_u);
    const auto o2 = proj(p2, n2, bary_v);
    const float a = std::clamp(alpha, 0.0f, 1.0f);
    return {
        a * (o0[0] + o1[0] + o2[0]),
        a * (o0[1] + o1[1] + o2[1]),
        a * (o0[2] + o1[2] + o2[2]),
    };
}

} // namespace Vulkan

// SPDX-License-Identifier: GPL-2.0-or-later
// Unified GPU-Driven Static Mesh Registry data contract & pure CPU allocator/state helpers.
//
// Shared foundation engineered simultaneously for:
//   - GPU-Driven Tier 1: Batched Shadow Culling (`shadow_cull.comp`) + `vkCmdDrawIndexedIndirectCount`
//                        across Local Shadows (Default & Enhanced) and 4-Cascade CSM.
//   - GPU-Driven Tier 2: Static G-Buffer Bindless (`Set 2`) + PSO-Bucketed MDI + GPU Hi-Z Culling.
//   - Stage 2 Hardware RT: Persistent Static World BLAS (`VK_KHR_acceleration_structure`) + TLAS.
//
// Design invariants:
//   1. Hot/Cold SoA split by `mesh_id`: `GpuStaticMeshHot` (64 B) holds culling/Tier-1 fields;
//      `GpuStaticMeshCold` (64 B) holds compressed normal/tangent/UV/2nd-VB/Tier-2/RT-BLAS fields.
//   2. Batched `GpuShadowCullView` (`CullView[N]`) + `kShadowMdiFramesInFlight` ring buffers.
//   3. Per-entity `EntityLiveState` guarantees strict single-LOD exclusivity (0 simultaneous LODs)
//      and 0-frame deactivation of broken/moving rigid `<Obj` entities.
//   4. `IndexArenaAllocator` enforces strict `gpu_timeline` deferred reclamation (0 in-flight UAF).
//   5. Zero Vulkan/heavy headers so pure logic is 100% standalone unit-testable.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Vulkan {

inline constexpr uint32_t kMaxCullViewsPerBatch = 12u; // Up to 2 full cubemaps (12 faces) or all 4 CSM cascades per dispatch
inline constexpr uint32_t kNumShadowMdiBuckets = 5u;   // 0=u16_CullBack_Far, 1=u16_CullNone, 2=u32_CullBack, 3=u32_CullNone, 4=u16_CullBack_Near (Local Early-Z)
inline constexpr uint32_t kGbufMdiCullRingSlots = 8u;  // Main-scene G-Buffer single-view cull/indirect ring (lazy 0 B when BB_GPU_GBUF_MDI=0)
inline constexpr uint32_t kNumGbufMdiOpaqueBands = 6u; // Wave 5: 6 logarithmic Front-to-Back bands (<10, 10..18, 18..30, 30..50, 50..90, >=90 m)
inline constexpr uint32_t kNumGbufMdiBuckets = 46u;    // 0..5=u16 Band5 Far (>=90m), 6..7=u16 Cutout, 8..15=u32, 16..21=Band0 (<10m), 22..27=Band1, 28..33=Band2, 34..39=Band3, 40..45=Band4
inline constexpr float kGbufMdiBand0MaxDistSq = 100.0f;  // 10.0 m squared
inline constexpr float kGbufMdiBand1MaxDistSq = 324.0f;  // 18.0 m squared
inline constexpr float kGbufMdiBand2MaxDistSq = 900.0f;  // 30.0 m squared
inline constexpr float kGbufMdiBand3MaxDistSq = 2500.0f; // 50.0 m squared
inline constexpr float kGbufMdiBand4MaxDistSq = 8100.0f; // 90.0 m squared
inline constexpr float kGbufMdiEarlyZNearDistSq = 256.0f; // Legacy compatibility sentinel (> 0 enables banded Early-Z)
inline constexpr uint32_t kShadowMdiFramesInFlight = 4u; // Staging upload ring depth
inline constexpr uint32_t kShadowMdiCullRingSlots = 32u; // Per-batch cull/indirect ring (eliminates CPU 3/GPU stalls at 5-6 batches/frame)
inline constexpr uint32_t kMaxStaticMeshEntities = 16384u;
inline constexpr uint32_t kMaxStaticMeshes = 32768u;
inline constexpr uint32_t kMaxStaticInstances = 65536u;
inline constexpr uint32_t kMaxStaticDrawGroups = 2048u;
inline constexpr uint32_t kMaxSubmeshesPerEntity = 256u;
inline constexpr uint32_t kInvalidMeshId = 0xFFFFFFFFu;
inline constexpr uint32_t kInvalidEntitySlot = 0xFFFFFFFFu;

/// Compact-VRAM threshold (`<= 6.5 GiB`, 1:1 with `TextureCache::TightVramCollectorLimit` and
/// `Instance::IsTightVramDevice()`): keeps GPU-Driven Modules 1–4 DeviceLocal footprint compact
/// (`~88.9 MiB` vs `~228.3 MiB`, saving `~139.4 MiB`) on 4 GB and 6 GB GPUs (refs Issue #81).
inline constexpr uint64_t kTightVramPoolLimitBytes = (6ULL << 30) + (512ULL << 20);

[[nodiscard]] constexpr bool IsTightVramPoolDevice(bool is_integrated, uint64_t physical_vram_bytes,
                                                   uint64_t total_memory_budget) noexcept {
    if (!is_integrated) {
        return physical_vram_bytes > 0u && physical_vram_bytes <= kTightVramPoolLimitBytes;
    }
    return total_memory_budget > 0u && total_memory_budget <= kTightVramPoolLimitBytes;
}

struct StaticMeshRegistryPoolProfile {
    uint32_t u16_cap_indices{48u << 20};
    uint32_t u32_cap_indices{8u << 20};
    uint32_t shadow_max_draws_per_view_bucket{1536u};
    uint32_t shadow_cull_ring_slots{kShadowMdiCullRingSlots};
    uint64_t upload_staging_bytes{4ULL << 20};
    uint32_t gbuf_max_draws_per_bucket{1024u};
};

[[nodiscard]] constexpr StaticMeshRegistryPoolProfile ComputeStaticMeshRegistryPoolProfile(
    bool tight_vram) noexcept {
    if (tight_vram) {
        return StaticMeshRegistryPoolProfile{
            .u16_cap_indices = 24u << 20,                  // 48 MiB (vs 96 MiB; avoids 32 MiB megaIB OOM in Central Yharnam, refs #89/#80)
            .u32_cap_indices = 2u << 20,                   //  8 MiB (vs 32 MiB)
            .shadow_max_draws_per_view_bucket = 1024u,     // 1024 (vs 1536)
            .shadow_cull_ring_slots = 16u,                 // 16 slots (vs 32)
            .upload_staging_bytes = 2ULL << 20,            // 2 MiB/slot (vs 4 MiB)
            .gbuf_max_draws_per_bucket = 512u,             // 512 (vs 1024 across 46 banded buckets + sort_pairs)
        };
    }
    return StaticMeshRegistryPoolProfile{};
}

enum class ShadowMdiMode : uint32_t {
    Off = 0u,
    Active = 1u,
    DryRunAudit = 2u,
};

inline ShadowMdiMode ParseShadowMdiModeEnv(const char* env) noexcept {
    if (!env || !env[0]) {
        return ShadowMdiMode::Active;
    }
    const int v = std::atoi(env);
    if (v == 0) {
        return ShadowMdiMode::Off;
    }
    if (v == 2) {
        return ShadowMdiMode::DryRunAudit;
    }
    return ShadowMdiMode::Active;
}

inline ShadowMdiMode GetShadowMdiMode() noexcept {
    static const ShadowMdiMode mode = ParseShadowMdiModeEnv(std::getenv("BB_GPU_SHADOW_MDI"));
    return mode;
}

/// GPU-Driven Tier 2 (Module 3): Static G-Buffer MDI execution mode (`BB_GPU_GBUF_MDI`).
/// Default on `beta` (Wave 1 Step 3.3b) is `Active` (1); explicit `BB_GPU_GBUF_MDI=0` disables it
/// cleanly (`0 B` VRAM / `0.000 ms` CPU), and `=2` selects Dry-Run Audit.
enum class GbufMdiMode : uint32_t {
    Off = 0u,
    Active = 1u,
    DryRunAudit = 2u,
};

[[nodiscard]] inline GbufMdiMode ParseGbufMdiModeEnv(const char* env) noexcept {
    if (!env || !env[0]) {
        return GbufMdiMode::Active;
    }
    const int v = std::atoi(env);
    if (v == 0) {
        return GbufMdiMode::Off;
    }
    if (v == 2) {
        return GbufMdiMode::DryRunAudit;
    }
    return GbufMdiMode::Active;
}

/// Resolves effective G-Buffer MDI mode: honors explicit `BB_GPU_GBUF_MDI` when set; when unset,
/// defaults to `Active` unless the user explicitly opted out via `BB_GPU_BINDLESS=0`.
[[nodiscard]] inline GbufMdiMode ResolveEffectiveGbufMdiMode(
    const char* gbuf_mdi_env, const char* bindless_env = nullptr) noexcept {
    if (gbuf_mdi_env && gbuf_mdi_env[0]) {
        return ParseGbufMdiModeEnv(gbuf_mdi_env);
    }
    if (bindless_env && bindless_env[0] && std::atoi(bindless_env) == 0) {
        return GbufMdiMode::Off;
    }
    return GbufMdiMode::Active;
}

[[nodiscard]] inline GbufMdiMode GetGbufMdiMode() noexcept {
    static const GbufMdiMode mode =
        ResolveEffectiveGbufMdiMode(std::getenv("BB_GPU_GBUF_MDI"), std::getenv("BB_GPU_BINDLESS"));
    return mode;
}

/// GPU-Driven Tier 2 (Module 4 Step 4.1): Two-Phase Forward-Z Max-Z Hi-Z Occlusion Culling env
/// (`BB_GPU_GBUF_HIZ`: default `1` = ON on `beta`; explicit `0` = Off, 0 B Hi-Z pyramid VRAM).
[[nodiscard]] inline bool ParseGbufHiZEnv(const char* env) noexcept {
    if (!env || !env[0]) {
        return true;
    }
    return std::atoi(env) != 0;
}

[[nodiscard]] inline bool GetGbufHiZEnvEnabled() noexcept {
    static const bool enabled = ParseGbufHiZEnv(std::getenv("BB_GPU_GBUF_HIZ"));
    return enabled;
}

/// GPU-Driven Tier 2 (Module 4 Step 4.2): GPU LOD Selection & Distance Culling env
/// (`BB_GPU_GBUF_LOD`: default `1` = ON on `beta`; explicit `0` = Off -> CPU `entity_states & 3u`).
[[nodiscard]] inline bool ParseGbufLodEnv(const char* env) noexcept {
    if (!env || !env[0]) {
        return true;
    }
    return std::atoi(env) != 0;
}

[[nodiscard]] inline bool GetGbufLodEnvEnabled() noexcept {
    static const bool enabled = ParseGbufLodEnv(std::getenv("BB_GPU_GBUF_LOD"));
    return enabled;
}

/// GPU-Driven Tier 2 (Module 3): Opaque Depth Pre-Pass env (`BB_GBUF_DEPTH_PREPASS`: default `0`
/// = OFF after Wave 2 `4x4` Hi-Z + 3-Band Front-to-Back; explicit `1`/`on`/`true` enables at
/// startup; explicit `0`/`off`/`false` locks OFF even against the live God Menu A/B toggle).
[[nodiscard]] inline bool ParseGbufDepthPrepassEnv(const char* env) noexcept {
    if (!env || !env[0]) {
        return false;
    }
    if (std::strcmp(env, "1") == 0 || std::strcmp(env, "on") == 0 ||
        std::strcmp(env, "ON") == 0 || std::strcmp(env, "true") == 0 ||
        std::strcmp(env, "TRUE") == 0) {
        return true;
    }
    return false;
}

[[nodiscard]] inline bool ParseGbufDepthPrepassLockedOffEnv(const char* env) noexcept {
    if (!env || !env[0]) {
        return false;
    }
    return std::strcmp(env, "0") == 0 || std::strcmp(env, "off") == 0 ||
           std::strcmp(env, "OFF") == 0 || std::strcmp(env, "false") == 0 ||
           std::strcmp(env, "FALSE") == 0;
}

[[nodiscard]] inline bool GetGbufDepthPrepassEnvEnabled() noexcept {
    static const bool enabled = ParseGbufDepthPrepassEnv(std::getenv("BB_GBUF_DEPTH_PREPASS"));
    return enabled;
}

[[nodiscard]] inline bool GetGbufDepthPrepassEnvLockedOff() noexcept {
    static const bool locked_off =
        ParseGbufDepthPrepassLockedOffEnv(std::getenv("BB_GBUF_DEPTH_PREPASS"));
    return locked_off;
}

/// Live A/B predicate for Static G-Buffer MDI Depth Pre-Pass (`!locked_off && !force_off`).
[[nodiscard]] constexpr bool IsGbufDepthPrepassEffective(bool env_allowed,
                                                         bool force_off) noexcept {
    return env_allowed && !force_off;
}

inline constexpr uint32_t kGbufMdiOffP1Draws = 0u;                                   // [0..45]
inline constexpr uint32_t kGbufMdiOffP1Indices = kNumGbufMdiBuckets;                 // [46..91]
inline constexpr uint32_t kGbufMdiOffP2Draws = 2u * kNumGbufMdiBuckets;              // [92..137]
inline constexpr uint32_t kGbufMdiOffP2Indices = 3u * kNumGbufMdiBuckets;            // [138..183]
inline constexpr uint32_t kGbufMdiOffP1OccDraws = 4u * kNumGbufMdiBuckets;           // 184
inline constexpr uint32_t kGbufMdiOffP1OccIndices = kGbufMdiOffP1OccDraws + 1u;      // 185
inline constexpr uint32_t kGbufMdiOffP2RescDraws = kGbufMdiOffP1OccDraws + 2u;       // 186
inline constexpr uint32_t kGbufMdiOffP2RescIndices = kGbufMdiOffP1OccDraws + 3u;     // 187
inline constexpr uint32_t kGbufMdiOffP2DispX = kGbufMdiOffP1OccDraws + 4u;           // 188
inline constexpr uint32_t kGbufMdiOffP2CandCount = kGbufMdiOffP2DispX + 3u;          // 191
inline constexpr uint32_t kGbufMdiOffLod0Draws = kGbufMdiOffP2CandCount + 1u;        // [192..194]
inline constexpr uint32_t kGbufMdiOffDistCulled = kGbufMdiOffLod0Draws + 3u;         // 195
inline constexpr uint32_t kGbufMdiDrawCountWords = 256u; // 1024 B: 46-bucket P1/P2 counts+idx, Hi-Z stats, P2 VkDispatchIndirectCommand
inline constexpr uint32_t kGbufMdiCullViewSlotStride = 512u; // >= max minStorageBufferOffsetAlignment (256 B); [0]=P1, [1]=P2

/// Conservative power-of-2 Hi-Z pyramid dimensions (`prev_pow2` clamped to `[64..2048] x [64..1024]`,
/// or `[64..1024] x [64..512]` on `tight_vram` GPUs <= 6.5 GiB to save 8 MiB VRAM).
struct HiZPyramidDims {
    uint32_t mip0_w{0u};
    uint32_t mip0_h{0u};
    uint32_t mip_count{0u};
    uint32_t max_mip{0u};
};

[[nodiscard]] constexpr uint32_t PrevPow2U32(uint32_t v) noexcept {
    if (v <= 1u) {
        return 1u;
    }
    uint32_t p = 1u;
    while ((p << 1u) <= v && (p << 1u) != 0u) {
        p <<= 1u;
    }
    return p;
}

[[nodiscard]] constexpr HiZPyramidDims ComputeHiZMip0Size(uint32_t src_w, uint32_t src_h,
                                                          bool tight_vram = false) noexcept {
    const uint32_t max_w = tight_vram ? 1024u : 2048u;
    const uint32_t max_h = tight_vram ? 512u : 1024u;
    const uint32_t w0 = std::clamp(PrevPow2U32(src_w), 64u, max_w);
    const uint32_t h0 = std::clamp(PrevPow2U32(src_h), 64u, max_h);
    uint32_t max_dim = (w0 > h0) ? w0 : h0;
    uint32_t mips = 1u;
    while (max_dim > 1u) {
        max_dim >>= 1u;
        ++mips;
    }
    return {w0, h0, mips, mips - 1u};
}

/// Pure CPU reference of `gbuf_cull.comp::IsAabbOccludedByHiZ` for standalone unit testing:
/// Forward-Z (`eLessOrEqual`, 0 = near, 1 = far/sky), Y-flipped GCN viewport (`uv.y = 0.5 - 0.5*ndc.y`),
/// near-plane safety (`cw <= 0.001` -> visible), off-screen safety -> visible, and exact conservative
/// 2x2 PoT mip lookup (`sample_hiz(tx, ty, mip)` returns max-Z in `[0, 1]`).
template <typename SampleHiZFn>
[[nodiscard]] inline bool EvaluateGbufHiZOcclusionCpu(
    const float (&bmin)[3], const float (&bmax)[3], const float (&vp_row0)[4],
    const float (&vp_row1)[4], const float (&vp_row2)[4], const float (&vp_row3)[4],
    const float (&eye)[3], uint32_t mip0_w, uint32_t mip0_h, uint32_t max_mip,
    SampleHiZFn&& sample_hiz, uint32_t* out_mip = nullptr, float* out_box_min_z = nullptr,
    float* out_uv_min_y = nullptr, float* out_uv_max_y = nullptr) noexcept {
    if (mip0_w == 0u || mip0_h == 0u || bmin[0] > bmax[0] || bmin[1] > bmax[1] ||
        bmin[2] > bmax[2]) {
        return false;
    }
    float uv_min_x = 1e30f, uv_min_y = 1e30f;
    float uv_max_x = -1e30f, uv_max_y = -1e30f;
    float box_min_z = 1.0f;

    for (int i = 0; i < 8; ++i) {
        const float rx = ((i & 1) ? bmax[0] : bmin[0]) - eye[0];
        const float ry = ((i & 2) ? bmax[1] : bmin[1]) - eye[1];
        const float rz = ((i & 4) ? bmax[2] : bmin[2]) - eye[2];
        const float cw = rx * vp_row3[0] + ry * vp_row3[1] + rz * vp_row3[2] + vp_row3[3];
        if (cw <= 0.001f) {
            return false; // Near-plane intersection / behind camera -> conservatively VISIBLE
        }
        const float cx = rx * vp_row0[0] + ry * vp_row0[1] + rz * vp_row0[2] + vp_row0[3];
        const float cy = rx * vp_row1[0] + ry * vp_row1[1] + rz * vp_row1[2] + vp_row1[3];
        const float cz = rx * vp_row2[0] + ry * vp_row2[1] + rz * vp_row2[2] + vp_row2[3];
        const float inv_w = 1.0f / cw;
        const float ndc_x = cx * inv_w;
        const float ndc_y = cy * inv_w;
        const float ndc_z = cz * inv_w;
        const float u = ndc_x * 0.5f + 0.5f;
        const float v = 0.5f - ndc_y * 0.5f; // Y-flipped PS4 GCN viewport (`height = -h`)
        uv_min_x = std::min(uv_min_x, u);
        uv_max_x = std::max(uv_max_x, u);
        uv_min_y = std::min(uv_min_y, v);
        uv_max_y = std::max(uv_max_y, v);
        box_min_z = std::min(box_min_z, ndc_z);
    }
    if (out_box_min_z) {
        *out_box_min_z = box_min_z;
    }
    if (out_uv_min_y) {
        *out_uv_min_y = uv_min_y;
    }
    if (out_uv_max_y) {
        *out_uv_max_y = uv_max_y;
    }
    if (uv_max_x < 0.0f || uv_min_x > 1.0f || uv_max_y < 0.0f || uv_min_y > 1.0f ||
        box_min_z <= 0.0f) {
        return false;
    }

    const float fmin_x = std::clamp(uv_min_x, 0.0f, 1.0f) * static_cast<float>(mip0_w);
    const float fmin_y = std::clamp(uv_min_y, 0.0f, 1.0f) * static_cast<float>(mip0_h);
    const float fmax_x = std::clamp(uv_max_x, 0.0f, 1.0f) * static_cast<float>(mip0_w);
    const float fmax_y = std::clamp(uv_max_y, 0.0f, 1.0f) * static_cast<float>(mip0_h);
    const int p0_min_x = std::clamp(static_cast<int>(std::floor(fmin_x - 0.5f)), 0,
                                    static_cast<int>(mip0_w) - 1);
    const int p0_min_y = std::clamp(static_cast<int>(std::floor(fmin_y - 0.5f)), 0,
                                    static_cast<int>(mip0_h) - 1);
    const int p0_max_x = std::clamp(static_cast<int>(std::floor(fmax_x + 0.5f)), 0,
                                    static_cast<int>(mip0_w) - 1);
    const int p0_max_y = std::clamp(static_cast<int>(std::floor(fmax_y + 0.5f)), 0,
                                    static_cast<int>(mip0_h) - 1);

    const uint32_t span = static_cast<uint32_t>(std::max(p0_max_x - p0_min_x, p0_max_y - p0_min_y));
    uint32_t mip = 0u;
    if (span > 0u) {
        uint32_t s = span;
        while (s > 1u) {
            s >>= 1u;
            ++mip;
        }
    }
    if (mip > max_mip) {
        mip = max_mip;
    }
    if (mip < max_mip &&
        (((p0_max_x >> mip) - (p0_min_x >> mip)) > 1 ||
         ((p0_max_y >> mip) - (p0_min_y >> mip)) > 1)) {
        ++mip;
    }
    if (out_mip) {
        *out_mip = mip;
    }

    const int mip_max_x = std::max(static_cast<int>(mip0_w >> mip) - 1, 0);
    const int mip_max_y = std::max(static_cast<int>(mip0_h >> mip) - 1, 0);
    const uint32_t tx0 = static_cast<uint32_t>(std::clamp(p0_min_x >> mip, 0, mip_max_x));
    const uint32_t tx1 = static_cast<uint32_t>(std::clamp(p0_max_x >> mip, 0, mip_max_x));
    const uint32_t ty0 = static_cast<uint32_t>(std::clamp(p0_min_y >> mip, 0, mip_max_y));
    const uint32_t ty1 = static_cast<uint32_t>(std::clamp(p0_max_y >> mip, 0, mip_max_y));

    const float d00 = sample_hiz(tx0, ty0, mip);
    const float d10 = sample_hiz(tx1, ty0, mip);
    const float d01 = sample_hiz(tx0, ty1, mip);
    const float d11 = sample_hiz(tx1, ty1, mip);
    const float hiz_max = std::max(std::max(d00, d10), std::max(d01, d11));
    return box_min_z > (hiz_max + 1e-6f);
}

/// Step 4.1c: Exact necessary & sufficient condition for 2x2-stepped `textureGather` in
/// `gbuf_hiz_build.comp` Pass A (`x1 >= x0 + 1 && y1 >= y0 + 1` for every Mip 0 texel):
/// covers 100% of `[x0..x1] x [y0..y1]` with 0 out-of-window texels whenever `src > dst0`.
[[nodiscard]] constexpr bool CanUseHiZPassATextureGather(uint32_t src_w, uint32_t src_h,
                                                         uint32_t dst0_w,
                                                         uint32_t dst0_h) noexcept {
    return src_w > dst0_w && src_h > dst0_h;
}

/// Step 4.1c: Lockless Phase 2 `VkDispatchIndirectCommand.x` computation matching `gbuf_cull.comp`
/// (`if (cand_idx < max_candidates && (cand_idx & 63u) == 0u) atomicAdd(DispX, 1u)`).
[[nodiscard]] constexpr uint32_t ComputeHiZPhase2LocklessDispX(uint32_t cand_count,
                                                               uint32_t max_candidates) noexcept {
    const uint32_t clamped = (cand_count < max_candidates) ? cand_count : max_candidates;
    uint32_t disp_x = 0u;
    for (uint32_t idx = 0u; idx < clamped; ++idx) {
        if ((idx & 63u) == 0u) {
            ++disp_x;
        }
    }
    return disp_x;
}

/// Strips ALL attachment clear flags from a copy of a render state (color slots 0..7 incl. 0xBF
/// ObjectMotion, plus depth & stencil) so Phase 2 draws strictly with `loadOp = LOAD`.
template <typename RenderStateLike>
[[nodiscard]] inline RenderStateLike MakeGbufMdiPhase2RenderState(
    const RenderStateLike& phase1_state) noexcept {
    RenderStateLike rs = phase1_state;
    for (auto& color : rs.color_attachments) {
        color.is_clear = 0u;
        color.clear_value = {};
    }
    rs.depth_stencil_attachment.depth_clear = false;
    rs.depth_stencil_attachment.stencil_clear = false;
    rs.depth_stencil_attachment.clear_value = {};
    return rs;
}

/// Builds a depth-only `RenderState` for `GbufMdi:DepthPrePass` from a G-Buffer render state:
/// clears `num_color_attachments = 0` so color target `is_clear` flags are deferred untouched to the
/// subsequent color pass, while preserving the depth/stencil attachment (and any initial clear).
template <typename RenderStateLike>
[[nodiscard]] inline RenderStateLike MakeGbufMdiDepthPrepassRenderState(
    const RenderStateLike& base_state) noexcept {
    RenderStateLike rs = base_state;
    rs.num_color_attachments = 0u;
    for (auto& color : rs.color_attachments) {
        color = {};
    }
    return rs;
}

/// Builds the color G-Buffer `RenderState` executed immediately after `GbufMdi:DepthPrePass`:
/// preserves all color attachments (and any initial color `is_clear` flags), while switching the
/// depth/stencil attachment to `LOAD` (`depth_clear = false, stencil_clear = false`) so the depth
/// written by the pre-pass and any cleared stencil are retained intact.
template <typename RenderStateLike>
[[nodiscard]] inline RenderStateLike MakeGbufMdiColorAfterDepthPrepassRenderState(
    const RenderStateLike& base_state) noexcept {
    RenderStateLike rs = base_state;
    rs.depth_stencil_attachment.depth_clear = false;
    rs.depth_stencil_attachment.stencil_clear = false;
    rs.depth_stencil_attachment.clear_value = {};
    return rs;
}

// ============================================================================
// Step 4.1b: Per-frame `entity_live_state` snapshot & frame-gated entity releases
// ============================================================================
// Prevents the 1-frame CPU 1 vs CPU 3 pipelining race when `wantResync` / `ReleaseEntitySlotGlobal`
// runs on Frame F+1 before CPU 3 executes Frame F (which had already skipped Legacy G-Buffer on CPU 1).

inline constexpr uint32_t kGbufFrameRingSlots = 16u;
inline constexpr uint32_t kDeferredEntityReleaseIdleFrames = 4u;

struct PendingEntityRelease {
    uint32_t entity_slot{0};
    uint32_t expected_gen{0};
    uint32_t release_after_gbuf_frame_id{0}; // latest CPU 1 submitted GbufMdi frame_id at release time
};

/// Wrap-safe predicate deciding whether a CPU 1 entity release captured after
/// `release_after_gbuf_frame_id` may now be tombstoned on CPU 3 without vanishing geometry on an
/// in-flight G-Buffer MDI frame.
[[nodiscard]] constexpr bool ShouldDrainDeferredEntityRelease(
    uint32_t last_executed_gbuf_frame_id, uint32_t release_after_gbuf_frame_id,
    bool gbuf_available, uint32_t idle_ticks) noexcept {
    if (release_after_gbuf_frame_id == 0u || !gbuf_available ||
        idle_ticks >= kDeferredEntityReleaseIdleFrames) {
        return true;
    }
    if (last_executed_gbuf_frame_id == 0u) {
        return false;
    }
    return static_cast<int32_t>(last_executed_gbuf_frame_id - release_after_gbuf_frame_id) >= 0;
}

/// Per-frame snapshot of CPU 1 `entity_live_state[]` stored in each `GbufFrameRingEntry` slot
/// (lazy-allocated 64 KiB/slot; 0 B when `BB_GPU_GBUF_MDI=0`).
struct GbufEntityStateSnapshotSlot {
    uint32_t frame_id{0};
    uint32_t entity_states_hw{0};
    bool entity_states_valid{false};
    std::unique_ptr<uint32_t[]> entity_states_snap;

    void CaptureFromAtomics(uint32_t fid, const std::atomic<uint32_t>* live_states,
                            uint32_t hw) noexcept {
        frame_id = fid;
        const uint32_t clamped_hw = std::min<uint32_t>(hw, kMaxStaticMeshEntities);
        if (live_states != nullptr) {
            if (clamped_hw > 0u) {
                if (!entity_states_snap) {
                    entity_states_snap = std::make_unique<uint32_t[]>(kMaxStaticMeshEntities);
                }
                for (uint32_t i = 0u; i < clamped_hw; ++i) {
                    entity_states_snap[i] = live_states[i].load(std::memory_order_acquire);
                }
            }
            entity_states_hw = clamped_hw;
            entity_states_valid = true;
        } else {
            entity_states_hw = 0u;
            entity_states_valid = false;
        }
    }

    [[nodiscard]] bool CopyOut(uint32_t expected_fid, uint32_t* out_states, uint32_t max_states,
                               uint32_t* out_hw) const noexcept {
        if (out_hw) {
            *out_hw = 0u;
        }
        if (frame_id != expected_fid || !entity_states_valid) {
            return false;
        }
        const uint32_t n = std::min<uint32_t>(entity_states_hw, max_states);
        if (out_states && n > 0u && entity_states_snap) {
            std::memcpy(out_states, entity_states_snap.get(),
                        static_cast<size_t>(n) * sizeof(uint32_t));
        }
        if (out_hw) {
            *out_hw = n;
        }
        return true;
    }
};

/// Pure canonical runtime predicate for 7-MRT (`0xBF`) Object Motion Vectors.
/// Shared by `ObjectMotion::IsRuntimeActive`, `PipelineCache`, `Rasterizer::BeginRenderingFull`,
/// and `Rasterizer::TryExecutePendingGbufMdiForCurrentDraw` so 6-MRT (`0x3F`) vs 8-attachment
/// (`0xBF`) decisions never diverge across FXAA, TAA, DLAA, FSR, DLSS, and Debug Velocity Map.
[[nodiscard]] constexpr bool IsObjectMotionRuntimeActive(
    bool positions_ready, bool setting_object_motion, bool effective_upscaler_on,
    bool upscaler_enabled, bool camera_debug_overlay) noexcept {
    if (!positions_ready || !setting_object_motion) {
        return false;
    }
    return (effective_upscaler_on && upscaler_enabled) || camera_debug_overlay;
}

/// Pure attachment layout descriptor for `VkGbufMdiPass` dynamic rendering pipelines:
///   - `motion_mrt == false`: 6 color attachments (`0x3F`: RT0..5, RGBA write mask).
///   - `motion_mrt == true`:  8 color attachments (`0xBF`: RT0..5 RGBA, slot 6 `VK_FORMAT_UNDEFINED`
///     unused, slot 7 `VK_FORMAT_R32G32_UINT` with `colorWriteMask = 0` so static world geometry
///     preserves the `{0u, -1.0f}` clear value and uses exact analytical camera motion).
struct GbufMdiAttachmentLayoutSpec {
    uint32_t color_attachment_count{6u};
    std::array<uint32_t, 8> color_formats_raw{};
    std::array<uint8_t, 8> color_write_masks{};
};

[[nodiscard]] constexpr GbufMdiAttachmentLayoutSpec BuildGbufMdiAttachmentLayout(
    const std::array<uint32_t, 6>& base_color_formats_raw, bool motion_mrt,
    uint32_t motion_format_raw) noexcept {
    GbufMdiAttachmentLayoutSpec spec{};
    spec.color_attachment_count = motion_mrt ? 8u : 6u;
    for (uint32_t i = 0u; i < 6u; ++i) {
        spec.color_formats_raw[i] = base_color_formats_raw[i];
        spec.color_write_masks[i] = 0xFu;
    }
    spec.color_formats_raw[6] = 0u; // VK_FORMAT_UNDEFINED (unused slot 6)
    spec.color_write_masks[6] = 0u;
    spec.color_formats_raw[7] = motion_mrt ? motion_format_raw : 0u;
    spec.color_write_masks[7] = 0u;
    return spec;
}

/// Pure A/B gate helper for GPU-Driven Tier 1 Shadow MDI live Force-Legacy toggle.
[[nodiscard]] constexpr bool IsShadowMdiSkipEffective(ShadowMdiMode mode, bool force_legacy,
                                                      bool bisect_force_legacy) noexcept {
    return mode == ShadowMdiMode::Active && !force_legacy && !bisect_force_legacy;
}

/// Pure A/B gate helper for GPU-Driven Tier 2 Static G-Buffer MDI live Force-Legacy toggle.
[[nodiscard]] constexpr bool IsGbufMdiSkipEffective(GbufMdiMode mode, bool force_legacy,
                                                    bool upscaler_or_motion_blocked) noexcept {
    return mode == GbufMdiMode::Active && !force_legacy && !upscaler_or_motion_blocked;
}

// `GpuGbufCullView::view_flags` bits.
inline constexpr uint32_t kGbufCullFlagHasDrawGroup = 1u << 0;
inline constexpr uint32_t kGbufCullFlagNearEarlyZ = 1u << 1;
inline constexpr uint32_t kGbufCullFlagAllowCutout = 1u << 2;
inline constexpr uint32_t kGbufCullFlagGpuLod = 1u << 3;
inline constexpr uint32_t kGbufCullFlagWriteStats = 1u << 4; // Emit telemetry-only atomicAdd counters
inline constexpr uint32_t kGbufCullFlagSkipPhase2 = 1u << 5; // Stationary Hi-Z: skip phase2_candidates writes

/// Computes Tier 2 G-Buffer indirect bucket index in `[0..45]` (Wave 5 6-Band Front-to-Back):
///   - `16..21`: `u16` opaque (`pso in 1..3`) Band 0 (`< 10 m`), `(pso - 1) * 2 + cull_none`
///   - `22..27`: `u16` opaque (`pso in 1..3`) Band 1 (`10..18 m`)
///   - `28..33`: `u16` opaque (`pso in 1..3`) Band 2 (`18..30 m`)
///   - `34..39`: `u16` opaque (`pso in 1..3`) Band 3 (`30..50 m`)
///   - `40..45`: `u16` opaque (`pso in 1..3`) Band 4 (`50..90 m`)
///   - `0..5`:   `u16` opaque (`pso in 1..3`) Band 5 Far (`>= 90 m`)
///   - `6..7`:   `u16` Cutout1L (`pso == 4`, drawn strictly LAST for Early-Z)
///   - `8..15`:  `u32` mirror of `0..7`
/// `dist_band`: `0..4 = Bands 0..4`, `5 = Band 5 Far (>= 90 m)`.
/// Returns `0xFFu` if `pso_bucket_id` is out of `[1..4]`.
[[nodiscard]] constexpr uint8_t ComputeGbufMdiBucketBanded(bool is_u32_index, uint8_t pso_bucket_id,
                                                           bool is_cull_none,
                                                           uint8_t dist_band,
                                                           bool no_real_dol = false) noexcept {
    if (pso_bucket_id < 1u || pso_bucket_id > 4u) {
        return 0xFFu;
    }
    const uint32_t sub = static_cast<uint32_t>(pso_bucket_id - 1u) * 2u + (is_cull_none ? 1u : 0u);
    if (!no_real_dol && !is_u32_index && pso_bucket_id <= 3u &&
        dist_band < (kNumGbufMdiOpaqueBands - 1u)) {
        return static_cast<uint8_t>(16u + static_cast<uint32_t>(dist_band) * 6u + sub);
    }
    return static_cast<uint8_t>((is_u32_index ? 8u : 0u) + sub);
}

/// Exact 1:1 CPU mirror of `gbuf_cull.comp::EmitPhase1SortPair`'s ascending bitonic sort key.
/// Bit 31 partitions real-DOL meshes (`0x00000000..0x3FBFFFFF`) strictly ahead of unbaked /
/// placeholder-DOL meshes (`0x80000000..0xBFBFFFFF`), while keeping every finite/NaN key strictly
/// `< 0xFFFFFFFFu` (the `gbuf_sort.comp` bitonic padding sentinel).
[[nodiscard]] inline uint32_t ComputeGbufSortDistKey(float d2, bool no_real_dol) noexcept {
    uint32_t base_key = 0x7F7FFFFEu;
    if (!std::isnan(d2)) {
        const float d2_safe = (d2 > 0.0f) ? d2 : 0.0f;
        uint32_t bits = 0u;
        std::memcpy(&bits, &d2_safe, sizeof(bits));
        base_key = (bits < 0x7F7FFFFEu) ? bits : 0x7F7FFFFEu;
    }
    return (base_key >> 1u) | (no_real_dol ? 0x80000000u : 0u);
}

inline constexpr uint32_t kInstFlagDolRankShift = 8u;
inline constexpr uint32_t kInstFlagDolRankMask = 0x1Fu << kInstFlagDolRankShift;

/// Monotonic log2(width * height) rank in [0..31] for baked DOL1 lightmaps:
///   0 = missing / 1x1 placeholder (`area <= 1`), 12 = 64x64, 14 = 128x128, 16 = 256x256,
///   18 = 512x512, 20 = 1024x1024. Used as the primary tie-breaker in `gbuf_sort.comp` when
///   two coplanar draws share an identical closest-AABB distance (e.g. Fishing Hamlet
///   `m002332` 256x256 vs forgotten broken duplicate `m002232` 128x128).
[[nodiscard]] constexpr uint32_t ComputeGbufDolAreaRank(uint32_t width,
                                                        uint32_t height) noexcept {
    const uint64_t area = static_cast<uint64_t>(width) * static_cast<uint64_t>(height);
    if (area <= 1u) {
        return 0u;
    }
    uint32_t rank = 0u;
    uint64_t v = area;
    while (v > 1u && rank < 31u) {
        v >>= 1u;
        ++rank;
    }
    return rank;
}

/// Exact 1:1 CPU mirror of `gbuf_sort.comp::ComputeTieKey`:
///   - bits [31..27]: `31 - dol_rank` (higher baked DOL resolution sorts strictly FIRST under `eLess`)
///   - bits [26..0]:  `(~model_uid) & 0x07FFFFFFu` (higher `model_uid` / later MSB part sorts
///                    FIRST under `eLess`, matching PS4 Legacy `eLessOrEqual` overwrite order)
[[nodiscard]] constexpr uint32_t ComputeGbufSortTieKey(uint32_t inst_flags,
                                                       uint32_t model_uid) noexcept {
    const uint32_t inv_dol_rank = 31u - ((inst_flags >> kInstFlagDolRankShift) & 31u);
    const uint32_t inv_model_uid = (~model_uid) & 0x07FFFFFFu;
    return (inv_dol_rank << 27u) | inv_model_uid;
}

[[nodiscard]] constexpr uint8_t ComputeGbufMdiBucket(bool is_u32_index, uint8_t pso_bucket_id,
                                                     bool is_cull_none, bool is_near) noexcept {
    return ComputeGbufMdiBucketBanded(is_u32_index, pso_bucket_id, is_cull_none,
                                      is_near ? 0u : static_cast<uint8_t>(kNumGbufMdiOpaqueBands - 1u));
}

[[nodiscard]] constexpr uint8_t ClassifyGbufMdiBucketPso(uint32_t b) noexcept {
    if (b >= 16u && b < kNumGbufMdiBuckets) {
        return static_cast<uint8_t>((((b - 16u) % 6u) >> 1u) + 1u);
    }
    if (b < 16u) {
        return static_cast<uint8_t>(((b & 7u) >> 1u) + 1u);
    }
    return 0u;
}

[[nodiscard]] constexpr bool IsGbufMdiBucketNear(uint32_t b) noexcept {
    return b >= 16u && b < 22u;
}

[[nodiscard]] constexpr bool IsGbufMdiBucketU16(uint32_t b) noexcept {
    return b < 8u || (b >= 16u && b < kNumGbufMdiBuckets);
}

/// Entity-level classification for honest mixed-entity accounting (`PureOpaqueMdi` / `MixedMdi` / `Fallback`).
enum class StaticEntityClass : uint8_t {
    Unknown = 0u,
    PureOpaqueMdi = 1u, ///< >= 1 opaque rigid MDI submesh and 0 fallback (alpha/wind/custom) submeshes
    MixedMdi = 2u,      ///< >= 1 opaque rigid MDI submesh AND >= 1 fallback submesh (never blindly skip whole entity)
    Fallback = 3u,      ///< 0 MDI-eligible submeshes (pure alpha/wind/skinned/unsupported -> legacy path)
};

[[nodiscard]] constexpr StaticEntityClass ClassifyStaticEntity(uint32_t opaque_mdi_submeshes,
                                                               uint32_t fallback_submeshes) noexcept {
    if (opaque_mdi_submeshes == 0u) {
        return StaticEntityClass::Fallback;
    }
    return (fallback_submeshes == 0u) ? StaticEntityClass::PureOpaqueMdi
                                      : StaticEntityClass::MixedMdi;
}

// `GpuStaticMeshHot::flags` bits.
inline constexpr uint16_t kMeshFlagIndexU32 = 1u << 0;
inline constexpr uint16_t kMeshFlagCullNone = 1u << 1;
inline constexpr uint16_t kMeshFlagCullFront = 1u << 2;
inline constexpr uint16_t kMeshFlagAlphaTest = 1u << 3;
inline constexpr uint16_t kMeshFlagShadowCaster = 1u << 4;
inline constexpr uint16_t kMeshFlagGBufEligible = 1u << 5;
inline constexpr uint16_t kMeshFlagRtBlasEligible = 1u << 6;
inline constexpr uint16_t kMeshFlagAlive = 1u << 7;

// `GpuStaticInstance::flags` bits.
inline constexpr uint32_t kInstFlagActive = 1u << 0;
inline constexpr uint32_t kInstFlagMapPiece = 1u << 1;
inline constexpr uint32_t kInstFlagRigidObj = 1u << 2;
inline constexpr uint32_t kInstFlagMixedEntity = 1u << 3;
inline constexpr uint32_t kInstFlagMapClusterA = 1u << 4;
inline constexpr uint32_t kInstFlagMapClusterB = 1u << 5;
inline constexpr uint32_t kInstFlagDispEntity = 1u << 6;
inline constexpr uint32_t kInstFlagNoRealDol = 1u << 7; // Missing/1x1 placeholder DOL -> draw after real-DOL meshes (Issue #45)

// `GpuShadowCullView::view_flags` bits.
inline constexpr uint32_t kCullViewFlagCsmOrtho = 1u << 0;
inline constexpr uint32_t kCullViewFlagAngularCull = 1u << 1;
inline constexpr uint32_t kCullViewFlagHasDrawGroup = 1u << 2;
inline constexpr uint32_t kCullViewFlagFilterLocalBit0 = 1u << 3;
inline constexpr uint32_t kCullViewFlagSkipMixed = 1u << 4;
inline constexpr uint32_t kCullViewFlagGpuLod = 1u << 5;

/// Computes indirect draw bucket index in `[0..3]`:
///   0 = u16 + CullBack, 1 = u16 + CullNone, 2 = u32 + CullBack, 3 = u32 + CullNone.
[[nodiscard]] constexpr uint8_t ComputeShadowMdiBucket(bool is_u32_index, bool is_cull_none) noexcept {
    return static_cast<uint8_t>((is_u32_index ? 2u : 0u) | (is_cull_none ? 1u : 0u));
}

/// Packs per-entity live state into a compact uint32_t word for GPU compute culling:
///   - bits [0..1]:  resolved active LOD (`0, 1, 2`) — strictly 1 LOD per entity (never double-drawn)
///   - bit  2:       `is_active` (`1` = visible & stationary; `0` = hidden / broken / moving -> 0-frame disable)
///   - bits [3..4]:  optional raw `LodEntry->curLod` (`0, 1, 2`) before `globalLodBias`/`lodBitmask` (exact hysteresis prevLod)
///   - bit  5:       `has_raw_lod` (`1` iff bits `[3..4]` hold raw `LodEntry->curLod`)
///   - bits [8..31]: `entity_gen` (24-bit generation tag)
[[nodiscard]] constexpr uint32_t PackEntityLiveState(bool is_active, uint8_t resolved_lod,
                                                     uint32_t entity_gen = 0u,
                                                     uint8_t raw_lod = 0xFFu) noexcept {
    const uint32_t lod_clamped = (resolved_lod <= 2u) ? static_cast<uint32_t>(resolved_lod) : 2u;
    const uint32_t active_bit = is_active ? 0x4u : 0u;
    const uint32_t raw_bits =
        (raw_lod <= 2u) ? (((static_cast<uint32_t>(raw_lod) & 0x3u) << 3u) | (1u << 5u)) : 0u;
    return lod_clamped | active_bit | raw_bits | ((entity_gen & 0x00FFFFFFu) << 8u);
}

[[nodiscard]] constexpr bool UnpackEntityActive(uint32_t packed) noexcept {
    return (packed & 0x4u) != 0u;
}

[[nodiscard]] constexpr uint8_t UnpackEntityLod(uint32_t packed) noexcept {
    return static_cast<uint8_t>(packed & 0x3u);
}

[[nodiscard]] constexpr uint8_t UnpackEntityRawLod(uint32_t packed) noexcept {
    return ((packed & (1u << 5u)) != 0u) ? static_cast<uint8_t>((packed >> 3u) & 0x3u)
                                         : static_cast<uint8_t>(packed & 0x3u);
}

/// Unpacks optional raw `LodEntry->curLod` piggybacked in high bits of the 8-bit `lod` argument
/// passed across the `StaticMeshNoteLiveState` C ABI (0..2 stays 100% backward compatible).
[[nodiscard]] constexpr uint8_t PackLiveLodArg(uint8_t resolved_lod, uint8_t raw_lod) noexcept {
    const uint8_t r = (resolved_lod <= 2u) ? resolved_lod : 2u;
    const uint8_t raw = (raw_lod <= 2u) ? raw_lod : 2u;
    return static_cast<uint8_t>(r | ((raw & 0x3u) << 2u) | 0x10u);
}

[[nodiscard]] constexpr uint8_t UnpackLiveLodArgResolved(uint8_t arg) noexcept {
    const uint8_t r = static_cast<uint8_t>(arg & 0x3u);
    return (r <= 2u) ? r : 2u;
}

[[nodiscard]] constexpr uint8_t UnpackLiveLodArgRaw(uint8_t arg) noexcept {
    if ((arg & 0x10u) == 0u) {
        return 0xFFu;
    }
    const uint8_t raw = static_cast<uint8_t>((arg >> 2u) & 0x3u);
    return (raw <= 2u) ? raw : 2u;
}

/// Exact match to `sub_21cfb30` (0x21d3c0b) LOD resolution against `model->lodBitmask`:
/// falls back to highest lower LOD bit present if `requested_lod` bit is absent.
[[nodiscard]] constexpr uint8_t ResolveModelLod(uint8_t requested_lod,
                                                uint32_t lod_bitmask) noexcept {
    const uint32_t req = (requested_lod <= 2u) ? static_cast<uint32_t>(requested_lod) : 2u;
    if (req == 0u || ((lod_bitmask >> req) & 1u) != 0u) {
        return static_cast<uint8_t>(req);
    }
    for (uint32_t probe = req; probe > 0u; --probe) {
        const uint32_t cand = probe - 1u;
        if (((lod_bitmask >> cand) & 1u) != 0u) {
            return static_cast<uint8_t>(cand);
        }
    }
    return 0u;
}

// ============================================================================
// GPU SSBO / UBO Layouts (Hot/Cold SoA by `mesh_id`, scalarBlockLayout / std430)
// ============================================================================

/// Hot per-submesh geometry descriptor (64 B = 1 cache line).
/// Consumed directly by `shadow_cull.comp`, `shadow_mdi.vert`, and future Tier 2 `gbuf_hiz_cull.comp`.
struct alignas(16) GpuStaticMeshHot {
    uint64_t vb_bda{0};             // +0x00: DirectImmutableBuf VkDeviceAddress + vb_byte_off (0 extra VB VRAM)
    uint32_t mega_ib_first_idx{0};  // +0x08: Offset (in indices) inside StaticIndexMegaBuffer (u16 or u32 pool)
    uint32_t index_count{0};        // +0x0c: TriangleList index count
    int32_t vertex_offset{0};       // +0x10: Base vertex (`sharedBaseVertex` / `vbEntry+0x6c`)
    uint16_t vb_stride{0};          // +0x14: Vertex stride in bytes (e.g. 28/32/36/40/44)
    uint16_t pos_offset{0};         // +0x16: Position byte offset (`0` for R32G32B32_SFLOAT)
    uint16_t flags{0};              // +0x18: `kMeshFlag*` bitmask
    uint8_t lod_level{0};           // +0x1a: FLVER FaceSet LOD (`0, 1, 2`)
    uint8_t bucket_id{0};           // +0x1b: `ComputeShadowMdiBucket(u32, cull_none)` in `[0..3]`
    uint32_t chunk_gen{0};          // +0x1c: Monotonic generation bumped on `DirectBuffers` VA retirement
    float local_sphere[4]{0, 0, 0, 0}; // +0x20: Local-space bounding sphere `(cx, cy, cz, r)`
    uint32_t submesh_idx{0};        // +0x30: Submesh index inside parent `GXModelMeshResource`
    uint32_t model_uid{0};          // +0x34: Dense parent model UID
    uint32_t reserved0{0};          // +0x38: Reserved for future Tier 2 fast bucket tag
    uint32_t reserved1{0};          // +0x3c: Reserved
};
static_assert(sizeof(GpuStaticMeshHot) == 64u, "GpuStaticMeshHot must be exactly 64 bytes");
static_assert(offsetof(GpuStaticMeshHot, vb_bda) == 0x00u);
static_assert(offsetof(GpuStaticMeshHot, mega_ib_first_idx) == 0x08u);
static_assert(offsetof(GpuStaticMeshHot, index_count) == 0x0cu);
static_assert(offsetof(GpuStaticMeshHot, vertex_offset) == 0x10u);
static_assert(offsetof(GpuStaticMeshHot, vb_stride) == 0x14u);
static_assert(offsetof(GpuStaticMeshHot, pos_offset) == 0x16u);
static_assert(offsetof(GpuStaticMeshHot, flags) == 0x18u);
static_assert(offsetof(GpuStaticMeshHot, lod_level) == 0x1au);
static_assert(offsetof(GpuStaticMeshHot, bucket_id) == 0x1bu);
static_assert(offsetof(GpuStaticMeshHot, chunk_gen) == 0x1cu);
static_assert(offsetof(GpuStaticMeshHot, local_sphere) == 0x20u);

/// Cold per-submesh descriptor (64 B, parallel SoA array indexed by `mesh_id`).
/// Never read by Tier 1 shadow culling/vertex shaders; powers Tier 2 Static G-Buffer & Stage 2 RT BLAS.
struct alignas(16) GpuStaticMeshCold {
    uint64_t ib_bda{0};             // +0x00: Original DirectImmutableBuf IB VkDeviceAddress (for Stage 2 RT BLAS)
    uint64_t vb2_bda{0};            // +0x08: Optional 2nd VB stream VkDeviceAddress (for Tier 2 multi-stream FLVERs)
    uint32_t max_vertex{0};         // +0x10: `vbEntry+0x7c` vertexCount (for VkAccelerationStructureGeometryTrianglesDataKHR)
    uint16_t vb2_stride{0};         // +0x14: Optional 2nd VB stream stride
    uint16_t normal_offset{0};      // +0x16: Compressed normal offset (Tier 2 G-Buffer & RT Shadow Terminator)
    uint16_t tangent_offset{0};     // +0x18: Compressed tangent offset (Tier 2)
    uint16_t uv0_offset{0};         // +0x1a: UV0 offset (Tier 2 / future alpha-cutout)
    uint16_t uv1_offset{0};         // +0x1c: UV1 / lightmap UV offset (Tier 2)
    uint8_t normal_fmt{0};          // +0x1e: FLVER compressed normal format ID
    uint8_t uv_fmt{0};              // +0x1f: FLVER compressed UV format ID
    uint32_t pso_bucket_id{0};      // +0x20: Tier 2 Static G-Buffer PSO bucket ID
    uint32_t material_id{0};        // +0x24: Tier 2 Bindless material table index (`Set 2`)
    uint32_t blas_id{0};            // +0x28: Stage 2 compacted static `VkAccelerationStructureKHR` handle index
    uint32_t ib_first_idx_orig{0};  // +0x2c: Original `startIndex` inside `ib_bda`
    uint32_t flver_mat_flags{0};    // +0x30: Raw `GXFlverMaterial` (`resolvedMat + 0x18`) classification flags
    uint32_t chunk_gen{0};          // +0x34: Matching generation counter
    uint64_t reserved{0};           // +0x38: Padding to 64 B
};
static_assert(sizeof(GpuStaticMeshCold) == 64u, "GpuStaticMeshCold must be exactly 64 bytes");
static_assert(offsetof(GpuStaticMeshCold, ib_bda) == 0x00u);
static_assert(offsetof(GpuStaticMeshCold, vb2_bda) == 0x08u);
static_assert(offsetof(GpuStaticMeshCold, max_vertex) == 0x10u);
static_assert(offsetof(GpuStaticMeshCold, pso_bucket_id) == 0x20u);
static_assert(offsetof(GpuStaticMeshCold, material_id) == 0x24u);
static_assert(offsetof(GpuStaticMeshCold, blas_id) == 0x28u);

/// Placed static world instance descriptor (128 B = 2 cache lines).
/// `world_row0..2` uses exact 3x4 row-major world transform matching `VkTransformMatrixKHR`.
struct alignas(16) GpuStaticInstance {
    float world_row0[4]{1, 0, 0, 0};    // +0x00: World 3x4 row 0 (X)
    float world_row1[4]{0, 1, 0, 0};    // +0x10: World 3x4 row 1 (Y)
    float world_row2[4]{0, 0, 1, 0};    // +0x20: World 3x4 row 2 (Z)
    float sphere_xyz_r[4]{0, 0, 0, 0};  // +0x30: World bounding sphere `(cx, cy, cz, r)`
    float aabb_min[3]{0, 0, 0};         // +0x40: Tight world AABB min (exact frustum & Tier 2 Hi-Z)
    uint32_t mesh_id{kInvalidMeshId};   // +0x4c: Index into `GpuStaticMeshHot[]` / `GpuStaticMeshCold[]`
    float aabb_max[3]{0, 0, 0};         // +0x50: Tight world AABB max
    uint32_t flags{0};                  // +0x5c: `kInstFlag*` bitmask
    uint64_t draw_mask64{0};            // +0x60: Entity `drawMask64` (`+0x20`)
    uint32_t draw_group_slot{0};        // +0x68: Interned index into `GpuDrawGroupEntry[]` (`0` = always visible)
    uint32_t entity_slot{0};            // +0x6c: Index into `EntityLiveState[]` (active + single-LOD check)
    uint32_t chunk_gen{0};              // +0x70: Generation tag matching `GpuStaticMeshHot::chunk_gen`
    uint32_t lod_level{0};              // +0x74: Pre-copied `GpuStaticMeshHot::lod_level` (`0, 1, 2`)
    uint32_t bucket_id{0};              // +0x78: Pre-copied `GpuStaticMeshHot::bucket_id` (`0..3`)
    uint32_t entity_gen{0};             // +0x7c: Generation tag matching `EntityLiveState` bits `[8..31]`
};
static_assert(sizeof(GpuStaticInstance) == 128u, "GpuStaticInstance must be exactly 128 bytes");
static_assert(offsetof(GpuStaticInstance, world_row0) == 0x00u);
static_assert(offsetof(GpuStaticInstance, sphere_xyz_r) == 0x30u);
static_assert(offsetof(GpuStaticInstance, aabb_min) == 0x40u);
static_assert(offsetof(GpuStaticInstance, mesh_id) == 0x4cu);
static_assert(offsetof(GpuStaticInstance, aabb_max) == 0x50u);
static_assert(offsetof(GpuStaticInstance, flags) == 0x5cu);
static_assert(offsetof(GpuStaticInstance, draw_mask64) == 0x60u);
static_assert(offsetof(GpuStaticInstance, draw_group_slot) == 0x68u);
static_assert(offsetof(GpuStaticInstance, entity_slot) == 0x6cu);
static_assert(offsetof(GpuStaticInstance, chunk_gen) == 0x70u);
static_assert(offsetof(GpuStaticInstance, lod_level) == 0x74u);
static_assert(offsetof(GpuStaticInstance, bucket_id) == 0x78u);
static_assert(offsetof(GpuStaticInstance, entity_gen) == 0x7cu);

/// Interned 256-bit Bloodborne `mapDrawGroup[8]` room/area visibility mask (32 B).
struct alignas(16) GpuDrawGroupEntry {
    uint32_t words[8]{0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                      0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
};
static_assert(sizeof(GpuDrawGroupEntry) == 32u, "GpuDrawGroupEntry must be 32 bytes");

/// Batched culling view input for `shadow_cull.comp` (`CullView[N]`, 208 B).
/// One compute dispatch culls up to `kMaxCullViewsPerBatch` views (e.g. 6 cubemap faces or 4 CSM cascades).
struct alignas(16) GpuShadowCullView {
    float frustum_planes[6][4]{};      // +0x00 (96 B): 6 inward-pointing world frustum planes
    float light_pos_range[4]{};        // +0x60 (16 B): xyz = light world pos, w = range (<= 0 for ortho CSM)
    uint32_t active_draw_group[8]{};   // +0x70 (32 B): 256-bit active Map DrawGroup mask
    uint64_t vis_mask64{0};            // +0x90 (8 B):  Bloodborne dual-32-bit pass visMask64
    uint32_t view_flags{0};            // +0x98 (4 B):  `kCullViewFlag*`
    float min_angular_rad{0.0f};       // +0x9c (4 B):  Conservative sub-texel cull threshold (0 on 512px/CSM)
    uint32_t max_draws_per_bucket{0};  // +0xa0 (4 B):  Capacity clamp per `(view, bucket)`
    uint32_t output_view_idx{0};       // +0xa4 (4 B):  View slot index `[0 .. view_count-1]` in batch buffers
    float local_cull_scale_sq{0.0f};   // +0xa8 (4 B):  Matches `tc.localCullScaleSq` when `FilterLocalBit0` set
    int32_t global_lod_bias{0};        // +0xac (4 B):  Live `*(int32_t*)0x5587d20` global LOD bias
    float lod_cam_xyz_dist_scale[4]{0.0f, 0.0f, 0.0f, 1.0f}; // +0xb0 (16 B): xyz = main cam pos, w = cam_dist_scale
    float lod_dist_scale{1.0f};        // +0xc0 (4 B):  User draw-distance LOD multiplier (1.0f = 1:1 parity)
    float draw_dist_scale{1.0f};       // +0xc4 (4 B):  User maxDrawDist multiplier (1.0f = 1:1 parity)
    uint32_t pad_c8[2]{0, 0};          // +0xc8 (8 B)
};
static_assert(sizeof(GpuShadowCullView) == 208u, "GpuShadowCullView must be 208 bytes");

/// Combined CPU 1 -> CPU 3 view submission POD (304 B): culling view + camera-relative ViewProj.
struct alignas(16) ShadowMdiViewSubmit {
    GpuShadowCullView cull{};     // +0x00 (208 B)
    float vp_row0[4]{};           // +0xD0 (16 B): camera-relative ViewProj row 0
    float vp_row1[4]{};           // +0xE0 (16 B): camera-relative ViewProj row 1
    float vp_row2[4]{};           // +0xF0 (16 B): camera-relative ViewProj row 2
    float vp_row3[4]{};           // +0x100 (16 B): proj row 3
    float eye_inv_far[4]{};       // +0x110 (16 B): xyz = eye/light world pos, w = 1.0 / farZ
    uint32_t viewport_dim{512u};  // +0x120
    uint32_t pass_kind{0u};       // +0x124: 0 = LocalShadow (VSM/PCSS), 1 = CSM Depth-Only
    float depth_bias_const{0.0f}; // +0x128
    float depth_bias_slope{0.0f}; // +0x12C
};
static_assert(sizeof(ShadowMdiViewSubmit) == 304u, "ShadowMdiViewSubmit must be exactly 304 bytes");
static_assert(offsetof(ShadowMdiViewSubmit, vp_row0) == 0xD0u);
static_assert(offsetof(ShadowMdiViewSubmit, eye_inv_far) == 0x110u);
static_assert(offsetof(ShadowMdiViewSubmit, viewport_dim) == 0x120u);

/// Deterministic per-`pass_kind` circular ring of batched shadow culling views (`CullView[N]`).
/// Separates `active_batch_id[0]` (LocalShadow) from `active_batch_id[1]` (CsmDepth) so interleaved
/// CPU 1 Local Shadow and CSM submissions never split each other's batches, supports explicit CPU 1
/// `Seal()` / `SealActiveByKind()` once all faces/cascades of a pass are enqueued, and keeps a
/// non-blocking `TryFetch()` fallback seal so partial frames / mid-frame flushes never stall.
template <uint32_t kSlots = 128u>
struct ShadowCullBatchRing {
    static_assert((kSlots & (kSlots - 1u)) == 0u && kSlots >= 4u,
                  "ShadowCullBatchRing kSlots must be a power of two >= 4");
    static constexpr uint32_t kSlotCount = kSlots;

    struct Slot {
        uint32_t batch_id{0u};
        uint32_t frame_id{0u};
        uint32_t pass_kind{0u};
        uint32_t view_count{0u};
        bool sealed{false};
        bool entity_states_valid{false};
        std::array<ShadowMdiViewSubmit, kMaxCullViewsPerBatch> views{};
        std::vector<uint32_t> entity_states_snap{};
    };

    std::array<Slot, kSlots> slots{};
    std::array<uint32_t, 2> active_batch_id{0u, 0u};
    uint32_t next_batch_id{1u};

    static constexpr uint32_t NormalizeKind(uint32_t pass_kind) noexcept {
        return (pass_kind == 1u) ? 1u : 0u;
    }

    static void CaptureEntityStatesToSlot(Slot& slot, const std::atomic<uint32_t>* live_states,
                                          uint32_t live_hw) noexcept {
        if (live_states == nullptr) {
            return;
        }
        const uint32_t clamped_hw = std::min<uint32_t>(live_hw, kMaxStaticMeshEntities);
        slot.entity_states_snap.resize(clamped_hw);
        for (uint32_t i = 0u; i < clamped_hw; ++i) {
            slot.entity_states_snap[i] = live_states[i].load(std::memory_order_acquire);
        }
        slot.entity_states_valid = true;
    }

    bool Enqueue(uint32_t frame_id, const ShadowMdiViewSubmit& view, uint32_t& out_batch_id,
                 uint32_t& out_view_idx, const std::atomic<uint32_t>* live_states = nullptr,
                 uint32_t live_hw = 0u) noexcept {
        out_batch_id = 0u;
        out_view_idx = 0u;
        const uint32_t kind = NormalizeKind(view.pass_kind);
        Slot* slot = nullptr;
        const uint32_t cur_active = active_batch_id[kind];
        if (cur_active != 0u) {
            auto& cand = slots[cur_active & (kSlots - 1u)];
            if (!cand.sealed && cand.batch_id == cur_active && cand.frame_id == frame_id &&
                cand.pass_kind == kind && cand.view_count < kMaxCullViewsPerBatch) {
                slot = &cand;
            }
        }
        if (slot == nullptr) {
            uint32_t bid = next_batch_id++;
            if (bid == 0u) {
                bid = next_batch_id++;
            }
            active_batch_id[kind] = bid;
            slot = &slots[bid & (kSlots - 1u)];
            slot->batch_id = bid;
            slot->frame_id = frame_id;
            slot->pass_kind = kind;
            slot->view_count = 0u;
            slot->sealed = false;
            slot->entity_states_valid = false;
            slot->entity_states_snap.clear();
        }
        const uint32_t vidx = slot->view_count++;
        slot->views[vidx] = view;
        slot->views[vidx].pass_kind = kind;
        slot->views[vidx].cull.output_view_idx = vidx;
        CaptureEntityStatesToSlot(*slot, live_states, live_hw);
        out_batch_id = slot->batch_id;
        out_view_idx = vidx;
        return true;
    }

    bool Seal(uint32_t batch_id, const std::atomic<uint32_t>* live_states = nullptr,
              uint32_t live_hw = 0u) noexcept {
        if (batch_id == 0u) {
            return false;
        }
        auto& slot = slots[batch_id & (kSlots - 1u)];
        if (slot.batch_id != batch_id) {
            return false;
        }
        if (!slot.sealed) {
            CaptureEntityStatesToSlot(slot, live_states, live_hw);
        }
        slot.sealed = true;
        const uint32_t kind = NormalizeKind(slot.pass_kind);
        if (active_batch_id[kind] == batch_id) {
            active_batch_id[kind] = 0u;
        }
        return true;
    }

    bool SealActiveByKind(uint32_t pass_kind, const std::atomic<uint32_t>* live_states = nullptr,
                          uint32_t live_hw = 0u) noexcept {
        const uint32_t kind = NormalizeKind(pass_kind);
        const uint32_t bid = active_batch_id[kind];
        if (bid == 0u) {
            return false;
        }
        active_batch_id[kind] = 0u;
        auto& slot = slots[bid & (kSlots - 1u)];
        if (slot.batch_id == bid) {
            if (!slot.sealed) {
                CaptureEntityStatesToSlot(slot, live_states, live_hw);
            }
            slot.sealed = true;
            return true;
        }
        return false;
    }

    bool TryFetch(uint32_t batch_id, std::vector<ShadowMdiViewSubmit>& out_views,
                  std::vector<uint32_t>* out_entity_states = nullptr,
                  bool* out_entity_states_valid = nullptr) {
        out_views.clear();
        if (out_entity_states) {
            out_entity_states->clear();
        }
        if (out_entity_states_valid) {
            *out_entity_states_valid = false;
        }
        if (batch_id == 0u) {
            return false;
        }
        auto& slot = slots[batch_id & (kSlots - 1u)];
        if (slot.batch_id != batch_id || slot.view_count == 0u) {
            return false;
        }
        // Non-blocking partial-frame / mid-frame flush guard: if CPU 3 fetches an unsealed batch,
        // seal it immediately so any late enqueues cleanly open a fresh batch without stalling or
        // mutating already-fetched views.
        if (!slot.sealed) {
            slot.sealed = true;
            const uint32_t kind = NormalizeKind(slot.pass_kind);
            if (active_batch_id[kind] == batch_id) {
                active_batch_id[kind] = 0u;
            }
        }
        out_views.assign(slot.views.begin(), slot.views.begin() + slot.view_count);
        if (out_entity_states && slot.entity_states_valid) {
            *out_entity_states = slot.entity_states_snap;
            if (out_entity_states_valid) {
                *out_entity_states_valid = true;
            }
        }
        return true;
    }
};

/// Exact layout match for `VkDrawIndexedIndirectCommand` (20 B).
struct GpuIndirectDrawCmd {
    uint32_t index_count{0};
    uint32_t instance_count{0};
    uint32_t first_index{0};
    int32_t vertex_offset{0};
    uint32_t first_instance{0};
};
static_assert(sizeof(GpuIndirectDrawCmd) == 20u, "GpuIndirectDrawCmd must match VkDrawIndexedIndirectCommand");

/// Compact per-entity cold G-Buffer SSBO record (48 B, indexed by `entity_slot`).
/// Allocated lazily ONLY when `BB_GPU_GBUF_MDI != 0` (`16384 * 48 B = 768 KiB`; `0 B` when Off).
/// Never read by Tier 1 shadow culling/vertex shaders; keeps `GpuStaticInstance` strictly 128 B!
inline constexpr uint32_t kEntityGbufFlagHasDol1 = 1u << 0;
inline constexpr uint32_t kEntityGbufFlagHasDol2 = 1u << 1;
inline constexpr uint32_t kEntityGbufFlagHasLmTint = 1u << 2;
inline constexpr uint32_t kEntityGbufFlagValid = 1u << 3;
inline constexpr uint32_t kEntityGbufFlagPureStep32 = 1u << 4;
inline constexpr uint32_t kEntityGbufFlagPureAll = kEntityGbufFlagPureStep32;
inline constexpr uint32_t kEntityGbufFlagInRtGbufTable = 1u << 5;

struct alignas(16) GpuStaticEntityGbufCold {
    float lm_uv_scale_off[4]{1.0f, 1.0f, 0.0f, 0.0f}; // +0x00 (16 B): vs_9da6aacb ssbo_8[d7+12..15]
    float lm_tint_amb[4]{1.0f, 1.0f, 1.0f, 0.0f};     // +0x10 (16 B): xyz=DOL tint (PS CB0), w=amb_w (0.0f default per kModelDrawParam160Defaults)
    uint16_t dol1_slot{0xFFFFu};                      // +0x20 (2 B): Set 2 tex slot (0xFFFF = use material slot 10)
    uint16_t dol2_slot{0xFFFFu};                      // +0x22 (2 B): Set 2 tex slot (0xFFFF = use material slot 11)
    uint32_t mat_id_u8{0u};                           // +0x24 (4 B): G-Buffer RT3.w lighting/probe ID [0..255]
    float inst_alpha{1.0f};                           // +0x28 (4 B): item_env+0xec instance alpha
    uint32_t flags{0u};                               // +0x2c (4 B): `kEntityGbufFlag*`
};
static_assert(sizeof(GpuStaticEntityGbufCold) == 48u, "GpuStaticEntityGbufCold must be exactly 48 bytes");
static_assert(offsetof(GpuStaticEntityGbufCold, lm_uv_scale_off) == 0x00u);
static_assert(offsetof(GpuStaticEntityGbufCold, lm_tint_amb) == 0x10u);
static_assert(offsetof(GpuStaticEntityGbufCold, dol1_slot) == 0x20u);
static_assert(offsetof(GpuStaticEntityGbufCold, dol2_slot) == 0x22u);
static_assert(offsetof(GpuStaticEntityGbufCold, mat_id_u8) == 0x24u);
static_assert(offsetof(GpuStaticEntityGbufCold, inst_alpha) == 0x28u);
static_assert(offsetof(GpuStaticEntityGbufCold, flags) == 0x2cu);

/// Compact per-entity GPU LOD & distance culling descriptor (48 B, indexed by `entity_slot`).
/// Allocated lazily in `entity_lod_ssbo_` (`16384 * 48 B = 768 KiB`; `0 B` when MDI Off).
/// Preserves hot struct sizes (`GpuStaticMeshHot=64 B`, `GpuStaticInstance=128 B`) untouched!
/// Matches Bloodborne `LodEntry` (`0x1d42aa0` / `0x1d42ef0`) + `LOD_BANK` (`default_drawparam.parambnd.dcx`).
inline constexpr uint32_t kEntityLodFlagValid = 1u << 8;       ///< Box center/half_ext valid (identity axes)
inline constexpr uint32_t kEntityLodFlagHasParam = 1u << 9;    ///< Valid `LodBankRow` thresholds (0 -> rawLod=0)
inline constexpr uint32_t kEntityLodFlagHasMaxDist = 1u << 10; ///< Finite `max_draw_dist_sq` (0 -> unbounded `FLT_MAX`)
inline constexpr uint32_t kGpuLodDistCulled = 0xFFFFFFFFu;
inline constexpr float kEntityMaxDrawDistSqUnbounded = 3.402823466e+38f;

struct alignas(16) GpuStaticEntityLodDesc {
    float lod_box_center[3]{0.0f, 0.0f, 0.0f};          // +0x00 (12 B): LodEntry+0x50 world center
    float lv01_border{1e9f};                             // +0x0c (4 B):  LodBankRow+0x00 lv01_BorderDist
    float lod_box_half_ext[3]{0.0f, 0.0f, 0.0f};        // +0x10 (12 B): LodEntry+0x10 box half-extents
    float lv01_play{0.0f};                               // +0x1c (4 B):  LodBankRow+0x04 lv01_PlayDist
    float lv12_border{1e9f};                             // +0x20 (4 B):  LodBankRow+0x08 lv12_BorderDist
    float lv12_play{0.0f};                               // +0x24 (4 B):  LodBankRow+0x0c lv12_PlayDist
    float max_draw_dist_sq{kEntityMaxDrawDistSqUnbounded}; // +0x28 (4 B): FLT_MAX when unbounded
    uint32_t lod_bitmask_flags{1u};                      // +0x2c (4 B):  bits[0..2]=lodBitmask, bits[8..10]=kEntityLodFlag*
};
static_assert(sizeof(GpuStaticEntityLodDesc) == 48u, "GpuStaticEntityLodDesc must be exactly 48 bytes");
static_assert(offsetof(GpuStaticEntityLodDesc, lod_box_center) == 0x00u);
static_assert(offsetof(GpuStaticEntityLodDesc, lv01_border) == 0x0cu);
static_assert(offsetof(GpuStaticEntityLodDesc, lod_box_half_ext) == 0x10u);
static_assert(offsetof(GpuStaticEntityLodDesc, lv01_play) == 0x1cu);
static_assert(offsetof(GpuStaticEntityLodDesc, lv12_border) == 0x20u);
static_assert(offsetof(GpuStaticEntityLodDesc, lv12_play) == 0x24u);
static_assert(offsetof(GpuStaticEntityLodDesc, max_draw_dist_sq) == 0x28u);
static_assert(offsetof(GpuStaticEntityLodDesc, lod_bitmask_flags) == 0x2cu);

/// Pure CPU reference of `gbuf_cull.comp` / `shadow_cull.comp` GPU LOD selection & distance culling,
/// matching Bloodborne `LodEntry::UpdateLod` (`0x1d42ef0..0x1d4300d`) + `DispEntity`/`MapClusterB`
/// global LOD bias (`0x5587d20`) + `sub_21cfb30` (`0x21d3c0b`) `lodBitmask` fallback 1:1.
/// Returns `0`, `1`, or `2`, or `kGpuLodDistCulled` (`0xFFFFFFFFu`) when distance-culled.
[[nodiscard]] inline uint32_t EvaluateGpuLodAndDistCullCpu(
    const GpuStaticEntityLodDesc& ld, uint32_t estate, const float (&cam_pos)[3],
    float cam_dist_scale, int32_t global_lod_bias, float lod_dist_scale = 1.0f,
    float draw_dist_scale = 1.0f) noexcept {
    const uint32_t flags = ld.lod_bitmask_flags;
    if ((flags & kEntityLodFlagValid) == 0u) {
        return estate & 3u;
    }
    const float ex = std::max(std::fabs(cam_pos[0] - ld.lod_box_center[0]) - ld.lod_box_half_ext[0], 0.0f);
    const float ey = std::max(std::fabs(cam_pos[1] - ld.lod_box_center[1]) - ld.lod_box_half_ext[1], 0.0f);
    const float ez = std::max(std::fabs(cam_pos[2] - ld.lod_box_center[2]) - ld.lod_box_half_ext[2], 0.0f);
    const float dist_sq = ex * ex + ey * ey + ez * ez;

    if ((flags & kEntityLodFlagHasMaxDist) != 0u && ld.max_draw_dist_sq < 1e30f) {
        const float ds = std::max(draw_dist_scale, 0.001f);
        if (dist_sq > ld.max_draw_dist_sq * (ds * ds)) {
            return kGpuLodDistCulled;
        }
    }

    uint32_t raw_lod = 0u;
    if ((flags & kEntityLodFlagHasParam) != 0u) {
        const float eff_dist =
            std::sqrt(dist_sq) * cam_dist_scale / std::max(lod_dist_scale, 0.001f);
        const uint32_t prev_lod = UnpackEntityRawLod(estate);
        if (prev_lod == 1u) {
            if (eff_dist < ld.lv01_border - ld.lv01_play) {
                raw_lod = 0u;
            } else if (eff_dist < ld.lv12_border + ld.lv12_play) {
                raw_lod = 1u;
            } else {
                raw_lod = 2u;
            }
        } else if (prev_lod == 0u) {
            if (eff_dist < ld.lv01_border + ld.lv01_play) {
                raw_lod = 0u;
            } else if (eff_dist < ld.lv12_border) {
                raw_lod = 1u;
            } else {
                raw_lod = 2u;
            }
        } else {
            if (eff_dist < ld.lv01_border) {
                raw_lod = 0u;
            } else if (eff_dist < ld.lv12_border - ld.lv12_play) {
                raw_lod = 1u;
            } else {
                raw_lod = 2u;
            }
        }
    }

    const int32_t biased = std::clamp(static_cast<int32_t>(raw_lod) + global_lod_bias, 0, 2);
    return ResolveModelLod(static_cast<uint8_t>(biased), flags & 7u);
}

/// Single-view main-camera culling input for `gbuf_cull.comp` (288 B, scalarBlockLayout).
struct alignas(16) GpuGbufCullView {
    float frustum_planes[6][4]{};      // +0x00 (96 B): 6 inward-pointing world frustum planes
    float eye_xyz_near_sq[4]{};        // +0x60 (16 B): xyz = camera world pos, w = Early-Z near dist^2 (256.0)
    uint32_t active_draw_group[8]{};   // +0x70 (32 B): 256-bit active Map DrawGroup mask
    uint64_t vis_mask64{0};            // +0x90 (8 B):  Main scene 0x3e dual-32-bit visMask64
    uint32_t view_flags{0};            // +0x98 (4 B):  `kGbufCullFlag*`
    uint32_t max_draws_per_bucket{0};  // +0x9c (4 B):  Per-bucket draw capacity clamp
    uint32_t bucket_enable_mask{0};    // +0xa0 (4 B):  Bitmask of enabled `GbufPsoBucket` (bits 1..4)
    float cam_dist_scale{1.0f};        // +0xa4 (4 B):  Live StageRend+0x50+0x150 FOV/res LOD scale
    int32_t global_lod_bias{0};        // +0xa8 (4 B):  Live *(int32_t*)0x5587d20 global LOD bias
    float lod_dist_scale{1.0f};        // +0xac (4 B):  User draw-distance LOD multiplier (1.0f = 1:1 parity)
    // Module 4 Step 4.1: Two-Phase Forward-Z Max-Z Hi-Z culling parameters (filled by VkGbufMdiPass).
    float hiz_vp_row0[4]{};            // +0xb0 (16 B)
    float hiz_vp_row1[4]{};            // +0xc0 (16 B)
    float hiz_vp_row2[4]{};            // +0xd0 (16 B)
    float hiz_vp_row3[4]{};            // +0xe0 (16 B)
    float hiz_eye_xyz_valid[4]{};      // +0xf0 (16 B): xyz = Hi-Z camera world pos, w = 1.0 active / 0.0 skip
    uint32_t hiz_dims_mips[4]{};       // +0x100 (16 B): mip0_w, mip0_h, max_mip, phase_flags
    // Module 4 Step 4.2: LodManager main-camera world pos + draw_dist_scale (1.0f = 1:1 parity).
    float lod_cam_xyz_draw_scale[4]{0.0f, 0.0f, 0.0f, 1.0f}; // +0x110 (16 B)
};
static_assert(sizeof(GpuGbufCullView) == 288u, "GpuGbufCullView must be exactly 288 bytes");
static_assert(offsetof(GpuGbufCullView, eye_xyz_near_sq) == 0x60u);
static_assert(offsetof(GpuGbufCullView, active_draw_group) == 0x70u);
static_assert(offsetof(GpuGbufCullView, vis_mask64) == 0x90u);
static_assert(offsetof(GpuGbufCullView, bucket_enable_mask) == 0xa0u);
static_assert(offsetof(GpuGbufCullView, cam_dist_scale) == 0xa4u);
static_assert(offsetof(GpuGbufCullView, global_lod_bias) == 0xa8u);
static_assert(offsetof(GpuGbufCullView, lod_dist_scale) == 0xacu);
static_assert(offsetof(GpuGbufCullView, hiz_vp_row0) == 0xb0u);
static_assert(offsetof(GpuGbufCullView, hiz_eye_xyz_valid) == 0xf0u);
static_assert(offsetof(GpuGbufCullView, hiz_dims_mips) == 0x100u);
static_assert(offsetof(GpuGbufCullView, lod_cam_xyz_draw_scale) == 0x110u);

inline constexpr uint32_t kGbufMdiActiveBucketMask =
    (1u << 1u) | (1u << 2u) | (1u << 3u) | (1u << 4u); // 1L | 2LAlb | 2LFull | Cutout1L
inline constexpr uint32_t kGbufMdiStep32BucketMask = (1u << 1u) | (1u << 2u); // Legacy Step 3.2 mask
inline constexpr uint32_t kGbufMdiAllAuditBucketMask = kGbufMdiActiveBucketMask;

// `GbufMdiFrameSubmit::flags` bits.
inline constexpr uint32_t kGbufFrameFlagDryRunAudit = 1u << 0;
inline constexpr uint32_t kGbufFrameFlagActiveRender = 1u << 1;

[[nodiscard]] constexpr bool IsGbufActiveRenderBucket(uint8_t pso_bucket_id) noexcept {
    return pso_bucket_id >= 1u && pso_bucket_id <= 4u;
}

[[nodiscard]] constexpr bool IsGbufStep32RenderBucket(uint8_t pso_bucket_id) noexcept {
    return pso_bucket_id == 1u || pso_bucket_id == 2u;
}

/// Per-frame GPU UBO (`Set 0, binding 5`, `std140`, 128 B) read by `gbuf_mdi.vert`,
/// `gbuf_mdi_depth.vert` & `gbuf_mdi_{1l,2l_alb,2l_full,cutout_1l}.frag`. Ring-buffered across
/// `kGbufMdiCullRingSlots` (zero CPU/GPU race). `screen_size_pad.z` carries raw `mip_lod_bias`
/// (`0.0` at native, negative when DLSS/FSR/XeSS upscaler is active) for implicit `texture()`.
struct alignas(16) GpuGbufFrameUbo {
    float vp_row0[4]{};                        // +0x00 (16 B)
    float vp_row1[4]{};                        // +0x10 (16 B)
    float vp_row2[4]{};                        // +0x20 (16 B)
    float vp_row3[4]{};                        // +0x30 (16 B)
    float eye_xyz_pad[4]{};                    // +0x40 (16 B): xyz = camera world pos
    float gparam_lm[4]{};                      // +0x50 (16 B): {pow_min, dir_bias, pow_exp, int_scale}
    float default_lm_tint_spec[4]{1, 1, 1, 1}; // +0x60 (16 B): {def_tint.rgb, global_spec_scale}
    float screen_size_pad[4]{1920, 1080, 0, 0};// +0x70 (16 B): {w, h, mip_lod_bias, 0}
};
static_assert(sizeof(GpuGbufFrameUbo) == 128u, "GpuGbufFrameUbo must be exactly 128 bytes");
static_assert(offsetof(GpuGbufFrameUbo, eye_xyz_pad) == 0x40u);
static_assert(offsetof(GpuGbufFrameUbo, gparam_lm) == 0x50u);
static_assert(offsetof(GpuGbufFrameUbo, default_lm_tint_spec) == 0x60u);
static_assert(offsetof(GpuGbufFrameUbo, screen_size_pad) == 0x70u);

/// CPU 1 (`passId == 0x3e`) -> CPU 3 (`VkGbufMdiPass`) main-scene frame submission POD (480 B).
struct alignas(16) GbufMdiFrameSubmit {
    GpuGbufCullView cull{};                    // +0x000 (288 B)
    float vp_row0[4]{};                        // +0x120 (16 B): camera-relative ViewProj (incl. TAA jitter)
    float vp_row1[4]{};                        // +0x130 (16 B)
    float vp_row2[4]{};                        // +0x140 (16 B)
    float vp_row3[4]{};                        // +0x150 (16 B)
    float inv_proj_row0[4]{};                  // +0x160 (16 B): pass_ctx+0x15d0 dw 20..35
    float inv_proj_row1[4]{};                  // +0x170 (16 B)
    float inv_proj_row2[4]{};                  // +0x180 (16 B)
    float inv_proj_row3[4]{};                  // +0x190 (16 B)
    float gparam_lm[4]{};                      // +0x1A0 (16 B): {lm_spec_pow_min, lm_dir_bias, lm_spec_pow_exp, lm_intensity_scale}
    float default_lm_tint_spec[4]{1, 1, 1, 1}; // +0x1B0 (16 B): {def_tint.rgb, global_spec_scale}
    float screen_size[2]{1920.0f, 1080.0f};    // +0x1C0 (8 B):  pass_ctx+0x15d0 dw 4..5
    uint32_t frame_id{0u};                     // +0x1C8 (4 B)
    uint32_t stencil_ref{0x09u};               // +0x1Cc (4 B):  G-Buffer stencil reference (default 0x09)
    uint32_t pass_id{0x3eu};                   // +0x1D0 (4 B)
    uint32_t view_idx{0u};                     // +0x1D4 (4 B)
    uint32_t flags{0u};                        // +0x1D8 (4 B)
    uint32_t pad_1dc{0u};                      // +0x1Dc (4 B)
};
static_assert(sizeof(GbufMdiFrameSubmit) == 480u, "GbufMdiFrameSubmit must be exactly 480 bytes");
static_assert(offsetof(GbufMdiFrameSubmit, vp_row0) == 0x120u);
static_assert(offsetof(GbufMdiFrameSubmit, gparam_lm) == 0x1A0u);
static_assert(offsetof(GbufMdiFrameSubmit, frame_id) == 0x1C8u);

// ============================================================================
// CPU 1 (`dantelion_gx`) -> CPU 3 (`GpuStaticMeshRegistry`) Registration PODs
// ============================================================================

struct StaticSubmeshRegDesc {
    uint64_t vb_va{0};             ///< Guest GPU VA of primary VB (`vbGpuObj->gpuBaseAddr + byteOff`)
    uint64_t vb2_va{0};            ///< Guest GPU VA of optional 2nd VB stream (for Tier 2)
    uint64_t ib_va{0};             ///< Guest GPU VA of IB (`ibGpuObj->gpuBaseAddr`)
    uint32_t ib_first_idx{0};      ///< `baseStartIndex + subStartIndex` inside `ib_va`
    uint32_t index_count{0};       ///< TriangleList index count
    int32_t vertex_offset{0};      ///< Base vertex (`sharedBaseVertex` / `vbEntry+0x6c`)
    uint32_t max_vertex{0};        ///< `vbEntry+0x7c` vertex count (for RT BLAS)
    uint32_t submesh_idx{0};       ///< Submesh index inside parent `GXModelMeshResource`
    uint32_t flver_mat_flags{0};   ///< Raw `resolvedMat + 0x18` flags
    uint16_t vb_stride{0};         ///< Primary VB stride in bytes
    uint16_t vb2_stride{0};        ///< Optional 2nd VB stride in bytes
    uint16_t pos_offset{0};        ///< Position byte offset (`0` for Float3)
    uint16_t normal_offset{0};     ///< Compressed normal byte offset (Tier 2 & RT)
    uint16_t tangent_offset{0};    ///< Compressed tangent byte offset (Tier 2)
    uint16_t uv0_offset{0};        ///< UV0 byte offset (Tier 2)
    uint16_t uv1_offset{0};        ///< UV1 byte offset (Tier 2)
    uint16_t tan1_offset{0};       ///< Optional 2nd tangent byte offset (Tier 2 2-layer blend)
    uint8_t normal_fmt{0};         ///< Compressed normal format ID (GXVertexElement +0x08)
    uint8_t uv_fmt{0};             ///< Compressed UV format ID (GXVertexElement +0x08)
    uint8_t lod_level{0};          ///< FLVER FaceSet LOD (`0, 1, 2`)
    uint8_t is_u32_index{0};       ///< 0 = R16_UINT (`0x39`), 1 = R32_UINT (`0x2a`)
    uint8_t cull_mode{2};          ///< 0 = CullNone, 1 = CullFront, 2 = CullBack
    uint8_t is_alpha_test{0};      ///< 1 if cutout/alpha-test material
    uint8_t is_shadow_caster{1};   ///< 1 if shadow permutation exists
    uint8_t has_custom_world{0};   ///< 1 if rigid singleBone != rootSlot uses custom_world_row0..2
    uint8_t color_offset{0xFFu};   ///< Vertex color byte offset (0xFF = absent)
    uint8_t pso_bucket_id{0};      ///< Tier 2 `GbufPsoBucket` (0=Fallback, 1=1L, 2=2LAlb, 3=2LFull, 4=Cutout)
    uint8_t gbuf_fallback_reason{0}; ///< Tier 2 `GbufFallbackReason` when pso_bucket_id == 0
    uint8_t mat_flags_extra{0};    ///< Bit 0=Lightmap, 1=EnvMap, 2=TwoLayer, 3=DetailBump, 4=Emissive
    uint32_t mat_key_hash{0};      ///< Deterministic `GXFlverMaterial` identity + CB hash
    float local_aabb_min[3]{0, 0, 0};
    float local_aabb_max[3]{0, 0, 0};
    float custom_world_row0[4]{1, 0, 0, 0};
    float custom_world_row1[4]{0, 1, 0, 0};
    float custom_world_row2[4]{0, 0, 1, 0};
    float mat_cb_reg0[4]{1, 1, 1, 0};      ///< {diffuse_tint.rgb, alpha_pass} from flverMat+0x128
    float mat_cb_reg1[4]{1, 1, 1, 0};      ///< {spec_tint.rgb, gloss_raw * 0.00390625f} from flverMat+0x128
    float mat_uv_scale01[4]{1, 1, 1, 1};   ///< {diff0_sx, diff0_sy, diff1_sx, diff1_sy} from resolvedMat+0xb0
    float mat_uv_scale23[4]{1, 1, 1, 1};   ///< {norm0_sx, norm0_sy, mask_sx, mask_sy} from resolvedMat+0xb0
    float mat_extra_params[4]{0, 0, 0, 0}; ///< {subsurf_scale, mask_scale, mask_offset, dither_scale}
    float mat_alpha_ref{0.0f};             ///< cbData[20] alpha_ref (cutout; 0.0f for opaque)
    float mat_pad0{0.0f};
    uint64_t tex_guest_addrs[12]{};      ///< Sealed real GPU texture base VAs (from CGShaderResourceView T#)
    uint16_t tex_srgb_mask{0};           ///< Bit i = 1 if tex_guest_addrs[i] uses Gcn::NumberFormat::Srgb
    uint16_t tex_present_mask{0};        ///< Bit i = 1 if material explicitly binds texture slot i
    uint32_t tex_sampler_wrap_pack{0};   ///< 4 x 2-bit immutable sampler slots [0..3] (base/layer2/detail/lightmap)
};

struct StaticEntityRegHeader {
    uint64_t node_ptr{0};          ///< Guest `pNode` identity (`SprjFD4ModelDispEntity` / `MapClusterA/B`)
    uint64_t model_res_ptr{0};     ///< Guest `GXModelMeshResource*`
    uint64_t draw_mask64{0};       ///< Entity `drawMask64` (`+0x20`)
    uint32_t draw_group[8]{0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
                           0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu};
    float world_row0[4]{1, 0, 0, 0};
    float world_row1[4]{0, 1, 0, 0};
    float world_row2[4]{0, 0, 1, 0};
    float world_aabb_min[3]{0, 0, 0};
    float world_aabb_max[3]{0, 0, 0};
    uint32_t entity_slot{kInvalidEntitySlot};
    uint32_t entity_gen{0};
    uint32_t entity_flags{0};      ///< `kInstFlag*`
    uint32_t lod_bitmask{1u};      ///< `model->lodBitmask` (`+0xb4`)
    uint8_t entity_class{0};       ///< `StaticEntityClass`
    uint8_t initial_lod{0};        ///< Resolved initial LOD (`0, 1, 2`)
    uint16_t fallback_submesh_count{0};
    uint16_t total_submesh_count{0};
    uint16_t wind_or_skin_submeshes{0};
    uint16_t cutout_gbuf_submeshes{0}; ///< Rigid 1-layer cutout submeshes eligible for Tier 2 AlphaCutout1L
    uint16_t bone_obj_fb_submeshes{0}; ///< Multi-bone / mixed-<Obj fallback submeshes (excluded from map static %)
    uint16_t gbuf_hdr_pad0{0};
    // Tier 2 Static G-Buffer per-entity cold metadata (`d30` + `item_env`) & skip masks:
    uint64_t entity_dol_addrs[2]{0, 0}; ///< Per-entity DOL1/DOL2 GPU VA from d30+0xb0/+0xb8 (0 if absent)
    uint64_t gbuf_skip_mask_lo{0};      ///< Submesh indices 0..63 eligible for Tier 2 G-Buffer MDI
    uint64_t gbuf_skip_mask_hi{0};      ///< Submesh indices 64..127 eligible for Tier 2 G-Buffer MDI
    float lm_uv_scale_off[4]{1, 1, 0, 0};
    float lm_tint[3]{1, 1, 1};
    float amb_w{1.0f};
    float inst_alpha{1.0f};
    uint32_t mat_id_u8{0u};
    uint8_t entity_dol_srgb_mask{0u};
    uint8_t entity_gbuf_flags{0u};
    uint8_t gbuf_bucket_mask{0u};
    uint8_t initial_raw_lod{0u};
    // Module 4 Step 4.2: Sealed per-entity LodEntry / LodBankRow parameters (0x1d42aa0 / 0x1d42ef0).
    float lod_box_center[3]{0.0f, 0.0f, 0.0f};
    float lv01_border{1e9f};
    float lod_box_half_ext[3]{0.0f, 0.0f, 0.0f};
    float lv01_play{0.0f};
    float lv12_border{1e9f};
    float lv12_play{0.0f};
    float max_draw_dist_sq{kEntityMaxDrawDistSqUnbounded};
    uint32_t lod_desc_flags{0u};
};

[[nodiscard]] inline bool TransformLocalAabbToWorld(const float row0[4], const float row1[4],
                                                    const float row2[4], const float lmin[3],
                                                    const float lmax[3], float out_min[3],
                                                    float out_max[3]) noexcept {
    for (int i = 0; i < 3; ++i) {
        if (!std::isfinite(lmin[i]) || !std::isfinite(lmax[i]) || lmax[i] < lmin[i]) {
            return false;
        }
    }
    if (lmax[0] == lmin[0] && lmax[1] == lmin[1] && lmax[2] == lmin[2]) {
        return false; // Empty/unpopulated local AABB -> caller falls back to entity world AABB
    }
    const float cx = 0.5f * (lmin[0] + lmax[0]);
    const float cy = 0.5f * (lmin[1] + lmax[1]);
    const float cz = 0.5f * (lmin[2] + lmax[2]);
    const float ex = 0.5f * (lmax[0] - lmin[0]);
    const float ey = 0.5f * (lmax[1] - lmin[1]);
    const float ez = 0.5f * (lmax[2] - lmin[2]);
    const float* rows[3] = {row0, row1, row2};
    for (int i = 0; i < 3; ++i) {
        const float* r = rows[i];
        const float wc = r[0] * cx + r[1] * cy + r[2] * cz + r[3];
        const float we = std::fabs(r[0]) * ex + std::fabs(r[1]) * ey + std::fabs(r[2]) * ez;
        if (!std::isfinite(wc) || !std::isfinite(we)) {
            return false;
        }
        out_min[i] = wc - we;
        out_max[i] = wc + we;
    }
    return true;
}

// ============================================================================
// Pure CPU Coalescing Index Arena Sub-Allocator with `gpu_timeline` Quarantine
// ============================================================================

class IndexArenaAllocator {
public:
    struct Allocation {
        uint32_t first_index{0};
        uint32_t count{0};
        [[nodiscard]] explicit operator bool() const noexcept {
            return count != 0u;
        }
    };

    IndexArenaAllocator() = default;
    explicit IndexArenaAllocator(uint32_t total_capacity_indices) {
        Reset(total_capacity_indices);
    }

    void Reset(uint32_t total_capacity_indices) {
        capacity_ = total_capacity_indices;
        used_ = 0u;
        quarantined_ = 0u;
        reclaimed_slices_ = 0u;
        free_blocks_.clear();
        pending_frees_.clear();
        if (total_capacity_indices > 0u) {
            free_blocks_.push_back({0u, total_capacity_indices});
        }
    }

    [[nodiscard]] Allocation Allocate(uint32_t count, uint32_t alignment = 1u) {
        if (count == 0u || free_blocks_.empty()) {
            return {};
        }
        const uint32_t align = (alignment == 0u) ? 1u : alignment;
        // First-fit with alignment handling; fast and low-fragmentation when coalesced on reclaim.
        for (size_t i = 0; i < free_blocks_.size(); ++i) {
            const Block blk = free_blocks_[i];
            const uint32_t aligned_start = AlignUp(blk.offset, align);
            if (aligned_start < blk.offset) {
                continue; // overflow guard
            }
            const uint32_t pad = aligned_start - blk.offset;
            if (blk.count < pad || (blk.count - pad) < count) {
                continue;
            }
            const uint32_t tail_start = aligned_start + count;
            const uint32_t tail_count = (blk.offset + blk.count) - tail_start;

            if (pad > 0u && tail_count > 0u) {
                free_blocks_[i].count = pad;
                free_blocks_.insert(free_blocks_.begin() + static_cast<std::ptrdiff_t>(i + 1u),
                                    Block{tail_start, tail_count});
            } else if (pad > 0u) {
                free_blocks_[i].count = pad;
            } else if (tail_count > 0u) {
                free_blocks_[i] = Block{tail_start, tail_count};
            } else {
                free_blocks_.erase(free_blocks_.begin() + static_cast<std::ptrdiff_t>(i));
            }
            used_ += count;
            return Allocation{aligned_start, count};
        }
        return {};
    }

    /// Defers freeing `[first_index, first_index + count)` strictly until `retire_tick` completes on GPU.
    void DeferFree(uint32_t first_index, uint32_t count, uint64_t retire_tick) {
        if (count == 0u) {
            return;
        }
        if (used_ >= count) {
            used_ -= count;
        } else {
            used_ = 0u;
        }
        quarantined_ += count;
        pending_frees_.push_back(PendingFree{retire_tick, first_index, count});
    }

    /// Reclaims all quarantined slices whose GPU timeline tick satisfies `is_free(retire_tick)`.
    template <typename IsFreeFn>
    uint32_t Reclaim(IsFreeFn&& is_free) {
        uint32_t reclaimed_now = 0u;
        while (!pending_frees_.empty() && is_free(pending_frees_.front().retire_tick)) {
            const PendingFree pf = pending_frees_.front();
            pending_frees_.pop_front();
            if (quarantined_ >= pf.count) {
                quarantined_ -= pf.count;
            } else {
                quarantined_ = 0u;
            }
            InsertAndCoalesce(pf.first_index, pf.count);
            ++reclaimed_now;
            ++reclaimed_slices_;
        }
        return reclaimed_now;
    }

    [[nodiscard]] uint32_t Capacity() const noexcept {
        return capacity_;
    }
    [[nodiscard]] uint32_t UsedIndices() const noexcept {
        return used_;
    }
    [[nodiscard]] uint32_t QuarantinedIndices() const noexcept {
        return quarantined_;
    }
    [[nodiscard]] uint32_t FreeIndices() const noexcept {
        return (capacity_ >= used_ + quarantined_) ? (capacity_ - used_ - quarantined_) : 0u;
    }
    [[nodiscard]] size_t FreeBlockCount() const noexcept {
        return free_blocks_.size();
    }
    [[nodiscard]] uint64_t TotalReclaimedSlices() const noexcept {
        return reclaimed_slices_;
    }

private:
    struct Block {
        uint32_t offset{0};
        uint32_t count{0};
    };

    struct PendingFree {
        uint64_t retire_tick{0};
        uint32_t first_index{0};
        uint32_t count{0};
    };

    static constexpr uint32_t AlignUp(uint32_t v, uint32_t align) noexcept {
        return ((v + align - 1u) / align) * align;
    }

    void InsertAndCoalesce(uint32_t offset, uint32_t count) {
        auto it = std::lower_bound(
            free_blocks_.begin(), free_blocks_.end(), offset,
            [](const Block& b, uint32_t off) noexcept { return b.offset < off; });
        it = free_blocks_.insert(it, Block{offset, count});
        // Merge with next block if contiguous.
        if (auto next = it + 1; next != free_blocks_.end() && it->offset + it->count == next->offset) {
            it->count += next->count;
            free_blocks_.erase(next);
        }
        // Merge with previous block if contiguous.
        if (it != free_blocks_.begin()) {
            auto prev = it - 1;
            if (prev->offset + prev->count == it->offset) {
                prev->count += it->count;
                free_blocks_.erase(it);
            }
        }
    }

    uint32_t capacity_{0};
    uint32_t used_{0};
    uint32_t quarantined_{0};
    uint64_t reclaimed_slices_{0};
    std::vector<Block> free_blocks_;
    std::deque<PendingFree> pending_frees_;
};

// ============================================================================
// Pure CPU `<Map` Entity Exact-Placement + Geometry Fingerprint Index (CPU 3 Dedup)
// ============================================================================
// Prevents streaming zombie duplicates (same `<Map` building/tower staying registered in an old
// `entity_slot` on top of the freshly streamed replacement at identical world coordinates + submesh
// geometry -> Z-fighting / alien recycled DOL). Matches strictly on full `world_row0..2` + exact
// submesh count + sorted exact `(vb_base_va, ib_base_va, ib_first_idx, index_count, vertex_offset,
// lod_level, custom_world_hash)` tuples so two distinct objects at the same origin NEVER collide.
struct MapEntitySubmeshGeoKey {
    uint64_t vb_base_va{0u};
    uint64_t ib_base_va{0u};
    uint32_t ib_first_idx{0u};
    uint32_t index_count{0u};
    int32_t vertex_offset{0};
    uint8_t lod_level{0u};
    uint8_t pad0{0u};
    uint16_t pad1{0u};
    uint64_t custom_world_hash{0u};

    bool operator==(const MapEntitySubmeshGeoKey& o) const noexcept = default;
    bool operator<(const MapEntitySubmeshGeoKey& o) const noexcept {
        if (vb_base_va != o.vb_base_va) return vb_base_va < o.vb_base_va;
        if (ib_base_va != o.ib_base_va) return ib_base_va < o.ib_base_va;
        if (ib_first_idx != o.ib_first_idx) return ib_first_idx < o.ib_first_idx;
        if (index_count != o.index_count) return index_count < o.index_count;
        if (vertex_offset != o.vertex_offset) return vertex_offset < o.vertex_offset;
        if (lod_level != o.lod_level) return lod_level < o.lod_level;
        return custom_world_hash < o.custom_world_hash;
    }
};

[[nodiscard]] inline uint32_t CanonicalFloatBits(float f) noexcept {
    uint32_t bits = 0u;
    std::memcpy(&bits, &f, sizeof(bits));
    if (bits == 0x80000000u) {
        bits = 0u; // Normalize -0.0f -> +0.0f
    }
    return bits;
}

[[nodiscard]] inline uint64_t HashWorldRows3x4(const float r0[4], const float r1[4],
                                               const float r2[4]) noexcept {
    uint64_t h = 0xcbf29ce484222325ULL;
    const float* rows[3] = {r0, r1, r2};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c) {
            h ^= static_cast<uint64_t>(CanonicalFloatBits(rows[r][c]));
            h *= 0x100000001b3ULL;
        }
    }
    h ^= h >> 33u;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33u;
    return h;
}

struct MapEntityFingerprint {
    std::array<uint32_t, 12> world_bits{};
    std::vector<MapEntitySubmeshGeoKey> submeshes;
    uint64_t hash{0u};

    void Finalize(const float row0[4], const float row1[4], const float row2[4]) noexcept {
        for (int c = 0; c < 4; ++c) {
            world_bits[c + 0] = CanonicalFloatBits(row0[c]);
            world_bits[c + 4] = CanonicalFloatBits(row1[c]);
            world_bits[c + 8] = CanonicalFloatBits(row2[c]);
        }
        std::sort(submeshes.begin(), submeshes.end());
        uint64_t h = HashWorldRows3x4(row0, row1, row2);
        h ^= static_cast<uint64_t>(submeshes.size()) * 0x9e3779b97f4a7c15ULL;
        for (const auto& s : submeshes) {
            h ^= s.vb_base_va * 0xbf58476d1ce4e5b9ULL;
            h ^= s.ib_base_va * 0x94d049bb133111ebULL;
            h ^= (static_cast<uint64_t>(s.ib_first_idx) << 32u) | s.index_count;
            h ^= (static_cast<uint64_t>(static_cast<uint32_t>(s.vertex_offset)) << 8u) | s.lod_level;
            h ^= s.custom_world_hash;
            h ^= h >> 30u;
            h *= 0xbf58476d1ce4e5b9ULL;
        }
        h ^= h >> 27u;
        hash = (h != 0u) ? h : 1u;
    }

    bool operator==(const MapEntityFingerprint& o) const noexcept {
        return hash == o.hash && world_bits == o.world_bits && submeshes == o.submeshes;
    }
};

class MapEntityFingerprintIndex {
public:
    void Reset(uint32_t max_entities) {
        slot_fps_.clear();
        slot_fps_.resize(max_entities);
        slot_has_fp_.assign(max_entities, 0u);
        hash_to_slots_.clear();
    }

    void Erase(uint32_t eslot) noexcept {
        if (eslot >= slot_has_fp_.size() || slot_has_fp_[eslot] == 0u) {
            return;
        }
        const uint64_t h = slot_fps_[eslot].hash;
        slot_has_fp_[eslot] = 0u;
        slot_fps_[eslot].submeshes.clear();
        slot_fps_[eslot].hash = 0u;
        auto it = hash_to_slots_.find(h);
        if (it != hash_to_slots_.end()) {
            auto& vec = it->second;
            for (size_t i = 0; i < vec.size();) {
                if (vec[i] == eslot) {
                    vec[i] = vec.back();
                    vec.pop_back();
                } else {
                    ++i;
                }
            }
            if (vec.empty()) {
                hash_to_slots_.erase(it);
            }
        }
    }

    /// Registers `fp` for `eslot`. If another live `<Map` entity (`dup_eslot != eslot`) holds the
    /// exact same fingerprint, removes `dup_eslot` from the index, sets `out_dup_eslot = dup_eslot`,
    /// and returns `true` so the caller can immediately tombstone `dup_eslot`.
    bool RegisterOrFindDuplicate(uint32_t eslot, MapEntityFingerprint fp,
                                 uint32_t& out_dup_eslot) {
        out_dup_eslot = kInvalidEntitySlot;
        if (eslot >= slot_has_fp_.size() || fp.submeshes.empty() || fp.hash == 0u) {
            return false;
        }
        Erase(eslot);
        if (auto it = hash_to_slots_.find(fp.hash); it != hash_to_slots_.end()) {
            for (const uint32_t cand : it->second) {
                if (cand != eslot && cand < slot_has_fp_.size() && slot_has_fp_[cand] != 0u &&
                    slot_fps_[cand] == fp) {
                    out_dup_eslot = cand;
                    break;
                }
            }
        }
        if (out_dup_eslot != kInvalidEntitySlot) {
            Erase(out_dup_eslot);
        }
        const uint64_t h = fp.hash;
        slot_fps_[eslot] = std::move(fp);
        slot_has_fp_[eslot] = 1u;
        hash_to_slots_[h].push_back(eslot);
        return out_dup_eslot != kInvalidEntitySlot;
    }

    [[nodiscard]] size_t LiveTrackedCount() const noexcept {
        size_t n = 0u;
        for (const auto& [_, vec] : hash_to_slots_) {
            n += vec.size();
        }
        return n;
    }

private:
    std::vector<MapEntityFingerprint> slot_fps_;
    std::vector<uint8_t> slot_has_fp_;
    std::unordered_map<uint64_t, std::vector<uint32_t>> hash_to_slots_;
};

// ============================================================================
// Pure CPU Helpers for Wave 0 Hardening (P0-2, P0-5, P1-8, P1-9, P1-10)
// ============================================================================

/// Generic GPU-timeline quarantined slot pool (`inst_id`, `mesh_id`, `(entity_slot, gen)`).
/// Guarantees freed slots are NEVER reused before `is_free(retire_tick)` confirms GPU completion.
template <typename T>
class GpuQuarantinePool {
public:
    struct Entry {
        T value{};
        uint64_t retire_tick{0};
    };

    void Clear() noexcept {
        free_list_.clear();
        quarantined_.clear();
    }

    void DeferFree(const T& value, uint64_t retire_tick) {
        quarantined_.push_back(Entry{value, retire_tick});
    }

    template <typename IsFreeFn>
    size_t ReclaimCompleted(IsFreeFn&& is_free) {
        size_t reclaimed = 0u;
        while (!quarantined_.empty() && is_free(quarantined_.front().retire_tick)) {
            free_list_.push_back(quarantined_.front().value);
            quarantined_.pop_front();
            ++reclaimed;
        }
        return reclaimed;
    }

    template <typename IsFreeFn, typename OnReclaimFn>
    size_t ReclaimCompletedEach(IsFreeFn&& is_free, OnReclaimFn&& on_reclaim) {
        size_t reclaimed = 0u;
        while (!quarantined_.empty() && is_free(quarantined_.front().retire_tick)) {
            on_reclaim(quarantined_.front().value);
            quarantined_.pop_front();
            ++reclaimed;
        }
        return reclaimed;
    }

    [[nodiscard]] bool TryPop(T& out) noexcept {
        if (free_list_.empty()) {
            return false;
        }
        out = free_list_.back();
        free_list_.pop_back();
        return true;
    }

    [[nodiscard]] size_t FreeCount() const noexcept { return free_list_.size(); }
    [[nodiscard]] size_t QuarantinedCount() const noexcept { return quarantined_.size(); }

private:
    std::vector<T> free_list_;
    std::deque<Entry> quarantined_;
};

/// O(1) refcounted draw-group table with GPU-timeline quarantine GC (slot 0 permanently reserved
/// for canonical `0xFFFFFFFF` always-visible fallback).
struct DrawGroupKey {
    std::array<uint32_t, 8> words{};
    bool operator==(const DrawGroupKey& o) const noexcept = default;
};

struct DrawGroupKeyHash {
    size_t operator()(const DrawGroupKey& k) const noexcept {
        uint64_t h = 0xcbf29ce484222325ULL;
        for (uint32_t w : k.words) {
            h ^= static_cast<uint64_t>(w);
            h *= 0x100000001b3ULL;
        }
        return static_cast<size_t>(h ^ (h >> 33u));
    }
};

class StaticDrawGroupTable {
public:
    void Reset(uint32_t capacity = kMaxStaticDrawGroups) {
        capacity_ = std::max<uint32_t>(1u, capacity);
        entries_.assign(capacity_, GpuDrawGroupEntry{});
        refcounts_.assign(capacity_, 0u);
        key_to_slot_.clear();
        pool_.Clear();
        high_water_ = 1u;
        live_count_ = 1u;
        entries_[0] = GpuDrawGroupEntry{};
        refcounts_[0] = UINT32_MAX;
        DrawGroupKey k0{};
        k0.words.fill(0xFFFFFFFFu);
        key_to_slot_.emplace(k0, 0u);
    }

    uint32_t Acquire(const uint32_t (&words)[8], uint32_t& out_dirty_slot) {
        out_dirty_slot = UINT32_MAX;
        if (capacity_ == 0u) {
            Reset(kMaxStaticDrawGroups);
        }
        DrawGroupKey key{};
        std::memcpy(key.words.data(), words, sizeof(words));
        if (auto it = key_to_slot_.find(key); it != key_to_slot_.end()) {
            const uint32_t slot = it->second;
            if (slot != 0u) {
                ++refcounts_[slot];
            }
            return slot;
        }
        uint32_t slot = UINT32_MAX;
        if (!pool_.TryPop(slot)) {
            if (high_water_ < capacity_) {
                slot = high_water_++;
            } else {
                return 0u; // Safe always-visible fallback if saturated
            }
        }
        std::memcpy(entries_[slot].words, words, sizeof(words));
        refcounts_[slot] = 1u;
        key_to_slot_.emplace(key, slot);
        ++live_count_;
        out_dirty_slot = slot;
        return slot;
    }

    void Release(uint32_t slot, uint64_t retire_tick) {
        if (slot == 0u || slot >= high_water_ || refcounts_[slot] == 0u) {
            return;
        }
        --refcounts_[slot];
        if (refcounts_[slot] == 0u) {
            DrawGroupKey key{};
            std::memcpy(key.words.data(), entries_[slot].words, sizeof(key.words));
            key_to_slot_.erase(key);
            if (live_count_ > 1u) {
                --live_count_;
            }
            pool_.DeferFree(slot, retire_tick);
        }
    }

    template <typename IsFreeFn>
    size_t ReclaimCompleted(IsFreeFn&& is_free) {
        return pool_.ReclaimCompleted(std::forward<IsFreeFn>(is_free));
    }

    [[nodiscard]] const GpuDrawGroupEntry* Data() const noexcept { return entries_.data(); }
    [[nodiscard]] const GpuDrawGroupEntry& At(uint32_t slot) const noexcept {
        return entries_[slot];
    }
    [[nodiscard]] uint32_t HighWater() const noexcept { return high_water_; }
    [[nodiscard]] uint32_t LiveCount() const noexcept { return live_count_; }
    [[nodiscard]] uint32_t Capacity() const noexcept { return capacity_; }
    [[nodiscard]] size_t QuarantinedCount() const noexcept { return pool_.QuarantinedCount(); }

private:
    uint32_t capacity_{0};
    uint32_t high_water_{0};
    uint32_t live_count_{0};
    std::vector<GpuDrawGroupEntry> entries_;
    std::vector<uint32_t> refcounts_;
    std::unordered_map<DrawGroupKey, uint32_t, DrawGroupKeyHash> key_to_slot_;
    GpuQuarantinePool<uint32_t> pool_;
};

/// Page-granular dirty bitset (`PageSize = 64` elements/page) for SSBO dirty-run coalescing.
/// Eliminates `[min, max)` gap inflation when recycling low slots while allocating high slots.
template <uint32_t MaxElements, uint32_t PageSize = 64u>
class DirtyPageBitset {
public:
    static constexpr uint32_t kNumPages = (MaxElements + PageSize - 1u) / PageSize;
    static constexpr uint32_t kNumWords = (kNumPages + 63u) / 64u;

    void Clear() noexcept {
        words_.fill(0ULL);
        any_dirty_ = false;
    }

    void MarkElement(uint32_t idx) noexcept {
        if (idx >= MaxElements) {
            return;
        }
        const uint32_t page = idx / PageSize;
        words_[page >> 6u] |= (1ULL << (page & 63u));
        any_dirty_ = true;
    }

    void MarkRange(uint32_t lo, uint32_t hi) noexcept {
        if (lo >= hi || lo >= MaxElements) {
            return;
        }
        const uint32_t clamped_hi = std::min<uint32_t>(hi, MaxElements);
        const uint32_t p0 = lo / PageSize;
        const uint32_t p1 = (clamped_hi - 1u) / PageSize;
        for (uint32_t p = p0; p <= p1; ++p) {
            words_[p >> 6u] |= (1ULL << (p & 63u));
        }
        any_dirty_ = true;
    }

    [[nodiscard]] bool HasAny() const noexcept { return any_dirty_; }

    /// Pops the lowest contiguous dirty page run fitting within `max_elements_budget` and clamped
    /// to `total_limit`. Returns false if no dirty pages remain or budget < PageSize (partial page).
    bool PopNextRun(uint32_t max_elements_budget, uint32_t total_limit, uint32_t& out_start,
                    uint32_t& out_count) noexcept {
        out_start = 0u;
        out_count = 0u;
        if (!any_dirty_ || total_limit == 0u || max_elements_budget == 0u) {
            return false;
        }
        const uint32_t limit = std::min<uint32_t>(total_limit, MaxElements);
        uint32_t first_page = UINT32_MAX;
        for (uint32_t w = 0u; w < kNumWords; ++w) {
            if (words_[w] != 0ULL) {
                first_page = (w << 6u) | static_cast<uint32_t>(__builtin_ctzll(words_[w]));
                break;
            }
        }
        if (first_page == UINT32_MAX) {
            any_dirty_ = false;
            return false;
        }
        const uint32_t start_elem = first_page * PageSize;
        if (start_elem >= limit) {
            // Clear stale dirty bits past `limit`.
            for (uint32_t p = first_page; p < kNumPages; ++p) {
                words_[p >> 6u] &= ~(1ULL << (p & 63u));
            }
            RecomputeAnyDirty();
            return false;
        }
        const uint32_t first_page_elems = std::min<uint32_t>(PageSize, limit - start_elem);
        if (max_elements_budget < first_page_elems) {
            return false; // Caller staging buffer too small for even 1 dirty page; defer to next tick
        }
        uint32_t end_elem = start_elem + first_page_elems;
        words_[first_page >> 6u] &= ~(1ULL << (first_page & 63u));

        for (uint32_t p = first_page + 1u; p < kNumPages && end_elem < limit; ++p) {
            if ((words_[p >> 6u] & (1ULL << (p & 63u))) == 0ULL) {
                break;
            }
            const uint32_t next_elems = std::min<uint32_t>(PageSize, limit - end_elem);
            if ((end_elem - start_elem) + next_elems > max_elements_budget) {
                break;
            }
            words_[p >> 6u] &= ~(1ULL << (p & 63u));
            end_elem += next_elems;
        }
        RecomputeAnyDirty();
        out_start = start_elem;
        out_count = end_elem - start_elem;
        return out_count > 0u;
    }

private:
    void RecomputeAnyDirty() noexcept {
        uint64_t acc = 0ULL;
        for (uint64_t w : words_) {
            acc |= w;
        }
        any_dirty_ = (acc != 0ULL);
    }

    std::array<uint64_t, kNumWords> words_{};
    bool any_dirty_{false};
};

/// P1-9: Counts bucket overflow strictly BEFORE clamping GPU draw count to `max_draws`.
[[nodiscard]] constexpr uint32_t ClampBucketDrawCount(uint32_t raw_count, uint32_t max_draws,
                                                      uint64_t& out_overflows) noexcept {
    if (raw_count > max_draws) {
        ++out_overflows;
        return max_draws;
    }
    return raw_count;
}

/// P0-5: Hard overflow contract — a G-Buffer-eligible submesh whose Bindless material allocation
/// failed (`material_id == 0`) MUST NOT publish `entity_ready_gen` (keeps geometry safely in Legacy).
[[nodiscard]] constexpr bool IsGbufSubmeshMaterialValid(bool bindless_on, uint8_t pso_bucket_id,
                                                        uint32_t material_id) noexcept {
    return !(bindless_on && pso_bucket_id != 0u && material_id == 0u);
}

/// Dynamic-rendering view-format selector (VUID-08911): prefers the explicit `VkImageView`
/// format (e.g. `VK_FORMAT_B10G11R11_UFLOAT_PACK32` aliasing a 32-bit `VK_FORMAT_R8G8B8A8_UNORM`
/// backing image on RT4), falling back to `backing_format` only when `view_format == 0` (`eUndefined`).
[[nodiscard]] constexpr uint32_t SelectAttachmentViewFormatRaw(uint32_t view_format,
                                                               uint32_t backing_format) noexcept {
    return (view_format != 0u) ? view_format : backing_format;
}

/// Multi-pin stable key `(inst_id, mesh_id)` for Static G-Buffer MDI Draw Bisector (up to 64 pins).
inline constexpr uint32_t kMaxGbufMdiPinnedDraws = 64u;

struct GbufMdiPinKey {
    uint32_t inst_id{0xFFFFFFFFu};
    uint32_t mesh_id{0xFFFFFFFFu};
    uint32_t entity_slot{0u};
    uint32_t orig_ordinal{0u};

    [[nodiscard]] constexpr bool Matches(uint32_t inst, uint32_t mesh) const noexcept {
        return inst_id == inst && mesh_id == mesh;
    }
    [[nodiscard]] constexpr bool operator==(const GbufMdiPinKey& o) const noexcept {
        return inst_id == o.inst_id && mesh_id == o.mesh_id;
    }
};

[[nodiscard]] inline bool IsGbufMdiKeyPinned(const GbufMdiPinKey* pins, std::size_t count,
                                             uint32_t inst_id, uint32_t mesh_id) noexcept {
    for (std::size_t i = 0u; i < count; ++i) {
        if (pins[i].Matches(inst_id, mesh_id)) {
            return true;
        }
    }
    return false;
}

} // namespace Vulkan

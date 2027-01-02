// SPDX-License-Identifier: GPL-2.0-or-later
// Dynamic light shadows: 512px cubemap pool, 144-face/24-cubemap extended pool,
// PreShadowLoopHook scoring/frustum/Hi-Z occlusion/budgeting/fadeout, adaptive light grid,
// and Nearby Lights Inspector multi-mute APIs.
#include "bb_guest_hooks_internal.h"
#include "bbport_dyn_shadow_policy.h"
#include "bbport_frame_rate.h"
#include "bbport_settings.h"
#include "render/runtime.h"
#include "render/vk_clustered_lights.h"
#include "render/vk_static_mesh_registry.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sys/mman.h>
#include <unistd.h>

namespace BbGuestHooks {
namespace Detail {

// =================================================================================================
// Phase 2 Milestones 1-3: Enhanced Dynamic Light Shadows
//   - 512px cubemap pool (512x4 / 256x6 / 128x4 / 64x2)
//   - Camera-invariant 3D distance hysteresis LOD + gentle flame-jitter EMA damping
//   - Smart Bucket A -> Bucket C promotion (Hunter's Torch, Hand Lantern, Enemy Torches, Campfires,
//     Wall Sconces, Chalice Urns/Braziers) with Player Fill-Light exclusion, wrist/hip clearance,
//     stickiness hysteresis, and 0.22-0.35s smooth temporal fade-in/out
// Verified on CUSA03173 v1.09 eboot.bin:
//   - 0x221b14e: LocalShadowPoolConfig ([rbp-0x58], 10 x u32) right before `call sub_22440b0`
//   - 0x22a5c9a: `lea r14, [rbp-0x8b0]` right before main-scene shadow allocation loop `0x22a5cb0`
//       [rbp-0xc08]: GXPackedLight** light_ptrs, [rbp-0xc00]: u32 count, [rbp-0x8b0]: render_ctx
//   - 0xea0a33 : `cmp byte ptr [rbx+0xa0], 0` inside `sub_0ea0a20(GXPackedPointLight*, render_ctx*, pool*)`
//   - GXPackedPointLight (0xc0 B, packed by sub_0ea0610; vtbl[+0x18] == ImageBase + 0xea0a20):
//       +0x14: u32 bucket_type (0x65=PBR unshadowed -> 0x66, 0x6a=Legacy unshadowed -> 0x6b)
//       +0x30: vec4(diffuse_rgb, spec_exp)
//       +0x40: vec4(specular_rgb, spec_luma)
//       +0x60: vec4 shadow_origin_view = col0*Sx + col1*Sy + col2*Sz + col3 (cols at render_ctx+0x10..0x40)
//       +0x7c: float radius
//       +0x80: vec4 shadow_origin_world (Sx, Sy, Sz, 1.0)
//       +0x98: float lod_score (<0.1 -> Lod0, <0.4 -> Lod1, <2.0 -> Lod2, <=15.0 -> Lod3, >15.0 -> Off)
//       +0x9c: float shadow_strength
//       +0xa0: u8 wants_shadow
// =================================================================================================
std::atomic<bool> g_dyn_shadow_pool_expanded{false};
std::atomic<int> g_dyn_shadow_pool_cap_cubes{8};
std::atomic<bool> g_dyn_shadow_ext_hook_installed{false};
std::atomic<bool> g_dyn_shadow_enhanced_logged{false};
std::atomic<bool> g_dyn_shadow_promo_logged{false};
std::atomic<bool> g_dyn_shadow_casters_logged{false};
std::atomic<bool> g_dyn_shadow_viewmat_warned{false};
std::atomic<bool> g_dyn_preloop_installed{false};
std::mutex g_dyn_shadow_mutex;

struct DynShadowNearEntry {
    const void* packed = nullptr;
    float near_m = 0.0f;
};
constexpr size_t kDynShadowNearCap = 32u;
std::array<DynShadowNearEntry, kDynShadowNearCap> g_dyn_shadow_near_table{};
size_t g_dyn_shadow_near_count = 0;

struct DynamicShadowTrackSlot {
    bool active = false;
    bool promoted_last_frame = false;
    bool is_stationary_world = false;
    bool is_moving_carrier = false;
    bool ever_far_from_player = false;
    bool has_prev_raw = false;
    bool idle_locked = false;
    bool was_lod0 = false;
    bool is_hand_lantern = false;
    bool was_hiz_occluded_last_frame = false;
    u8 hiz_occluded_frames = 0u;
    u64 last_frame_id = 0;
    u64 last_seen_us = 0;
    u64 moving_until_us = 0;
    float raw_pos[3]{0.0f, 0.0f, 0.0f};
    float prev_raw_pos[3]{0.0f, 0.0f, 0.0f};
    float smooth_pos[3]{0.0f, 0.0f, 0.0f};
    float smooth_vel[3]{0.0f, 0.0f, 0.0f};
    float anchor_pos[3]{0.0f, 0.0f, 0.0f};
    float idle_settle_anchor[3]{0.0f, 0.0f, 0.0f};
    float idle_settled_sec = 0.0f;
    float player_moved_while_still = 0.0f;
    float radius = 0.0f;
    float smooth_radius = 0.0f;
    float smooth_luma = 0.0f;
    float promo_fade = 0.0f;
    float ts_accum_dt = 0.0f;
    int tier = 1;
};

constexpr size_t kDynShadowTrackCapacity = 128u;
constexpr u64 kDynShadowSlotExpireUs = 1500000ull; // 1.5 s wall-clock expiry (immune to 120 FPS spins)
std::array<DynamicShadowTrackSlot, kDynShadowTrackCapacity> g_dyn_shadow_tracks{};
u64 g_dyn_shadow_frame_id = 0;
u64 g_dyn_shadow_last_call_us = 0;

// Live Point-Light Inspector snapshot (only populated while Insert -> Developer Debug -> Light Inspector is ON).
constexpr size_t kLightInspectCap = 16u;
std::mutex g_light_inspect_mutex;
std::array<BbGuestHooks::PointLightInspectEntry, kLightInspectCap> g_light_inspect_snap{};
size_t g_light_inspect_count = 0;

// Thread-safe multi-mute key set for Nearby Lights Inspector (<= 64 keys, 0 mutexes per light).
std::mutex g_light_mute_mutex;
std::array<u64, BbGuestHooks::kMaxMutedLightKeys> g_light_mute_keys{};
size_t g_light_mute_len = 0u;
std::atomic<size_t> g_light_mute_count{0u};
std::atomic<u64> g_light_mute_epoch{0u};

inline u64 ComputePointLightInspectKey(const float pos[3], float radius) noexcept {
    // Quantize position to 0.5 m grid + radius to 0.5 m so static & slightly flickering lights keep a stable key.
    const auto qx = static_cast<u64>(static_cast<s64>(std::llround(double(pos[0]) * 2.0))) & 0xFFFFFull;
    const auto qy = static_cast<u64>(static_cast<s64>(std::llround(double(pos[1]) * 2.0))) & 0xFFFFFull;
    const auto qz = static_cast<u64>(static_cast<s64>(std::llround(double(pos[2]) * 2.0))) & 0xFFFFFull;
    const auto qr = static_cast<u64>(std::clamp(static_cast<int>(std::lround(radius * 2.0f)), 0, 15)) & 0xFull;
    const u64 k = (qx << 44) | (qy << 24) | (qz << 4) | qr;
    return (k == 0ull) ? 1ull : k;
}
u64 g_dyn_shadow_frame_start_us = 0;
u64 g_dyn_shadow_last_dump_us = 0;
u64 g_dyn_shadow_preloop_fid = 0;
float g_dyn_shadow_dt = 1.0f / 60.0f;
float g_dyn_shadow_smooth_dt = 1.0f / 60.0f;
bool g_dyn_has_prev_player = false;
float g_dyn_prev_player[3]{0.0f, 0.0f, 0.0f};
bool g_dyn_has_prev_cam = false;
float g_dyn_prev_cam_eye[3]{0.0f, 0.0f, 0.0f};
float g_dyn_prev_cam_fwd[3]{0.0f, 0.0f, 1.0f};
u64 g_dyn_hiz_last_applied_gen = 0ull;
std::atomic<bool> g_dyn_hiz_active_logged{false};
std::mutex g_dyn_hiz_query_mutex;
std::atomic<bool> g_dyn_hiz_query_pending{false};
BbGuestHooks::DynShadowHizQueryBatch g_dyn_hiz_query_box{};
std::mutex g_dyn_hiz_result_mutex;
std::atomic<bool> g_dyn_hiz_result_valid{false};
BbGuestHooks::DynShadowHizResult g_dyn_hiz_result_box{};
int g_dyn_shadow_last_mode = -1;
u64 g_dyn_shadow_instant_until_us = 0ull;

struct LocalShadowTimeSliceSeqBox {
    std::atomic<u32> seq{0u};
    BbGuestHooks::LocalShadowTimeSliceInfo data{};
};
LocalShadowTimeSliceSeqBox g_local_shadow_ts_box{};

inline bool LocalShadowTimeSliceEnabled() noexcept {
    static const bool enabled = []() noexcept {
        const char* env = std::getenv("BB_LOCAL_SHADOW_TIMESLICE");
        if (!env || env[0] == '\0') {
            return true;
        }
        return std::atoi(env) != 0;
    }();
    return enabled;
}

inline u32 ComputeLocalShadowTimeSliceStride(float smooth_dt) noexcept {
    if (!LocalShadowTimeSliceEnabled() || smooth_dt >= 0.0115f) {
        return 1u; // < ~87 FPS or explicitly disabled -> 100% native every-frame cadence
    }
    if (smooth_dt >= 0.0069f) {
        return 2u; // ~87..145 FPS -> ~44..72 Hz staggered distant/enemy-torch cadence
    }
    return 3u; // > ~145 FPS -> ~48..60+ Hz staggered distant/enemy-torch cadence
}

inline void PublishLocalShadowTimeSliceInfo(
    const BbGuestHooks::LocalShadowTimeSliceInfo& info) noexcept {
    const u32 s = g_local_shadow_ts_box.seq.load(std::memory_order_relaxed);
    g_local_shadow_ts_box.seq.store(s + 1u, std::memory_order_release);
    std::atomic_thread_fence(std::memory_order_release);
    g_local_shadow_ts_box.data = info;
    std::atomic_thread_fence(std::memory_order_release);
    g_local_shadow_ts_box.seq.store(s + 2u, std::memory_order_release);
}
bool g_dyn_shadow_cam_planes_valid = false;
float g_dyn_shadow_cam_planes[6][4]{};
float g_dyn_shadow_cam_fwd_sign = 1.0f;
std::thread::id g_dyn_shadow_cam_thread{};
std::atomic<u64> g_dyn_shadow_faces_tested{0};
std::atomic<u64> g_dyn_shadow_faces_culled{0};
std::atomic<bool> g_dyn_shadow_face_cull_logged{false};
std::atomic<bool> g_dyn_shadow_face_cull_game_logged{false};

inline bool DynShadowFaceCullEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_DYN_SHADOW_FACE_CULL");
        return !env || (env[0] != '0');
    }();
    return enabled;
}


inline bool DynShadowPromoteEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_DYN_SHADOW_PROMOTE");
        return !env || (env[0] != '0');
    }();
    return enabled;
}

inline bool DynShadowExtFacesEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_DYN_SHADOW_EXT_FACES");
        return !env || (env[0] != '0');
    }();
    return enabled;
}

inline bool DynShadowDumpEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_DYN_SHADOW_DUMP");
        return env && env[0] == '1';
    }();
    return enabled;
}

inline u64 DynShadowCasterMaskBits() noexcept {
    static const u64 mask = []() -> u64 {
        if (const char* env = std::getenv("BB_DYN_SHADOW_ALL_CASTERS"); env && env[0] == '0') {
            return 0x4ull;
        }
        if (const char* env = std::getenv("BB_DYN_SHADOW_CASTER_MASK"); env && env[0] != '\0') {
            char* end = nullptr;
            const unsigned long long v = std::strtoull(env, &end, 0);
            if (end != env && v != 0ull) {
                return static_cast<u64>(v & 0x3full);
            }
        }
        // Bit 0 (Opaque G-Buffer = 0x1) | Bit 1 (CSM = 0x2) | Bit 2 (VSM = 0x4):
        // Unlocks true 3D cubemap shadows for ALL solid opaque architecture & props including
        // indoor walls, stone pillars, arches, steps, candlesticks, urns, statues, and furniture
        // (FromSoftware tagged indoor walls/pillars/candlesticks with bit 0 only in many interiors).
        return 0x7ull;
    }();
    return mask;
}

inline float DynShadowEnvFloat(const char* name, float def_val, float lo, float hi) noexcept {
    if (const char* env = std::getenv(name); env && env[0] != '\0') {
        char* end = nullptr;
        const float v = std::strtof(env, &end);
        if (end != env && std::isfinite(v)) {
            return std::clamp(v, lo, hi);
        }
    }
    return def_val;
}

inline float DynShadowTorchNearM() noexcept {
    static const float v = DynShadowEnvFloat("BB_DYN_SHADOW_TORCH_NEAR", 0.26f, 0.01f, 0.60f);
    return v;
}

inline float DynShadowEnemyTorchNearM() noexcept {
    static const float v = DynShadowEnvFloat("BB_DYN_SHADOW_ENEMY_TORCH_NEAR", 0.28f, 0.01f, 0.60f);
    return v;
}

inline float DynShadowLanternNearM() noexcept {
    static const float v = DynShadowEnvFloat("BB_DYN_SHADOW_LANTERN_NEAR", 0.22f, 0.01f, 0.60f);
    return v;
}

inline bool DynShadowLanternSkipPlayerEnabled() noexcept {
    static const bool enabled = []() noexcept {
        const char* env = std::getenv("BB_DYN_SHADOW_LANTERN_SKIP_PLAYER");
        return !env || (env[0] != '0');
    }();
    return enabled;
}

inline bool DynShadowHizCullEnabled() noexcept {
    static const bool enabled = []() noexcept {
        return BbDynShadow::ParseDynShadowHizCullEnv(std::getenv("BB_DYN_SHADOW_HIZ_CULL"));
    }();
    return enabled;
}

inline float DynShadowWorldNearM() noexcept {
    static const float v = DynShadowEnvFloat("BB_DYN_SHADOW_WORLD_NEAR", 0.22f, 0.01f, 0.40f);
    return v;
}

inline float DynShadowStationaryFireNearM(float radius) noexcept {
    // Indoor sconces, candles, and small braziers (r <= 8.5 m) keep crisp 0.14 m nearZ so close
    // props (bottles, urns, candlesticks) cast sharp shadows. Giant outdoor bonfires/pyres
    // (r > 8.5 m, e.g. Central Yharnam Plaza bonfire) sit inside a ~1.0-1.4 m pile of charred
    // logs/bones/corpses; scaling nearZ clears the pyre core so logs inside the fire never cast
    // huge dark wedges blocking 80% of the plaza, while characters/carriages/pillars cast crisp shadows.
    static const float max_bonfire_near =
        DynShadowEnvFloat("BB_DYN_SHADOW_BONFIRE_NEAR", 1.55f, 0.14f, 2.50f);
    const float base = DynShadowWorldNearM();
    if (radius <= 8.5f) {
        return base;
    }
    return std::clamp(base + (radius - 8.5f) * 0.24f, base, max_bonfire_near);
}

inline bool ReadViewMatVerified(u64 render_ctx_addr, const float orig_world[3], const u8* packed,
                                float out_cols[4][4]) noexcept {
    if (render_ctx_addr < 0x10000ull) {
        return false;
    }
    float orig_view[4]{};
    std::memcpy(out_cols, reinterpret_cast<const void*>(render_ctx_addr + 0x10ull), sizeof(float) * 16u);
    std::memcpy(orig_view, packed + 0x60, sizeof(orig_view));
    float chk[3]{};
    for (int c = 0; c < 3; ++c) {
        chk[c] = out_cols[0][c] * orig_world[0] + out_cols[1][c] * orig_world[1] +
                 out_cols[2][c] * orig_world[2] + out_cols[3][c];
    }
    const float err = std::fabs(chk[0] - orig_view[0]) + std::fabs(chk[1] - orig_view[1]) +
                      std::fabs(chk[2] - orig_view[2]);
    if (std::isfinite(err) && err < 0.05f) {
        return true;
    }
    if (!g_dyn_shadow_viewmat_warned.exchange(true, std::memory_order_relaxed)) {
        std::printf("[DynShadow] Note: ViewMat invariant mismatch (err=%.4f); skipping origin offset\n",
                    err);
    }
    return false;
}

inline void ApplyShadowOrigin(u8* packed, const float orig_world[4], const float target_world[3],
                              const float cols[4][4]) noexcept {
    const float dx = target_world[0] - orig_world[0];
    const float dy = target_world[1] - orig_world[1];
    const float dz = target_world[2] - orig_world[2];
    if (dx * dx + dy * dy + dz * dz <= 1.0e-10f) {
        return;
    }
    float new_world[4] = {target_world[0], target_world[1], target_world[2], orig_world[3]};
    float new_view[4]{};
    for (int c = 0; c < 4; ++c) {
        new_view[c] = cols[0][c] * target_world[0] + cols[1][c] * target_world[1] +
                      cols[2][c] * target_world[2] + cols[3][c];
    }
    std::memcpy(packed + 0x80, new_world, sizeof(new_world));
    std::memcpy(packed + 0x60, new_view, sizeof(new_view));
}

int MatchOrAllocDynShadowSlot(u64 fid, u64 now_us, const float orig_world[3], float radius,
                              float d_player, int min_tier, bool& out_is_new) noexcept {
    int best_idx = -1;
    float best_d2 = 0.85f * 0.85f;
    for (size_t i = 0; i < kDynShadowTrackCapacity; ++i) {
        const auto& slot = g_dyn_shadow_tracks[i];
        if (!slot.active || slot.last_frame_id == fid ||
            (now_us > slot.last_seen_us && (now_us - slot.last_seen_us) > kDynShadowSlotExpireUs)) {
            continue;
        }
        const float rad_tol = std::max(0.5f, radius * 0.35f);
        if (std::fabs(slot.radius - radius) > rad_tol) {
            continue;
        }
        const float ex = orig_world[0] - slot.raw_pos[0];
        const float ey = orig_world[1] - slot.raw_pos[1];
        const float ez = orig_world[2] - slot.raw_pos[2];
        const float d2 = ex * ex + ey * ey + ez * ez;
        if (d2 < best_d2) {
            best_d2 = d2;
            best_idx = int(i);
        }
    }
    if (best_idx >= 0) {
        out_is_new = false;
        return best_idx;
    }
    int lru_idx = 0;
    u64 oldest_us = ~0ull;
    for (size_t i = 0; i < kDynShadowTrackCapacity; ++i) {
        const auto& slot = g_dyn_shadow_tracks[i];
        if (!slot.active ||
            (now_us > slot.last_seen_us && (now_us - slot.last_seen_us) > kDynShadowSlotExpireUs)) {
            lru_idx = int(i);
            break;
        }
        if (slot.last_seen_us < oldest_us) {
            oldest_us = slot.last_seen_us;
            lru_idx = int(i);
        }
    }
    auto& s = g_dyn_shadow_tracks[size_t(lru_idx)];
    s = {};
    s.active = true;
    s.last_seen_us = now_us;
    s.raw_pos[0] = orig_world[0];
    s.raw_pos[1] = orig_world[1];
    s.raw_pos[2] = orig_world[2];
    s.prev_raw_pos[0] = orig_world[0];
    s.prev_raw_pos[1] = orig_world[1];
    s.prev_raw_pos[2] = orig_world[2];
    s.has_prev_raw = true;
    s.smooth_pos[0] = orig_world[0];
    s.smooth_pos[1] = orig_world[1];
    s.smooth_pos[2] = orig_world[2];
    s.anchor_pos[0] = orig_world[0];
    s.anchor_pos[1] = orig_world[1];
    s.anchor_pos[2] = orig_world[2];
    s.idle_settle_anchor[0] = orig_world[0];
    s.idle_settle_anchor[1] = orig_world[1];
    s.idle_settle_anchor[2] = orig_world[2];
    s.radius = radius;
    s.smooth_radius = radius;
    const float d_eff = BbDynShadow::ComputeDynShadowEffectiveDist(d_player, radius);
    s.tier = BbDynShadow::InitialDynShadowTier(d_eff, min_tier);
    out_is_new = true;
    return lru_idx;
}

inline void UpdateStationaryWorldFlag(DynamicShadowTrackSlot& s, const float orig_world[3],
                                      float horiz_d, float player_step, u64 now_us) noexcept {
    constexpr u64 kMovingHoldUs = 1000000ull; // stay in moving mode for 1.0 s after last >8.5 cm move
    if (horiz_d > 2.05f) {
        // Physically beyond player arm+torch reach: permanently exclude from player-held classification.
        s.ever_far_from_player = true;
    }
    const float ax = orig_world[0] - s.anchor_pos[0];
    const float ay = orig_world[1] - s.anchor_pos[1];
    const float az = orig_world[2] - s.anchor_pos[2];
    const float drift = std::sqrt(ax * ax + ay * ay + az * az);
    if (drift > 0.085f) {
        s.is_stationary_world = false;
        s.is_moving_carrier = true;
        s.moving_until_us = now_us + kMovingHoldUs;
        s.player_moved_while_still = 0.0f;
        s.anchor_pos[0] = orig_world[0];
        s.anchor_pos[1] = orig_world[1];
        s.anchor_pos[2] = orig_world[2];
        return;
    }
    if (now_us < s.moving_until_us) {
        // Recently moved (>8.5 cm): keep tracking smoothly as a moving carrier (e.g. walking enemy
        // with a torch) instead of snapping back into the stationary deadzone on the very next frame.
        s.is_stationary_world = false;
        return;
    }
    if (horiz_d > 1.75f) {
        // Player Fill-Light is locked to the torso (<0.42 m) and an extended Torch/L2 reaches
        // up to ~1.55 m; any light beyond 1.75 m that stays anchored is strictly a world light.
        s.is_stationary_world = true;
        return;
    }
    if (player_step > 0.002f && drift < 0.03f) {
        s.player_moved_while_still += player_step;
        if (s.player_moved_while_still >= 0.25f) {
            s.is_stationary_world = true;
        }
    }
}

inline int UpdateHysteresisTier(int cur_tier, float d_eff, int min_tier) noexcept {
    return BbDynShadow::UpdateDynShadowHysteresisTier(cur_tier, d_eff, min_tier);
}

void UpdateFlameDamping(DynamicShadowTrackSlot& s, const float target_pos[3], float dt,
                        bool zero_lag, bool feet_still = false) noexcept {
    const float safe_dt = std::clamp(dt, 0.002f, 0.05f);
    float inst_vx = 0.0f, inst_vy = 0.0f, inst_vz = 0.0f;
    if (s.has_prev_raw) {
        const float inv_dt = 1.0f / safe_dt;
        inst_vx = (target_pos[0] - s.prev_raw_pos[0]) * inv_dt;
        inst_vy = (target_pos[1] - s.prev_raw_pos[1]) * inv_dt;
        inst_vz = (target_pos[2] - s.prev_raw_pos[2]) * inv_dt;
    }
    s.prev_raw_pos[0] = target_pos[0];
    s.prev_raw_pos[1] = target_pos[1];
    s.prev_raw_pos[2] = target_pos[2];
    s.has_prev_raw = true;

    if (zero_lag) {
        // Player-held Torch / Hand Lantern:
        // 1. Track smoothly every frame while moving, attacking, raising the torch, or decelerating
        //    from run/attack -> idle (NEVER freeze-and-snap in 5.5 cm steps on wall shadows!).
        // 2. Engage bit-identical idle lock ONLY after BOTH the player's feet AND the flame have
        //    remained calm inside a 4.2 cm rest sphere for 0.45 s continuously (0.000 m jump on lock).
        // 3. When exiting idle lock (walk/run/attack/L2 raise), blend smoothly over ~80 ms instead
        //    of teleporting 5.5 cm in a single frame.
        s.smooth_vel[0] = s.smooth_vel[1] = s.smooth_vel[2] = 0.0f;
        if (s.idle_locked) {
            const float dx = target_pos[0] - s.smooth_pos[0];
            const float dy = target_pos[1] - s.smooth_pos[1];
            const float dz = target_pos[2] - s.smooth_pos[2];
            if (feet_still && (dx * dx + dy * dy + dz * dz) <= (0.055f * 0.055f)) {
                return;
            }
            s.idle_locked = false;
            s.idle_settled_sec = 0.0f;
            s.idle_settle_anchor[0] = target_pos[0];
            s.idle_settle_anchor[1] = target_pos[1];
            s.idle_settle_anchor[2] = target_pos[2];
        } else {
            const float ax = target_pos[0] - s.idle_settle_anchor[0];
            const float ay = target_pos[1] - s.idle_settle_anchor[1];
            const float az = target_pos[2] - s.idle_settle_anchor[2];
            if (!feet_still || (ax * ax + ay * ay + az * az) > (0.042f * 0.042f)) {
                s.idle_settled_sec = 0.0f;
                s.idle_settle_anchor[0] = target_pos[0];
                s.idle_settle_anchor[1] = target_pos[1];
                s.idle_settle_anchor[2] = target_pos[2];
            } else {
                s.idle_settled_sec += safe_dt;
                if (s.idle_settled_sec >= 0.45f) {
                    s.idle_locked = true;
                    return;
                }
            }
        }
        const float rx = target_pos[0] - s.smooth_pos[0];
        const float ry = target_pos[1] - s.smooth_pos[1];
        const float rz = target_pos[2] - s.smooth_pos[2];
        const float rem = std::sqrt(rx * rx + ry * ry + rz * rz);
        if (rem <= 0.0004f || rem > 0.35f) {
            s.smooth_pos[0] = target_pos[0];
            s.smooth_pos[1] = target_pos[1];
            s.smooth_pos[2] = target_pos[2];
        } else {
            const float alpha = 1.0f - std::exp(-safe_dt * 28.0f);
            s.smooth_pos[0] += rx * alpha;
            s.smooth_pos[1] += ry * alpha;
            s.smooth_pos[2] += rz * alpha;
            const float ex = target_pos[0] - s.smooth_pos[0];
            const float ey = target_pos[1] - s.smooth_pos[1];
            const float ez = target_pos[2] - s.smooth_pos[2];
            const float post_rem = std::sqrt(ex * ex + ey * ey + ez * ez);
            if (post_rem > 0.020f) {
                const float pull = (post_rem - 0.020f) / post_rem;
                s.smooth_pos[0] += ex * pull;
                s.smooth_pos[1] += ey * pull;
                s.smooth_pos[2] += ez * pull;
            }
        }
        return;
    }
    if (s.is_stationary_world) {
        // Stationary world flames (wall sconces, altar candles, braziers) have procedural +-1-4 cm
        // flicker wobble every frame. Hold the shadow origin bit-identical inside a 6.5 cm deadzone
        // so stationary cubemap face matrices stay invariant and Step C / VsmShadowMemo cache static
        // faces at 0.00 ms GPU / CPU 3 while shadows stay rock-steady without micro-swim.
        s.smooth_vel[0] = s.smooth_vel[1] = s.smooth_vel[2] = 0.0f;
        const float sx = target_pos[0] - s.smooth_pos[0];
        const float sy = target_pos[1] - s.smooth_pos[1];
        const float sz = target_pos[2] - s.smooth_pos[2];
        const float delta = std::sqrt(sx * sx + sy * sy + sz * sz);
        if (delta < 0.065f) {
            return;
        }
        if (delta > 0.25f) {
            s.smooth_pos[0] = target_pos[0];
            s.smooth_pos[1] = target_pos[1];
            s.smooth_pos[2] = target_pos[2];
            return;
        }
        const float a_slow = 1.0f - std::exp(-safe_dt * 4.5f);
        s.smooth_pos[0] += sx * a_slow;
        s.smooth_pos[1] += sy * a_slow;
        s.smooth_pos[2] += sz * a_slow;
        return;
    }
    // Moving carrier light (e.g. walking/patrolling enemy holding a torch):
    // Decoupled velocity-feedforward tracker predicts steady carrier walking motion at ~0 lag
    // while low-passing Bloodborne's 30 Hz +-2-4 cm procedural flame-position wobble that otherwise
    // violently swings close-range shadows back and forth every frame.
    const float v_a = 1.0f - std::exp(-safe_dt * 6.0f);
    s.smooth_vel[0] += (inst_vx - s.smooth_vel[0]) * v_a;
    s.smooth_vel[1] += (inst_vy - s.smooth_vel[1]) * v_a;
    s.smooth_vel[2] += (inst_vz - s.smooth_vel[2]) * v_a;
    const float spd2 = s.smooth_vel[0] * s.smooth_vel[0] + s.smooth_vel[1] * s.smooth_vel[1] +
                       s.smooth_vel[2] * s.smooth_vel[2];
    if (spd2 > 100.0f) {
        const float sc = 10.0f / std::sqrt(spd2);
        s.smooth_vel[0] *= sc;
        s.smooth_vel[1] *= sc;
        s.smooth_vel[2] *= sc;
    }
    const float pred_x = s.smooth_pos[0] + s.smooth_vel[0] * safe_dt;
    const float pred_y = s.smooth_pos[1] + s.smooth_vel[1] * safe_dt;
    const float pred_z = s.smooth_pos[2] + s.smooth_vel[2] * safe_dt;
    const float ex = target_pos[0] - pred_x;
    const float ey = target_pos[1] - pred_y;
    const float ez = target_pos[2] - pred_z;
    const float err = std::sqrt(ex * ex + ey * ey + ez * ez);
    if (err > 0.40f) {
        // Teleport / respawn jump: snap cleanly without overshoot.
        s.smooth_pos[0] = target_pos[0];
        s.smooth_pos[1] = target_pos[1];
        s.smooth_pos[2] = target_pos[2];
        s.smooth_vel[0] = s.smooth_vel[1] = s.smooth_vel[2] = 0.0f;
        return;
    }
    const float blend = std::clamp((err - 0.030f) / 0.060f, 0.0f, 1.0f);
    const float freq_pos = 5.5f + 16.5f * (blend * blend);
    const float alpha = 1.0f - std::exp(-safe_dt * freq_pos);
    s.smooth_pos[0] = pred_x + ex * alpha;
    s.smooth_pos[1] = pred_y + ey * alpha;
    s.smooth_pos[2] = pred_z + ez * alpha;
    // Hard-cap residual lag <= 4.5 cm so a fast torch-swing attack never falls inside the carrier's body.
    const float rx = target_pos[0] - s.smooth_pos[0];
    const float ry = target_pos[1] - s.smooth_pos[1];
    const float rz = target_pos[2] - s.smooth_pos[2];
    const float rem = std::sqrt(rx * rx + ry * ry + rz * rz);
    if (rem > 0.045f) {
        const float pull = (rem - 0.045f) / rem;
        s.smooth_pos[0] += rx * pull;
        s.smooth_pos[1] += ry * pull;
        s.smooth_pos[2] += rz * pull;
    }
}

inline void UpdateRadiusStabilizer(DynamicShadowTrackSlot& s, float raw_radius) noexcept {
    if (s.smooth_radius <= 0.01f) {
        s.smooth_radius = raw_radius;
        return;
    }
    // Flickering flames (torches, sconces, braziers) wobble their point-light radius by +-0.5-3%
    // every frame (`packed + 0x7c`), changing shadow `far` (`cbScene[0..1]`) and projection terms
    // (`cbScene[208..211]`) every frame while diffuse/specular color flicker already carries the
    // visible flame animation. Hold `smooth_radius` bit-identical inside a 4% deadzone so BOTH
    // the shadow map and deferred lighting stay 100% matched and VsmShadowMemo caches static faces.
    const float tol = std::clamp(s.smooth_radius * 0.04f, 0.05f, 0.50f);
    if (std::fabs(raw_radius - s.smooth_radius) > tol) {
        s.smooth_radius = raw_radius;
    }
}

void PS4_SYSV_ABI LocalShadowPoolConfigHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r) {
        return;
    }
    if (const char* env = std::getenv("BB_DYN_SHADOW_POOL"); env && env[0] == '0') {
        return;
    }
    const u64 cfg_addr = r->rbp - 0x58ull;
    // Note: [rbp-0x58] lives on the calling thread's stack (not in runtime_memory_is_mapped).
    if (r->rbp < 0x10058ull) {
        return;
    }
    auto* cfg = reinterpret_cast<u32*>(cfg_addr);
    // Sanity-verify vanilla PS4 defaults: spot_base_res=512 (cfg[0]), cube_base_res=256 (cfg[5]).
    if (cfg[5] != 256u) {
        return;
    }
    const u32 old_res = cfg[5];
    const u32 old_s0 = cfg[6], old_s1 = cfg[7], old_s2 = cfg[8], old_s3 = cfg[9];
    // Phase 1 (144-face local shadows): upgrade cubemap tiers to 512x4 / 256x8 / 128x8 / 64x4 = 24
    // cubemaps (~49 MiB total VRAM, +12 MiB vs 16 slots). On low-VRAM GPUs or when
    // BB_DYN_SHADOW_EXT_FACES=0, keep the compact 512x4 / 256x6 / 128x4 / 64x2 = 16-cubemap pool.
    // Even when starting in Default mode, the expanded pool enables instant live Default <-> Enhanced
    // switching without restarting; Default mode remaps tiers down by 1 to stay at 256/128/64.
    const bool low_vram = Vulkan::Runtime::IsLocalShadowStaticCacheLowVram();
    const bool use_24_pool = DynShadowExtFacesEnabled() && !low_vram;
    cfg[5] = 512u;
    cfg[6] = 4u;
    cfg[7] = use_24_pool ? 8u : 6u;
    cfg[8] = use_24_pool ? 8u : 4u;
    cfg[9] = use_24_pool ? 4u : 2u;
    const int total_cubes = static_cast<int>(cfg[6] + cfg[7] + cfg[8] + cfg[9]);
    g_dyn_shadow_pool_cap_cubes.store(total_cubes, std::memory_order_release);
    g_dyn_shadow_pool_expanded.store(true, std::memory_order_release);
    std::printf("[DynShadow] LocalShadowPool cubemap tiers upgraded (%d cubes%s): "
                "512x%u, 256x%u, 128x%u, 64x%u (was %ux%u, %ux%u, %ux%u, %ux%u)\n",
                total_cubes, low_vram ? ", low-VRAM" : "",
                cfg[6], cfg[7], cfg[8], cfg[9], old_res, old_s0, old_res >> 1u, old_s1,
                old_res >> 2u, old_s2, old_res >> 3u, old_s3);
}

inline void SyncLightQueueMaxFaces(u32 target_faces) noexcept {
    const u64 gm = *reinterpret_cast<const volatile u64*>(ImageBase + 0x5540dd8ull);
    if (!IsReadableGuestRange(gm, 0x5880u)) {
        return;
    }
    const u64 p_lq = *reinterpret_cast<const volatile u64*>(gm + 0x5878ull);
    if (!IsReadableGuestRange(p_lq, 0x190u)) {
        return;
    }
    auto* max_faces_ptr = reinterpret_cast<u32*>(p_lq + 0x188ull);
    if (*max_faces_ptr != target_faces) {
        *max_faces_ptr = target_faces;
    }
}

// =================================================================================================
// Adaptive 4x4 Deferred LightGrid + 1x1 Job Split (M6-1, BB_LIGHT_GRID_RES)
//   - Stock PS4 uses 128x128px tiles (135 tiles @ 1080p, 240 @ 1440p) split across 3x3 = 9 EzWork
//     jobs (`0x513ae80`/`0x513ae84`), re-drawing every overlapping local light once per tile.
//   - Adaptive 4x4 tiles (W/4 x H/4 of max(render, output), clamped >= 128px) + 1x1 job split cuts
//     total frame draw calls by ~15-21% and eliminates 8/9 local-light binning jobs while keeping
//     GPU local-light overdraw neutral or faster than stock.
//   - Env `BB_LIGHT_GRID_RES`: unset/"default"/"quarter"/"4" -> 4x4; "0"/"stock"/"off" -> stock
//     128x128 + 3x3; "1"/"window" -> 1x1; "<N>" (1..16) -> NxN; "WxH"/"1080p"/"1440p"/"4k"/"deck" -> fixed.
// =================================================================================================
struct AdaptiveLightGridConfig {
    bool enabled = true;
    u32 tiles_per_axis = 4u;
    u32 fixed_w = 0u;
    u32 fixed_h = 0u;
};

const AdaptiveLightGridConfig& GetLightGridConfig() noexcept {
    static const AdaptiveLightGridConfig cfg = []() noexcept -> AdaptiveLightGridConfig {
        const char* env = std::getenv("BB_LIGHT_GRID_RES");
        if (!env || env[0] == '\0' || std::strcmp(env, "default") == 0 ||
            std::strcmp(env, "quarter") == 0) {
            return {true, 4u, 0u, 0u};
        }
        if (std::strcmp(env, "0") == 0 || std::strcmp(env, "stock") == 0 ||
            std::strcmp(env, "off") == 0) {
            return {false, 0u, 0x80u, 0x80u};
        }
        if (std::strcmp(env, "window") == 0) return {true, 1u, 0u, 0u};
        if (std::strcmp(env, "deck") == 0)   return {true, 0u, 1280u, 800u};
        if (std::strcmp(env, "1080p") == 0)  return {true, 0u, 1920u, 1080u};
        if (std::strcmp(env, "1440p") == 0)  return {true, 0u, 2560u, 1440u};
        if (std::strcmp(env, "4k") == 0 || std::strcmp(env, "2160p") == 0) {
            return {true, 0u, 3840u, 2160u};
        }
        char* end = nullptr;
        const unsigned long w = std::strtoul(env, &end, 0);
        if (end && (*end == 'x' || *end == 'X')) {
            const unsigned long h = std::strtoul(end + 1, nullptr, 0);
            if (w >= 16ul && h >= 16ul) {
                return {true, 0u, static_cast<u32>(std::clamp(w, 16ul, 16384ul)),
                        static_cast<u32>(std::clamp(h, 16ul, 16384ul))};
            }
            return {false, 0u, 0x80u, 0x80u};
        }
        if (w >= 1ul && w <= 16ul) {
            return {true, static_cast<u32>(w), 0u, 0u};
        }
        if (w > 16ul) {
            const u32 sz = static_cast<u32>(std::clamp(w, 16ul, 16384ul));
            return {true, 0u, sz, sz};
        }
        return {false, 0u, 0x80u, 0x80u};
    }();
    return cfg;
}

bool ComputeAdaptiveLightGridImpl(u32& out_w, u32& out_h) noexcept {
    const auto& cfg = GetLightGridConfig();
    if (!cfg.enabled) {
        out_w = 0x80u;
        out_h = 0x80u;
        return false;
    }
    if (cfg.fixed_w != 0u && cfg.fixed_h != 0u) {
        out_w = cfg.fixed_w;
        out_h = cfg.fixed_h;
        return true;
    }
    const auto& s = BbSettings::Get();
    const u32 rw = static_cast<u32>(std::max(1, s.active_render_width.load(std::memory_order_relaxed)));
    const u32 rh = static_cast<u32>(std::max(1, s.active_render_height.load(std::memory_order_relaxed)));
    const auto out_sz = BbSettings::CurrentOutput();
    const u32 fw = std::max(rw, static_cast<u32>(std::max(1, out_sz.width)));
    const u32 fh = std::max(rh, static_cast<u32>(std::max(1, out_sz.height)));
    const u32 n = std::max(1u, cfg.tiles_per_axis);
    out_w = std::clamp<u32>((fw + n - 1u) / n, 128u, 16384u);
    out_h = std::clamp<u32>((fh + n - 1u) / n, 128u, 16384u);
    return true;
}

void SyncAdaptiveLightGridRuntime() noexcept {
    u32 tw = 0x80u, th = 0x80u;
    if (!ComputeAdaptiveLightGridImpl(tw, th)) {
        return;
    }
    const u64 gm = *reinterpret_cast<const volatile u64*>(ImageBase + 0x5540dd8ull);
    if (!IsReadableGuestRange(gm, 0x78b0u)) {
        return;
    }
    auto* tile = reinterpret_cast<u32*>(gm + 0x78a8ull);
    if (tile[0] != tw || tile[1] != th) {
        static std::atomic<int> log_budget{0};
        if (log_budget.fetch_add(1, std::memory_order_relaxed) < 8) {
            std::printf("[LightGrid] Adaptive tile %ux%u -> %ux%u (Div 1x1)\n", tile[0], tile[1],
                        tw, th);
        }
        tile[0] = tw;
        tile[1] = th;
    }
}

struct ThreadLocalRtShadowSidecar {
    u64 rbp{0u};
    u32 cubemaps_bypassed{0u};
    std::vector<RtShadowSidecarEntry> entries;
};

thread_local ThreadLocalRtShadowSidecar g_tls_rt_shadow_sidecar{};

void ClearRtShadowPreLoopSidecar() noexcept {
    g_tls_rt_shadow_sidecar.rbp = 0u;
    g_tls_rt_shadow_sidecar.cubemaps_bypassed = 0u;
    g_tls_rt_shadow_sidecar.entries.clear();
}

bool ConsumeRtShadowPreLoopSidecar(u64 rbp, std::vector<RtShadowSidecarEntry>& out_entries,
                                   u32& out_cubemaps_bypassed) noexcept {
    out_entries.clear();
    out_cubemaps_bypassed = 0u;
    if (rbp == 0u || g_tls_rt_shadow_sidecar.rbp != rbp) {
        return false;
    }
    out_entries = g_tls_rt_shadow_sidecar.entries;
    out_cubemaps_bypassed = g_tls_rt_shadow_sidecar.cubemaps_bypassed;
    g_tls_rt_shadow_sidecar.rbp = 0u;
    g_tls_rt_shadow_sidecar.cubemaps_bypassed = 0u;
    g_tls_rt_shadow_sidecar.entries.clear();
    return true;
}

void PS4_SYSV_ABI PreShadowLoopHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    ClearRtShadowPreLoopSidecar();
    SyncAdaptiveLightGridRuntime();
    RefreshLocalPlayerModelEntitiesForHooks();
    if (!r || r->rbp < 0x10d00ull) {
        return;
    }
    const bool rt_shadows_bypass =
        (BbSettings::EffectiveRtShadowsMode() > 0) &&
        Vulkan::ClusteredLightsCpu1CompactAllowedGlobal() &&
        !BbSettings::Get().dbg_clustered_lights_force_legacy.load(std::memory_order_relaxed);
    const int mode = BbSettings::EffectiveDynamicShadowsMode();
    const bool inspect_on = BbSettings::Get().dbg_light_inspect.load(std::memory_order_relaxed);
    const bool mute_all =
        inspect_on && BbSettings::Get().dbg_light_mute_all.load(std::memory_order_relaxed);
    std::array<u64, BbGuestHooks::kMaxMutedLightKeys> muted_keys{};
    const size_t muted_key_count =
        (inspect_on && !mute_all && BbGuestHooks::GetMutedLightKeyCount() > 0u)
            ? BbGuestHooks::SnapshotMutedLightKeys(muted_keys.data(), muted_keys.size())
            : 0u;
    if (!rt_shadows_bypass && mode < 1 && !inspect_on) {
        SyncLightQueueMaxFaces(48u);
        PublishLocalShadowTimeSliceInfo({});
        return;
    }

    const u64 render_ctx_addr = r->rbp - 0x8b0ull;
    const u64 ptrs_addr = *reinterpret_cast<const u64*>(r->rbp - 0xc08ull);
    const u32 count = *reinterpret_cast<const u32*>(r->rbp - 0xc00ull);
    if (ptrs_addr < 0x10000ull || count == 0u || count > 2048u) {
        return;
    }

    // Read live player physics position on EVERY frame (4 pointer derefs, 0-frame lag).
    // g_loc_px only updates every 16 frames (~1.3 m stale while sprinting!), which previously
    // caused player-held Torch classification and damping to jitter during running.
    float ref_pos[3]{0.0f, 0.0f, 0.0f};
    bool have_player_pos = ReadLocalPlayerPhysicsPosForHooks(ref_pos[0], ref_pos[1], ref_pos[2]);
    if (!have_player_pos && g_loc_has_pos.load(std::memory_order_relaxed)) {
        ref_pos[0] = g_loc_px.load(std::memory_order_relaxed);
        ref_pos[1] = g_loc_py.load(std::memory_order_relaxed);
        ref_pos[2] = g_loc_pz.load(std::memory_order_relaxed);
        have_player_pos =
            std::isfinite(ref_pos[0]) && std::isfinite(ref_pos[1]) && std::isfinite(ref_pos[2]);
    }
    bool have_ref = have_player_pos;
    if (!have_ref) {
        float cam_w[3]{};
        // Verified GXCullContext (sub_2290dd0): +0x10 View, +0x50 Proj, +0x90 ViewProj,
        // +0xd0 InvView (camToWorld, eye at +0x100), +0x280 6 world-space frustum planes.
        std::memcpy(cam_w, reinterpret_cast<const void*>(render_ctx_addr + 0x100ull), sizeof(cam_w));
        if (std::isfinite(cam_w[0]) && std::isfinite(cam_w[1]) && std::isfinite(cam_w[2])) {
            ref_pos[0] = cam_w[0];
            ref_pos[1] = cam_w[1];
            ref_pos[2] = cam_w[2];
            have_ref = true;
        }
    }
    if (!have_ref) {
        return;
    }

    // Stage 3A (RT Shadows): bypass 100% of raster local cubemap & spot shadow allocation by
    // clearing `wants_shadow` (+0xa0 point / +0x178 spot) and handing every shadowed/warm physical
    // light to `0x22a5ccd` (`ClusteredLightsPostShadowHook`) via our thread-local sidecar.
    if (rt_shadows_bypass) {
        constexpr u64 kPointLightAllocFnRt = ImageBase + 0xea0a20ull;
        constexpr u64 kSpotLightAllocFnRt = ImageBase + 0xea17c0ull;
        const auto* const lptrs = reinterpret_cast<const u64*>(ptrs_addr);
        g_tls_rt_shadow_sidecar.rbp = r->rbp;
        g_tls_rt_shadow_sidecar.cubemaps_bypassed = 0u;
        g_tls_rt_shadow_sidecar.entries.clear();
        g_tls_rt_shadow_sidecar.entries.reserve(std::min<u32>(count, 256u));

        std::array<BbGuestHooks::PointLightInspectEntry, 64u> rt_inspect_buf{};
        size_t rt_inspect_n = 0u;
        auto push_rt_inspect = [&](const float pos[3], float d_p, float hd, float dy_v, float rad,
                                   const float rgb[3], float luma, bool warm, u8 kind, bool muted,
                                   const char* status_str) {
            if (!inspect_on || rt_inspect_n >= rt_inspect_buf.size() || d_p > 35.0f) {
                return;
            }
            auto& e = rt_inspect_buf[rt_inspect_n++];
            e.key = ComputePointLightInspectKey(pos, rad);
            e.pos[0] = pos[0];
            e.pos[1] = pos[1];
            e.pos[2] = pos[2];
            e.d_player = d_p;
            e.horiz_d = hd;
            e.dy = dy_v;
            e.radius = rad;
            e.rgb[0] = rgb[0];
            e.rgb[1] = rgb[1];
            e.rgb[2] = rgb[2];
            e.luma = luma;
            e.is_warm = warm ? 1u : 0u;
            e.kind = kind;
            e.muted = muted ? 1u : 0u;
            std::snprintf(e.status, sizeof(e.status), "%s", status_str ? status_str : "");
        };

        for (u32 i = 0u; i < count; ++i) {
            const u64 p_addr = lptrs[i];
            if (p_addr < 0x10000ull) {
                continue;
            }
            auto* packed = reinterpret_cast<u8*>(p_addr);
            const u64 vtbl = *reinterpret_cast<const u64*>(packed);
            if (vtbl < 0x10000ull) {
                continue;
            }
            const u64 alloc_fn = *reinterpret_cast<const u64*>(vtbl + 0x18ull);
            if (alloc_fn == kSpotLightAllocFnRt) {
                if (packed[0x178] != 0u) {
                    float sh_dens = 0.0f;
                    std::memcpy(&sh_dens, packed + 0x90, sizeof(sh_dens));
                    const float eff_dens =
                        (std::isfinite(sh_dens) && sh_dens > 0.01f)
                            ? std::clamp(sh_dens, 0.25f, 1.0f)
                            : 0.96f;
                    g_tls_rt_shadow_sidecar.entries.push_back({p_addr, eff_dens});
                    ++g_tls_rt_shadow_sidecar.cubemaps_bypassed;
                    packed[0x178] = 0u;
                }
                continue;
            }
            if (alloc_fn != kPointLightAllocFnRt) {
                continue;
            }
            const u32 bucket = *reinterpret_cast<const u32*>(packed + 0x14);
            if (bucket != 0x65u && bucket != 0x6au) {
                continue;
            }

            float orig_world[4]{};
            float radius = 0.0f;
            float diff_rgb[3]{};
            std::memcpy(orig_world, packed + 0x80, sizeof(orig_world));
            std::memcpy(&radius, packed + 0x7c, sizeof(radius));
            std::memcpy(diff_rgb, packed + 0x30, sizeof(diff_rgb));
            if (!std::isfinite(orig_world[0]) || !std::isfinite(orig_world[1]) ||
                !std::isfinite(orig_world[2]) || !std::isfinite(radius) || radius <= 0.01f) {
                continue;
            }

            const float dx = orig_world[0] - ref_pos[0];
            const float dy = orig_world[1] - ref_pos[1];
            const float dz = orig_world[2] - ref_pos[2];
            const float horiz_d = std::sqrt(dx * dx + dz * dz);
            const float d_ref = std::sqrt(dx * dx + dy * dy + dz * dz);
            const float diff_luma = 0.2126f * std::max(0.0f, diff_rgb[0]) +
                                    0.7152f * std::max(0.0f, diff_rgb[1]) +
                                    0.0722f * std::max(0.0f, diff_rgb[2]);
            const float max_rgb = std::max({0.0f, diff_rgb[0], diff_rgb[1], diff_rgb[2]});
            const float light_energy = std::max(diff_luma, max_rgb * 0.60f);
            const bool is_warm =
                (diff_rgb[0] > diff_rgb[2] * 1.18f) && (diff_rgb[0] >= diff_rgb[1] * 0.85f);

            bool is_muted = mute_all;
            if (!is_muted && muted_key_count > 0u) {
                const u64 lkey = ComputePointLightInspectKey(orig_world, radius);
                for (size_t mi = 0u; mi < muted_key_count; ++mi) {
                    if (muted_keys[mi] == lkey) {
                        is_muted = true;
                        break;
                    }
                }
            }
            if (is_muted) {
                push_rt_inspect(orig_world, d_ref, horiz_d, dy, radius, diff_rgb, diff_luma,
                                is_warm, 0u, true, "muted");
                const float z3[3]{0.0f, 0.0f, 0.0f};
                std::memcpy(packed + 0x30, z3, sizeof(z3));
                std::memcpy(packed + 0x40, z3, sizeof(z3));
                packed[0xa0] = 0u;
                continue;
            }

            if (packed[0xa0] != 0u) {
                // Vanilla shadowed point light: unlimited RT shadows (no 8-cubemap score cap!),
                // 100% cubemap allocation bypassed.
                float sh_dens = 0.0f;
                std::memcpy(&sh_dens, packed + 0x9c, sizeof(sh_dens));
                const float eff_dens =
                    (std::isfinite(sh_dens) && sh_dens > 0.01f)
                        ? std::clamp(sh_dens, 0.25f, 1.0f)
                        : 0.96f;
                if (d_ref <= 185.0f) {
                    g_tls_rt_shadow_sidecar.entries.push_back({p_addr, eff_dens});
                }
                push_rt_inspect(orig_world, d_ref, horiz_d, dy, radius, diff_rgb, diff_luma,
                                is_warm, 0u, false, "rt-van");
                ++g_tls_rt_shadow_sidecar.cubemaps_bypassed;
                packed[0xa0] = 0u;
                continue;
            }

            // Unshadowed point light: promote all warm physical fire/torch/lantern/brazier lights
            // while excluding invisible cool ambient/route fill lights and player center aura.
            const bool is_player_center_aura =
                have_player_pos && horiz_d < 0.10f && dy > 0.25f && dy < 1.95f &&
                light_energy < 0.35f;
            if (is_warm && !is_player_center_aura && radius >= 1.2f && radius <= 36.0f &&
                light_energy >= 0.015f && d_ref <= 185.0f) {
                g_tls_rt_shadow_sidecar.entries.push_back({p_addr, 0.96f});
                push_rt_inspect(orig_world, d_ref, horiz_d, dy, radius, diff_rgb, diff_luma,
                                is_warm, 1u, false, "rt-warm");
            } else {
                push_rt_inspect(orig_world, d_ref, horiz_d, dy, radius, diff_rgb, diff_luma,
                                is_warm, 2u, false, is_player_center_aura ? "aura" : "rt-unsh");
            }
        }

        if (inspect_on) {
            std::sort(rt_inspect_buf.begin(), rt_inspect_buf.begin() + ptrdiff_t(rt_inspect_n),
                      [](const BbGuestHooks::PointLightInspectEntry& a,
                         const BbGuestHooks::PointLightInspectEntry& b) noexcept {
                          return a.d_player < b.d_player;
                      });
            const size_t keep = std::min(rt_inspect_n, kLightInspectCap);
            std::lock_guard<std::mutex> lk(g_light_inspect_mutex);
            for (size_t k = 0u; k < keep; ++k) {
                g_light_inspect_snap[k] = rt_inspect_buf[k];
            }
            g_light_inspect_count = keep;
        }

        SyncLightQueueMaxFaces(48u);
        PublishLocalShadowTimeSliceInfo({});
        return;
    }

    const bool expanded = g_dyn_shadow_pool_expanded.load(std::memory_order_acquire);
    const int pool_cap_cubes = g_dyn_shadow_pool_cap_cubes.load(std::memory_order_acquire);
    const bool ext_faces_active =
        (mode >= 2) && expanded && DynShadowExtFacesEnabled() &&
        g_dyn_shadow_ext_hook_installed.load(std::memory_order_acquire) && (pool_cap_cubes > 8);
    const u32 target_max_faces =
        ext_faces_active
            ? static_cast<u32>(std::clamp(pool_cap_cubes * 6, 48,
                                          int(BbDynShadow::kMaxLocalShadowFaces)))
            : 48u;
    SyncLightQueueMaxFaces(target_max_faces);
    const int face_cap = static_cast<int>(target_max_faces);
    const int sq = BbSettings::Get().shadow_quality.load(std::memory_order_relaxed);
    const int min_tier = (expanded && sq <= 1) ? 1 : 0;
    const int max_lod0 = expanded ? ((sq <= 1) ? 0 : ((sq == 2) ? 3 : 4)) : 2;
    static const int env_max_promo = []() -> int {
        if (const char* env = std::getenv("BB_DYN_SHADOW_MAX_PROMOTED"); env && env[0] != '\0') {
            char* end = nullptr;
            const long v = std::strtol(env, &end, 10);
            if (end != env && v >= 0 && v <= 24) {
                return static_cast<int>(v);
            }
        }
        return -1;
    }();
    const bool allow_promote = (mode >= 2) && DynShadowPromoteEnabled();
    const bool balanced_mode = (mode == 3);
    // Phase 1 (144-face extended local shadows): Balanced=12, High=16, Ultra=24 simultaneous
    // cubemaps (up to 144 faces via viewIdx banks 0/8/9); stock 48-face fallback keeps 5/6/7.
    const int max_total_cfg =
        (env_max_promo >= 0)
            ? std::clamp(env_max_promo + 1, 1, ext_faces_active ? pool_cap_cubes : 8)
            : BbDynShadow::ComputeEnhancedDynShadowMaxTotal(mode, sq,
                                                            ext_faces_active ? pool_cap_cubes : 8,
                                                            ext_faces_active);
    const int max_promoted_cfg =
        (env_max_promo >= 0)
            ? std::min(env_max_promo, ext_faces_active ? pool_cap_cubes : 8)
            : (ext_faces_active ? max_total_cfg : ((sq <= 1) ? 4 : ((sq == 2) ? 5 : 7)));

    struct PromoCandidate {
        u8* packed = nullptr;
        int slot_idx = -1;
        int vis_faces = 6;
        u64 prev_frame_id = 0;
        bool is_new = false;
        bool was_promoted = false;
        bool is_player_held = false;
        bool is_hand_lantern = false;
        bool is_warm = false;
        bool balanced_blocked = false;
        bool hiz_blocked = false;
        bool exiting_hiz_occl = false;
        bool in_frustum = true;
        float orig_world[4]{};
        float radius = 0.0f;
        float d_player = 0.0f;
        float d_eff = 0.0f;
        float horiz_d = 0.0f;
        float dy = 0.0f;
        float diff_luma = 0.0f;
        float spec_luma = 0.0f;
        float score = 0.0f;
    };

    static constexpr float kTierScores[4] = {0.05f, 0.25f, 1.0f, 5.0f};
    constexpr u64 kPointLightAllocFn = ImageBase + 0xea0a20ull;
    constexpr u64 kSpotLightAllocFn = ImageBase + 0xea17c0ull;

    std::scoped_lock lk{g_dyn_shadow_mutex};
    const u64 now_us = SteadyNowUsDyn();
    const bool long_pause = (g_dyn_shadow_frame_start_us != 0ull &&
                             now_us > g_dyn_shadow_frame_start_us &&
                             (now_us - g_dyn_shadow_frame_start_us) > 500000ull);
    const bool mode_changed = (g_dyn_shadow_last_mode != mode);
    g_dyn_shadow_last_mode = mode;
    if (g_dyn_shadow_frame_start_us != 0ull && now_us > g_dyn_shadow_frame_start_us) {
        g_dyn_shadow_dt = std::clamp(float(now_us - g_dyn_shadow_frame_start_us) * 1.0e-6f,
                                     0.001f, 0.10f);
    } else {
        g_dyn_shadow_dt = 1.0f / 60.0f;
    }
    g_dyn_shadow_frame_start_us = now_us;
    g_dyn_shadow_last_call_us = now_us;
    const u64 fid = ++g_dyn_shadow_frame_id;
    g_dyn_shadow_preloop_fid = fid;
    g_dyn_shadow_near_count = 0;
    const float dt = g_dyn_shadow_dt;
    g_dyn_shadow_smooth_dt += (dt - g_dyn_shadow_smooth_dt) * 0.15f;
    const u32 ts_stride =
        (mode >= 1) ? ComputeLocalShadowTimeSliceStride(g_dyn_shadow_smooth_dt) : 1u;
    BbGuestHooks::LocalShadowTimeSliceInfo ts_pub{};
    if (have_player_pos) {
        ts_pub.player_pos[0] = ref_pos[0];
        ts_pub.player_pos[1] = ref_pos[1];
        ts_pub.player_pos[2] = ref_pos[2];
        ts_pub.flags = 1u;
    }
    ts_pub.stride = ts_stride;
    PublishLocalShadowTimeSliceInfo(ts_pub);

    // Extract and self-verify the main camera's 6 world-space frustum planes from
    // `GXCullContext` at `render_ctx_addr` (verified in sub_2290dd0 / sub_2291c30:
    //   +0x10 View, +0x50 Proj, +0x90 ViewProj, +0xd0 InvView/camToWorld,
    //   +0x120 GXCullVolume -> +0x280..+0x2d0 6 world-space frustum planes where
    //   `dot(pl.xyz, P) + pl.w <= 0` = inside)
    // so `LocalShadowFaceCullHook` can skip cubemap faces 100% outside the main camera frustum.
    g_dyn_shadow_cam_planes_valid = false;
    bool have_cam_basis = false;
    float cam_eye_w[3]{0.0f, 0.0f, 0.0f};
    float cam_fwd_w[3]{0.0f, 0.0f, 1.0f};
    if (DynShadowFaceCullEnabled()) {
        float cam_to_world[4][4]{};
        float raw_planes[6][4]{};
        std::memcpy(cam_to_world, reinterpret_cast<const void*>(render_ctx_addr + 0xd0ull),
                    sizeof(cam_to_world));
        std::memcpy(raw_planes, reinterpret_cast<const void*>(render_ctx_addr + 0x280ull),
                    sizeof(raw_planes));
        const float fx = cam_to_world[2][0];
        const float fy = cam_to_world[2][1];
        const float fz = cam_to_world[2][2];
        const float flen = std::sqrt(fx * fx + fy * fy + fz * fz);
        bool finite_ok = std::isfinite(flen) && flen > 0.95f && flen < 1.05f &&
                         std::isfinite(cam_to_world[3][0]) && std::isfinite(cam_to_world[3][1]) &&
                         std::isfinite(cam_to_world[3][2]);
        for (int j = 0; j < 6 && finite_ok; ++j) {
            const float nx = raw_planes[j][0];
            const float ny = raw_planes[j][1];
            const float nz = raw_planes[j][2];
            const float nd = raw_planes[j][3];
            const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
            if (!std::isfinite(len) || len < 1.0e-5f || !std::isfinite(nd)) {
                finite_ok = false;
                break;
            }
            const float inv = 1.0f / len;
            g_dyn_shadow_cam_planes[j][0] = nx * inv;
            g_dyn_shadow_cam_planes[j][1] = ny * inv;
            g_dyn_shadow_cam_planes[j][2] = nz * inv;
            g_dyn_shadow_cam_planes[j][3] = nd * inv;
        }
        if (finite_ok) {
            auto pt_inside = [&](float x, float y, float z) noexcept -> bool {
                for (int j = 0; j < 6; ++j) {
                    const float d = g_dyn_shadow_cam_planes[j][0] * x +
                                    g_dyn_shadow_cam_planes[j][1] * y +
                                    g_dyn_shadow_cam_planes[j][2] * z +
                                    g_dyn_shadow_cam_planes[j][3];
                    if (d > 0.0f) {
                        return false;
                    }
                }
                return true;
            };
            const float ex = cam_to_world[3][0];
            const float ey = cam_to_world[3][1];
            const float ez = cam_to_world[3][2];
            const bool plus_in = pt_inside(ex + fx * 3.0f, ey + fy * 3.0f, ez + fz * 3.0f);
            const bool minus_in = pt_inside(ex - fx * 3.0f, ey - fy * 3.0f, ez - fz * 3.0f);
            if (plus_in != minus_in) {
                g_dyn_shadow_cam_fwd_sign = plus_in ? 1.0f : -1.0f;
                g_dyn_shadow_cam_planes_valid = true;
                g_dyn_shadow_cam_thread = std::this_thread::get_id();
                cam_eye_w[0] = ex;
                cam_eye_w[1] = ey;
                cam_eye_w[2] = ez;
                const float inv_f = g_dyn_shadow_cam_fwd_sign / flen;
                cam_fwd_w[0] = fx * inv_f;
                cam_fwd_w[1] = fy * inv_f;
                cam_fwd_w[2] = fz * inv_f;
                have_cam_basis = true;
            }
        }
    }

    float player_step = 0.0f;
    bool player_teleported = false;
    if (have_player_pos) {
        if (g_dyn_has_prev_player) {
            const float px = ref_pos[0] - g_dyn_prev_player[0];
            const float py = ref_pos[1] - g_dyn_prev_player[1];
            const float pz = ref_pos[2] - g_dyn_prev_player[2];
            const float d = std::sqrt(px * px + py * py + pz * pz);
            player_step = (d < 5.0f) ? d : 0.0f;
            player_teleported = (d > 10.0f);
        }
        g_dyn_prev_player[0] = ref_pos[0];
        g_dyn_prev_player[1] = ref_pos[1];
        g_dyn_prev_player[2] = ref_pos[2];
        g_dyn_has_prev_player = true;
    }
    if (mode_changed || long_pause || player_teleported) {
        g_dyn_shadow_instant_until_us = now_us + 500000ull;
    }

    // Phase 2: GPU Hi-Z Point-Light Sphere Occlusion Culling (CPU 1 consumer & query producer).
    // Fail-open on rapid camera turns (> ~10 deg/frame), camera teleports (> 1.5 m), stale GPU
    // readbacks (> 6 frames or BB_GPU_GBUF_MDI=0 / hiz_active=0), or BB_DYN_SHADOW_HIZ_CULL=0.
    float cam_fwd_dot = 1.0f;
    float cam_step_m = 0.0f;
    if (have_cam_basis && g_dyn_has_prev_cam) {
        cam_fwd_dot = cam_fwd_w[0] * g_dyn_prev_cam_fwd[0] +
                      cam_fwd_w[1] * g_dyn_prev_cam_fwd[1] +
                      cam_fwd_w[2] * g_dyn_prev_cam_fwd[2];
        const float cdx = cam_eye_w[0] - g_dyn_prev_cam_eye[0];
        const float cdy = cam_eye_w[1] - g_dyn_prev_cam_eye[1];
        const float cdz = cam_eye_w[2] - g_dyn_prev_cam_eye[2];
        cam_step_m = std::sqrt(cdx * cdx + cdy * cdy + cdz * cdz);
    }
    const bool cam_hiz_guard = BbDynShadow::IsDynShadowHizCameraGuardTriggered(
        have_cam_basis, g_dyn_has_prev_cam, cam_fwd_dot, cam_step_m);
    if (have_cam_basis) {
        g_dyn_prev_cam_eye[0] = cam_eye_w[0];
        g_dyn_prev_cam_eye[1] = cam_eye_w[1];
        g_dyn_prev_cam_eye[2] = cam_eye_w[2];
        g_dyn_prev_cam_fwd[0] = cam_fwd_w[0];
        g_dyn_prev_cam_fwd[1] = cam_fwd_w[1];
        g_dyn_prev_cam_fwd[2] = cam_fwd_w[2];
        g_dyn_has_prev_cam = true;
    } else {
        g_dyn_has_prev_cam = false;
    }
    const bool hiz_cull_enabled = (mode >= 2) && allow_promote && DynShadowHizCullEnabled();
    BbGuestHooks::DynShadowHizResult hiz_res{};
    const bool have_hiz_res = hiz_cull_enabled && BbGuestHooks::ReadDynShadowHizResult(hiz_res);
    const bool hiz_fresh =
        have_hiz_res && (hiz_res.query_gen <= fid) &&
        ((fid - hiz_res.query_gen) <= BbDynShadow::kDynShadowHizMaxStaleFrames);
    const bool hiz_fail_open =
        !hiz_cull_enabled || !hiz_fresh || cam_hiz_guard || player_teleported || long_pause ||
        mode_changed;
    if (hiz_fail_open) {
        for (auto& sl : g_dyn_shadow_tracks) {
            sl.hiz_occluded_frames = 0u;
        }
    } else if (hiz_res.query_gen > g_dyn_hiz_last_applied_gen) {
        g_dyn_hiz_last_applied_gen = hiz_res.query_gen;
        if (!g_dyn_hiz_active_logged.exchange(true, std::memory_order_relaxed)) {
            std::printf("[DynShadow] GPU Hi-Z point-light occlusion culling active "
                        "(reusing VkGbufMdiPass 1024x512 Max-Z pyramid, r_pad=1.05x+0.35m, "
                        "4x4 sphere, 6-frame hyst)\n");
        }
        const u32 n_res = std::min<u32>(hiz_res.count, u32(BbGuestHooks::kDynShadowHizMaxLights));
        for (u32 k = 0u; k < n_res; ++k) {
            const u16 sid = hiz_res.slot_ids[k];
            if (sid < kDynShadowTrackCapacity && g_dyn_shadow_tracks[sid].active) {
                const bool vis = ((hiz_res.vis_mask >> k) & 1ull) != 0ull;
                g_dyn_shadow_tracks[sid].hiz_occluded_frames =
                    BbDynShadow::UpdateDynShadowHizOcclusionFrames(
                        g_dyn_shadow_tracks[sid].hiz_occluded_frames, vis, false);
            }
        }
    }
    BbGuestHooks::DynShadowHizQueryBatch hiz_query{};
    int hiz_occl_count = 0;

    const bool do_dump =
        DynShadowDumpEnabled() &&
        (g_dyn_shadow_last_dump_us == 0ull || (now_us - g_dyn_shadow_last_dump_us) > 3000000ull);
    if (do_dump) {
        g_dyn_shadow_last_dump_us = now_us;
        const u64 f_tested = g_dyn_shadow_faces_tested.load(std::memory_order_relaxed);
        const u64 f_culled = g_dyn_shadow_faces_culled.load(std::memory_order_relaxed);
        std::printf("[DynShadow-Dump] Frame %llu (count=%u, player=(%.2f,%.2f,%.2f), sq=%d, "
                    "fcull=%llu/%llu=%.1f%%):\n",
                    static_cast<unsigned long long>(fid), count, ref_pos[0], ref_pos[1], ref_pos[2],
                    sq, static_cast<unsigned long long>(f_culled),
                    static_cast<unsigned long long>(f_tested),
                    f_tested ? (100.0 * double(f_culled) / double(f_tested)) : 0.0);
    }

    struct NativeCandidate {
        u8* packed = nullptr;
        u32 bucket = 0;
        int vis_faces = 6;
        float orig_world[4]{};
        float radius = 0.0f;
        float d_player = 0.0f;
        float d_eff = 0.0f;
        float horiz_d = 0.0f;
        float dy = 0.0f;
        float diff_rgb[3]{};
        float spec_luma = 0.0f;
        bool behind_cam = false;
        bool in_frustum = true;
    };

    const auto* const light_ptrs = reinterpret_cast<const u64*>(ptrs_addr);
    int spot_shadow_faces = 0;
    int lod0_used = 0;
    bool any_viewmat_ok = false;

    std::array<NativeCandidate, 64> native_lights{};
    size_t num_native = 0;
    std::array<PromoCandidate, 64> candidates{};
    size_t num_candidates = 0;
    bool has_player_held = false;

    auto compute_vis_faces = [&](const float pos[3], float rad) noexcept -> int {
        if (!g_dyn_shadow_cam_planes_valid || !DynShadowFaceCullEnabled()) {
            return 6;
        }
        return BbDynShadow::CountVisibleCubemapFaces(pos, rad, g_dyn_shadow_cam_planes);
    };

    std::array<BbGuestHooks::PointLightInspectEntry, 64u> inspect_buf{};
    size_t inspect_n = 0;
    auto push_inspect = [&](const float pos[3], float d_p, float hd, float dy_v, float rad,
                            const float rgb[3], float luma, bool warm, u8 kind, bool muted,
                            const char* status_str) {
        if (!inspect_on || inspect_n >= inspect_buf.size() || d_p > 35.0f) {
            return;
        }
        auto& e = inspect_buf[inspect_n++];
        e.key = ComputePointLightInspectKey(pos, rad);
        e.pos[0] = pos[0];
        e.pos[1] = pos[1];
        e.pos[2] = pos[2];
        e.d_player = d_p;
        e.horiz_d = hd;
        e.dy = dy_v;
        e.radius = rad;
        e.rgb[0] = rgb[0];
        e.rgb[1] = rgb[1];
        e.rgb[2] = rgb[2];
        e.luma = luma;
        e.is_warm = warm ? 1u : 0u;
        e.kind = kind;
        e.muted = muted ? 1u : 0u;
        std::snprintf(e.status, sizeof(e.status), "%s", status_str ? status_str : "");
    };

    // Whole-light main-camera frustum sphere test: if a point light's entire sphere of influence
    // `(orig_world, radius + 0.75 m)` lies strictly outside ANY of the 6 verified camera frustum
    // planes, zero visible screen pixels can ever receive photons from it -> skip all 6 faces on
    // CPU 1a, CPU 2, CPU 3, and GPU with 0.00 visual difference (0.75 m margin pre-warms cubemaps
    // slightly before the screen edge without pulling distant yard lamps through indoor walls).
    auto light_sphere_outside_camera = [&](const float pos[3], float rad,
                                           float dist_player) noexcept -> bool {
        if (!g_dyn_shadow_cam_planes_valid || dist_player <= 2.5f) {
            return false;
        }
        const float r_pad = rad + 0.75f;
        for (int j = 0; j < 6; ++j) {
            const float d = g_dyn_shadow_cam_planes[j][0] * pos[0] +
                            g_dyn_shadow_cam_planes[j][1] * pos[1] +
                            g_dyn_shadow_cam_planes[j][2] * pos[2] +
                            g_dyn_shadow_cam_planes[j][3];
            if (d > r_pad) {
                return true;
            }
        }
        return false;
    };

    auto eval_frustum_pos = [&](const float pos[3], float& out_max_pd, float& out_cos_v,
                                float& out_player_fwd_d) noexcept -> bool {
        if (!have_cam_basis) {
            out_max_pd = -1.0f;
            out_cos_v = 1.0f;
            out_player_fwd_d = 1.0f;
            return false;
        }
        float max_pd = -1.0e9f;
        for (int j = 0; j < 6; ++j) {
            const float pd = g_dyn_shadow_cam_planes[j][0] * pos[0] +
                             g_dyn_shadow_cam_planes[j][1] * pos[1] +
                             g_dyn_shadow_cam_planes[j][2] * pos[2] +
                             g_dyn_shadow_cam_planes[j][3];
            if (pd > max_pd) {
                max_pd = pd;
            }
        }
        const float vx = pos[0] - cam_eye_w[0];
        const float vy = pos[1] - cam_eye_w[1];
        const float vz = pos[2] - cam_eye_w[2];
        const float vlen = std::sqrt(vx * vx + vy * vy + vz * vz);
        out_max_pd = max_pd;
        out_cos_v =
            (vlen > 1e-4f)
                ? ((vx * cam_fwd_w[0] + vy * cam_fwd_w[1] + vz * cam_fwd_w[2]) / vlen)
                : 1.0f;
        out_player_fwd_d = (pos[0] - ref_pos[0]) * cam_fwd_w[0] +
                           (pos[1] - ref_pos[1]) * cam_fwd_w[1] +
                           (pos[2] - ref_pos[2]) * cam_fwd_w[2];
        return true;
    };

    // Pass 1: Collect active vanilla shadowed point lights (never resurrecting distant lights
    // already culled by PS4 with score > 15), count shadowed spotlights for exact 48-face
    // pool headroom, and collect Bucket A promotion candidates.
    for (u32 i = 0; i < count; ++i) {
        const u64 p_addr = light_ptrs[i];
        if (p_addr < 0x10000ull) {
            continue;
        }
        auto* packed = reinterpret_cast<u8*>(p_addr);
        const u64 vtbl = *reinterpret_cast<const u64*>(packed);
        if (vtbl < 0x10000ull) {
            continue;
        }
        const u64 alloc_fn = *reinterpret_cast<const u64*>(vtbl + 0x18ull);
        if (alloc_fn == kSpotLightAllocFn) {
            // Verified GXPackedSpotLight (0xea17c0): +0x178 = wants_shadow, +0x210 = lod_score (<=15).
            if (packed[0x178] != 0u) {
                float spot_score = 0.0f;
                std::memcpy(&spot_score, packed + 0x210, sizeof(spot_score));
                if (std::isfinite(spot_score) && spot_score <= 15.0f) {
                    ++spot_shadow_faces;
                }
            }
            continue;
        }
        if (alloc_fn != kPointLightAllocFn) {
            continue;
        }

        const u32 bucket = *reinterpret_cast<const u32*>(packed + 0x14);
        if (bucket != 0x65u && bucket != 0x6au) {
            continue;
        }

        float orig_world[4]{};
        float radius = 0.0f;
        float diff_rgb[3]{};
        float spec_luma = 0.0f;
        std::memcpy(orig_world, packed + 0x80, sizeof(orig_world));
        std::memcpy(&radius, packed + 0x7c, sizeof(radius));
        std::memcpy(diff_rgb, packed + 0x30, sizeof(diff_rgb));
        std::memcpy(&spec_luma, packed + 0x4c, sizeof(spec_luma));
        if (!std::isfinite(orig_world[0]) || !std::isfinite(orig_world[1]) ||
            !std::isfinite(orig_world[2]) || !std::isfinite(radius) || radius <= 0.01f) {
            continue;
        }

        const float dx = orig_world[0] - ref_pos[0];
        const float dy = orig_world[1] - ref_pos[1];
        const float dz = orig_world[2] - ref_pos[2];
        const float horiz_d = std::sqrt(dx * dx + dz * dz);
        const float d_player = std::sqrt(dx * dx + dy * dy + dz * dz);
        const float d_eff = BbDynShadow::ComputeDynShadowEffectiveDist(d_player, radius);
        const float diff_luma =
            0.2126f * std::max(0.0f, diff_rgb[0]) + 0.7152f * std::max(0.0f, diff_rgb[1]) +
            0.0722f * std::max(0.0f, diff_rgb[2]);
        // Warm deep-orange firelights in low-exposure interiors (e.g. Hunter's Dream Workshop)
        // have low linear G/B so Rec.709 luma under-weights them ~3x vs cool white lights; blend
        // max channel so dim orange lanterns/fireplaces aren't starved below promotion gates.
        const float max_rgb = std::max({0.0f, diff_rgb[0], diff_rgb[1], diff_rgb[2]});
        const float light_energy = std::max(diff_luma, max_rgb * 0.60f);
        const bool is_warm = (diff_rgb[0] > diff_rgb[2] * 1.18f) && (diff_rgb[0] >= diff_rgb[1] * 0.85f);

        bool is_muted = mute_all;
        if (!is_muted && muted_key_count > 0u) {
            const u64 lkey = ComputePointLightInspectKey(orig_world, radius);
            for (size_t mi = 0u; mi < muted_key_count; ++mi) {
                if (muted_keys[mi] == lkey) {
                    is_muted = true;
                    break;
                }
            }
        }
        if (is_muted) {
            const float z3[3]{0.0f, 0.0f, 0.0f};
            std::memcpy(packed + 0x30, z3, sizeof(z3));
            std::memcpy(packed + 0x40, z3, sizeof(z3));
            packed[0xa0] = 0u;
            push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, diff_luma, is_warm,
                         2u, true, "MUTED");
            continue;
        }

        if (mode < 1) {
            push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, diff_luma, is_warm,
                         packed[0xa0] ? 0u : 2u, false, packed[0xa0] ? "NATIVE" : "unshadowed");
            continue;
        }

        if (packed[0xa0] != 0u) {
            // Native vanilla shadowed point light (e.g. Hunter's Dream Fireplace, major bonfires).
            // Never resurrect distant lights already culled by PS4 (score > 15.0f), which
            // otherwise overflow the 48-face pool and starve the player's Torch!
            float orig_score = 0.0f;
            std::memcpy(&orig_score, packed + 0x98, sizeof(orig_score));
            if (!std::isfinite(orig_score) || orig_score > 15.0f) {
                push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, diff_luma, is_warm,
                             2u, false, "native:culled");
                continue;
            }
            if (light_sphere_outside_camera(orig_world, radius, d_player)) {
                packed[0xa0] = 0u;
                push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, diff_luma, is_warm,
                             2u, false, "native:frustum");
                continue;
            }
            push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, diff_luma, is_warm,
                         0u, false, "NATIVE");
            if (num_native < native_lights.size()) {
                auto& nc = native_lights[num_native++];
                nc.packed = packed;
                nc.bucket = bucket;
                nc.vis_faces = compute_vis_faces(orig_world, radius);
                std::memcpy(nc.orig_world, orig_world, sizeof(orig_world));
                nc.radius = radius;
                nc.d_player = d_player;
                nc.d_eff = d_eff;
                nc.horiz_d = horiz_d;
                nc.dy = dy;
                std::memcpy(nc.diff_rgb, diff_rgb, sizeof(diff_rgb));
                nc.spec_luma = spec_luma;
                float nc_max_pd = -1.0f;
                float nc_cos_v = 1.0f;
                float nc_player_fwd_d = 1.0f;
                if (eval_frustum_pos(orig_world, nc_max_pd, nc_cos_v, nc_player_fwd_d)) {
                    nc.behind_cam = BbDynShadow::IsDynShadowBehindCameraNative(
                        nc_max_pd, nc_cos_v, d_player, nc_player_fwd_d);
                    nc.in_frustum = (nc_max_pd <= 0.5f);
                } else {
                    nc.behind_cam = false;
                    nc.in_frustum = true;
                }
            } else {
                // Prevent overflow lights beyond tracking capacity from silently consuming pool faces.
                packed[0xa0] = 0u;
            }
            continue;
        }

        if (!allow_promote) {
            push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, diff_luma, is_warm,
                         2u, false, "unshadowed");
            continue;
        }

        // Unshadowed point light: apply outer filter first, then slot-backed hysteretic filter so
        // breathing/flickering bonfires never flip-flop every ~1.5 s at mid/far distances.
        const char* skip_reason = nullptr;
        if (radius < 1.5f || radius > 36.0f) {
            skip_reason = "radius";
        } else if (!is_warm) {
            // Verified across Bloodborne BTL files (m24_01, m24_00, m21_00, m26_00): 100% of
            // unshadowed cool Bucket A lights (_造船所, _ルートライト, _下水道, _ドア前, _避難所会話用)
            // are invisible mid-air ambient/route fill lights with no physical lamp mesh. Never
            // promote them to cast shadows (vanilla shadowed cool lights in Bucket C stay untouched).
            skip_reason = "cool_fill";
        } else if (d_eff > 36.0f) {
            skip_reason = "far";
        } else if (light_sphere_outside_camera(orig_world, radius, d_player)) {
            skip_reason = "offscreen";
        } else if (light_energy < 0.005f) {
            // Only hard-skip truly extinguished lights before slot hysteresis so a brief
            // LightBlinkCtrl / OrganicFireFlicker dip NEVER bypasses `was_promoted` and kills a shadow!
            skip_reason = "dim";
        }

        if (skip_reason != nullptr) {
            push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, light_energy, is_warm,
                         2u, false, skip_reason);
            if (do_dump && d_player < 20.0f) {
                std::printf("  [skip:%s] b=%#x r=%.2f d=%.2f hd=%.2f dy=%.2f rgb=(%.2f,%.2f,%.2f) sl=%.2f\n",
                            skip_reason, bucket, radius, d_player, horiz_d, dy, diff_rgb[0],
                            diff_rgb[1], diff_rgb[2], spec_luma);
            }
            continue;
        }

        bool is_new = false;
        const int sidx =
            MatchOrAllocDynShadowSlot(fid, now_us, orig_world, radius, d_player, min_tier, is_new);
        auto& slot = g_dyn_shadow_tracks[size_t(sidx)];
        const u64 prev_fid = slot.last_frame_id;
        slot.last_frame_id = fid;
        slot.last_seen_us = now_us;
        slot.raw_pos[0] = orig_world[0];
        slot.raw_pos[1] = orig_world[1];
        slot.raw_pos[2] = orig_world[2];
        slot.radius = radius;
        if (is_new || slot.smooth_luma <= 0.001f) {
            slot.smooth_luma = light_energy;
        } else {
            const float luma_a = 1.0f - std::exp(-std::clamp(dt, 0.001f, 0.10f) * 0.85f);
            slot.smooth_luma += (light_energy - slot.smooth_luma) * luma_a;
        }
        UpdateStationaryWorldFlag(slot, orig_world, horiz_d, player_step, now_us);

        // Hysteretic distance & brightness gates aligned with `ComputeDynShadowDistFade(d_eff)`:
        // entry at `d_eff <= 32.5 m` starts at `dist_fade = 0.0625` (no 0.00 -> 0.43 pop-in),
        // exit at `d_eff > 34.5 m` stays promoted past full fade-out (`33.0 m`).
        const bool was_promoted = !is_new && slot.promoted_last_frame;
        if (was_promoted) {
            if (d_eff > 34.5f) {
                skip_reason = "far_exit";
            } else if (slot.smooth_luma < 0.02f) {
                skip_reason = "dim_exit";
            }
        } else {
            if (d_eff > 32.5f) {
                skip_reason = "far";
            } else if (light_energy < 0.045f) {
                skip_reason = "dim";
            }
        }

        // Velocity-aware Player Fill-Light rejection:
        // Stationary world lights (e.g. Oedon Chapel's center moonlight) NEVER get rejected even
        // when the Hunter walks directly underneath them, while the invisible Player Fill-Light
        // locked to the Hunter's torso (<0.42 m, moving with the Hunter) is always excluded.
        if (skip_reason == nullptr && have_player_pos && !slot.is_stationary_world) {
            if (!is_warm && horiz_d < 0.42f && dy > 0.15f && dy < 2.20f) {
                skip_reason = "player_fill";
            } else if (horiz_d < 0.10f && dy > 0.25f && dy < 1.95f && light_energy < 0.35f) {
                skip_reason = "player_center";
            }
        }
        if (skip_reason != nullptr) {
            slot.promoted_last_frame = false;
            slot.was_lod0 = false;
            slot.is_hand_lantern = false;
            slot.was_hiz_occluded_last_frame = false;
            slot.hiz_occluded_frames = 0u;
            slot.promo_fade = 0.0f;
            push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, light_energy, is_warm,
                         2u, false, skip_reason);
            if (do_dump && d_player < 20.0f) {
                std::printf("  [skip:%s] b=%#x r=%.2f d=%.2f hd=%.2f dy=%.2f rgb=(%.2f,%.2f,%.2f) "
                            "sl=%.2f stat=%d\n",
                            skip_reason, bucket, radius, d_player, horiz_d, dy, diff_rgb[0],
                            diff_rgb[1], diff_rgb[2], spec_luma, int(slot.is_stationary_world));
            }
            continue;
        }

        if (num_candidates >= candidates.size()) {
            continue;
        }

        const bool is_player_held =
            have_player_pos && !slot.is_stationary_world && !slot.ever_far_from_player && is_warm &&
            horiz_d <= 1.65f && dy >= -0.25f && dy <= 2.50f && radius >= 1.5f && radius <= 22.0f;
        const bool is_hand_lantern = BbDynShadow::ClassifyPlayerHandLantern(
            is_player_held, !is_new && slot.is_hand_lantern, horiz_d, dy);
        slot.is_hand_lantern = is_hand_lantern;

        // If this light just re-entered the camera frustum (was not seen on the previous frame),
        // reset Hi-Z occlusion hysteresis so turning toward a doorway has 0-frame lag.
        if (is_new || (prev_fid + 1ull != fid)) {
            slot.hiz_occluded_frames = 0u;
            slot.was_hiz_occluded_last_frame = false;
        }

        // Enhanced (Balanced) [mode == 3]: keep player-held Torch/Hand Lantern and all stationary
        // world lights (lamps, candles, fireplaces, streetlamps, bonfires), while skipping moving /
        // non-stationary enemy/NPC torches (with smooth 0.25 s fade-out if previously promoted).
        const bool balanced_blocked =
            balanced_mode && !is_player_held && (!slot.is_stationary_world || slot.is_moving_carrier);
        if (balanced_blocked && slot.promo_fade <= 0.01f) {
            slot.promoted_last_frame = false;
            slot.was_lod0 = false;
            slot.was_hiz_occluded_last_frame = false;
            slot.hiz_occluded_frames = 0u;
            slot.promo_fade = 0.0f;
            push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, light_energy, is_warm,
                         2u, false, "balanced_npc");
            continue;
        }

        // Phase 2: GPU Hi-Z Point-Light Sphere Occlusion Culling (strictly for promoted lights
        // outside near-player fail-open zone).
        // CRITICAL: Decouple occlusion-application fail-open from GPU query submission so Frame 0
        // bootstrap (`!have_hiz_res`) and sharp camera turns (`cam_hiz_guard`) ALWAYS keep feeding
        // `hiz_query` to the GPU (preventing a bootstrap/stale deadlock), while occluded lights
        // also keep re-submitting every frame for 0-frame disocclusion when stepping around corners.
        const bool bypass_hiz =
            !hiz_cull_enabled ||
            BbDynShadow::ShouldBypassDynShadowHizCull(is_player_held, d_player, radius);
        if (bypass_hiz || hiz_fail_open || balanced_blocked) {
            slot.hiz_occluded_frames = 0u;
        }
        if (BbDynShadow::ShouldSubmitDynShadowHizQuery(hiz_cull_enabled, bypass_hiz,
                                                       balanced_blocked)) {
            if (hiz_query.count < BbGuestHooks::kDynShadowHizMaxLights) {
                const u32 qi = hiz_query.count++;
                hiz_query.spheres[qi * 4u + 0u] = orig_world[0];
                hiz_query.spheres[qi * 4u + 1u] = orig_world[1];
                hiz_query.spheres[qi * 4u + 2u] = orig_world[2];
                hiz_query.spheres[qi * 4u + 3u] = BbDynShadow::ComputeDynShadowHizTestRadius(radius);
                hiz_query.slot_ids[qi] = static_cast<u16>(sidx);
            } else {
                slot.hiz_occluded_frames = 0u; // Batch cap overflow -> fail-open
            }
        }
        const bool hiz_blocked =
            !bypass_hiz && !hiz_fail_open && !balanced_blocked &&
            (slot.hiz_occluded_frames >= BbDynShadow::kDynShadowHizHideFrames);
        const bool exiting_hiz_occl = !hiz_blocked && slot.was_hiz_occluded_last_frame;
        if (hiz_blocked) {
            ++hiz_occl_count;
            if (!slot.promoted_last_frame || slot.promo_fade <= 0.01f) {
                slot.promoted_last_frame = false;
                slot.was_lod0 = false;
                slot.was_hiz_occluded_last_frame = true;
                slot.promo_fade = 0.0f;
                push_inspect(orig_world, d_player, horiz_d, dy, radius, diff_rgb, light_energy,
                             is_warm, 2u, false, "hiz_occl");
                if (do_dump && d_player < 25.0f) {
                    std::printf("  [skip:hiz_occl] b=%#x r=%.2f d=%.2f hd=%.2f dy=%.2f luma=%.2f "
                                "stat=%d\n",
                                bucket, radius, d_player, horiz_d, dy, light_energy,
                                int(slot.is_stationary_world));
                }
                continue;
            }
        }
        slot.was_hiz_occluded_last_frame = hiz_blocked;
        const bool soft_blocked = balanced_blocked || hiz_blocked;

        float cand_max_pd = -1.0f;
        float cand_cos_v = 1.0f;
        float cand_player_fwd_d = 1.0f;
        const bool cand_has_frustum =
            eval_frustum_pos(orig_world, cand_max_pd, cand_cos_v, cand_player_fwd_d);
        const bool cand_in_frustum = !cand_has_frustum || (cand_max_pd <= 0.5f);

        const float score_luma = is_player_held ? light_energy : slot.smooth_luma;
        const float score_rad =
            (slot.smooth_radius > 0.01f) ? slot.smooth_radius : radius;
        float score = 0.0f;
        if (soft_blocked) {
            // Sort strictly below active lights so fading-out NPC/Hi-Z-occluded lights never displace visible lights.
            score = -100.0f + slot.promo_fade;
        } else if (is_player_held) {
            score = 10000.0f + score_luma * 100.0f;
        } else {
            // Perceptually compressed luma (`luma^0.35`) + sublinear radius (`sqrt(r)`) +
            // continuous camera-frustum & behind-camera/behind-Hunter visibility priority:
            // Visible room lights get a smooth 5.0x boost, while distant lights behind the camera
            // OR behind the Hunter (`player_fwd_d < -0.5 m`, `d > 3.0 m`) smoothly roll off down
            // to 0.08x so porch/yard HDR lights never starve visible interior lamps (close lights
            // <= 3.0 m behind the Hunter stay unpenalized to cast the Hunter's own forward shadow).
            const float eff_rad = std::sqrt(std::clamp(score_rad, 1.5f, 16.0f));
            score = BbDynShadow::ComputeDynShadowPromoBaseScore(score_luma, eff_rad, d_player,
                                                                is_warm);
            if (cand_has_frustum) {
                score *= BbDynShadow::ComputeDynShadowFrustumWeight(
                    cand_max_pd, score_rad, cand_cos_v, d_player, cand_player_fwd_d);
            }
        }
        // Strong 1.45x stickiness on EMA-smoothed luma/radius prevents ~1.5 s bonfire pulse oscillation.
        if (was_promoted && !soft_blocked) {
            score *= 1.45f;
        }

        auto& c = candidates[num_candidates++];
        c.packed = packed;
        c.slot_idx = sidx;
        c.vis_faces = compute_vis_faces(orig_world, radius);
        c.prev_frame_id = prev_fid;
        c.is_new = is_new;
        c.was_promoted = was_promoted;
        c.is_player_held = is_player_held;
        c.is_hand_lantern = is_hand_lantern;
        c.is_warm = is_warm;
        c.balanced_blocked = balanced_blocked;
        c.hiz_blocked = hiz_blocked;
        c.exiting_hiz_occl = exiting_hiz_occl;
        c.in_frustum = cand_in_frustum;
        if (is_player_held) {
            has_player_held = true;
        }
        std::memcpy(c.orig_world, orig_world, sizeof(orig_world));
        c.radius = radius;
        c.d_player = d_player;
        c.d_eff = d_eff;
        c.horiz_d = horiz_d;
        c.dy = dy;
        c.diff_luma = light_energy;
        c.spec_luma = spec_luma;
        c.score = score;
    }

    if (hiz_cull_enabled && hiz_query.count > 0u) {
        hiz_query.query_gen = fid;
        BbGuestHooks::PublishDynShadowHizQuery(hiz_query);
    }

    // Pass 1.5: Sort active vanilla shadowed lights — visible/near (`!behind_cam`) first, distant
    // behind-camera yard lights (`behind_cam`) last, ordered by `d_eff` within each group — so
    // distant native yard lamps behind walls never starve visible room lamps (e.g. Hunter's Dream
    // Workshop doorway), while still keeping their shadows whenever pool headroom permits.
    // Honest visible-face accounting (`used_faces` starts at `spot_shadow_faces`, spending each
    // accepted light's actual 5-vertex pyramid `vis_faces` in `1..6` while respecting both
    // `sub_2245320`'s `used_faces + 6 <= face_cap` entry guard and hardware `pool_cap_cubes`).
    const int pool_avail_cubes =
        ext_faces_active ? std::clamp(pool_cap_cubes, 1, 24)
                         : std::clamp((48 - spot_shadow_faces) / 6, 1, 8);
    int used_faces = spot_shadow_faces;
    int visible_promo_want = 0;
    for (size_t ci = 0; ci < num_candidates; ++ci) {
        const auto& c = candidates[ci];
        if (!c.balanced_blocked && !c.hiz_blocked && (c.is_player_held || c.in_frustum)) {
            ++visible_promo_want;
        }
    }
    if (num_native > 1u) {
        std::sort(native_lights.begin(), native_lights.begin() + ptrdiff_t(num_native),
                  [](const NativeCandidate& a, const NativeCandidate& b) noexcept {
                      if (a.behind_cam != b.behind_cam) {
                          return !a.behind_cam;
                      }
                      return a.d_eff < b.d_eff;
                  });
    }
    const int reserved_for_player =
        (allow_promote && has_player_held && max_promoted_cfg > 0 && pool_avail_cubes >= 1) ? 1 : 0;
    const int max_native_cubes = std::max(0, pool_avail_cubes - reserved_for_player);
    // Keep all visible/near native lights (`d_eff <= 22 m`), while capping far-away background
    // native lights (`d_eff > 22 m`) to `max_total_cfg - reserved_for_player` and capping distant
    // behind-camera native lights so visible room promotions never get displaced by yard lamps.
    const int far_native_cap = std::max(0, std::min(max_total_cfg, pool_avail_cubes) - reserved_for_player);
    const int reserve_vis_promo =
        allow_promote ? std::min(max_promoted_cfg, std::max(reserved_for_player, visible_promo_want))
                      : 0;
    const int behind_native_cap =
        std::max(0, std::min(far_native_cap, pool_avail_cubes - reserve_vis_promo));
    // Reserve 1 top-tier 512px slot for a player-held Torch / Hand Lantern whenever expanded pool is active.
    const int native_lod0_cap = std::max(0, max_lod0 - reserved_for_player);
    int native_shadow_count = 0;
    int native_near_count = 0;
    for (size_t ni = 0; ni < num_native; ++ni) {
        const auto& nc = native_lights[ni];
        if (mode >= 2) {
            const int cap_here = nc.behind_cam
                                     ? behind_native_cap
                                     : ((nc.d_eff <= 22.0f) ? max_native_cubes : far_native_cap);
            if (native_shadow_count >= cap_here || (used_faces + 6 > face_cap)) {
                // Excess distant / behind-camera vanilla light would starve visible lights: suppress cleanly.
                nc.packed[0xa0] = 0u;
                continue;
            }
        }
        ++native_shadow_count;
        used_faces += nc.vis_faces;
        if (!nc.behind_cam && nc.d_eff < 26.0f) {
            ++native_near_count;
        }
        bool is_new = false;
        const int sidx = MatchOrAllocDynShadowSlot(fid, now_us, nc.orig_world, nc.radius,
                                                   nc.d_player, min_tier, is_new);
        auto& s = g_dyn_shadow_tracks[size_t(sidx)];
        s.last_frame_id = fid;
        s.last_seen_us = now_us;
        s.promoted_last_frame = false;
        s.is_hand_lantern = false;
        s.was_hiz_occluded_last_frame = false;
        s.hiz_occluded_frames = 0u;
        s.raw_pos[0] = nc.orig_world[0];
        s.raw_pos[1] = nc.orig_world[1];
        s.raw_pos[2] = nc.orig_world[2];
        s.radius = nc.radius;
        UpdateStationaryWorldFlag(s, nc.orig_world, nc.horiz_d, player_step, now_us);
        if (!is_new) {
            const bool ts_hold =
                (mode >= 2 && ts_stride > 1u && s.is_moving_carrier && nc.d_player > 4.5f &&
                 ((fid + static_cast<u64>(sidx)) % ts_stride) != 0ull);
            if (ts_hold) {
                // Hold smooth_pos/smooth_radius/tier bit-identical on intermediate frames so
                // camHash matches FullFaceCache (staggered ~60 Hz enemy-torch time-slicing).
                s.ts_accum_dt += dt;
            } else {
                const float step_dt = std::clamp(s.ts_accum_dt + dt, 0.002f, 0.05f);
                s.ts_accum_dt = 0.0f;
                UpdateRadiusStabilizer(s, nc.radius);
                if (mode >= 2) {
                    s.tier = UpdateHysteresisTier(s.tier, nc.d_eff, min_tier);
                }
                UpdateFlameDamping(s, nc.orig_world, step_dt, false);
            }
        } else {
            UpdateRadiusStabilizer(s, nc.radius);
        }
        if (mode == 1) {
            // Default mode: preserve 100% vanilla PS4 LOD score (`packed+0x98`) & 256/128/64px
            // tiers while stabilizing stationary world flame origin & radius so Step C caches
            // static walls/props cleanly at 0 static draws (0.00 visual difference vs PS4!).
            if (s.is_stationary_world) {
                std::memcpy(nc.packed + 0x7c, &s.smooth_radius, sizeof(s.smooth_radius));
                float cols[4][4]{};
                if (ReadViewMatVerified(render_ctx_addr, nc.orig_world, nc.packed, cols)) {
                    any_viewmat_ok = true;
                    ApplyShadowOrigin(nc.packed, nc.orig_world, s.smooth_pos, cols);
                }
            }
            continue;
        }
        int tier = (nc.d_eff > 36.0f) ? 3 : s.tier;
        if (tier == 0) {
            if (lod0_used < native_lod0_cap) {
                ++lod0_used;
            } else {
                tier = 1;
            }
        }
        s.was_lod0 = (tier == 0);
        const float new_score = kTierScores[std::clamp(tier, 0, 3)];
        std::memcpy(nc.packed + 0x98, &new_score, sizeof(new_score));
        std::memcpy(nc.packed + 0x7c, &s.smooth_radius, sizeof(s.smooth_radius));

        float cols[4][4]{};
        if (ReadViewMatVerified(render_ctx_addr, nc.orig_world, nc.packed, cols)) {
            any_viewmat_ok = true;
            ApplyShadowOrigin(nc.packed, nc.orig_world, s.smooth_pos, cols);
        }
        if (g_dyn_shadow_near_count < kDynShadowNearCap) {
            const bool nc_is_warm = (nc.diff_rgb[0] > nc.diff_rgb[2] * 1.18f) &&
                                    (nc.diff_rgb[0] >= nc.diff_rgb[1] * 0.85f);
            const float nc_near_m =
                (nc_is_warm && s.is_moving_carrier)
                    ? DynShadowEnemyTorchNearM()
                    : ((nc_is_warm && s.is_stationary_world)
                           ? DynShadowStationaryFireNearM(nc.radius)
                           : DynShadowWorldNearM());
            g_dyn_shadow_near_table[g_dyn_shadow_near_count++] = {nc.packed, nc_near_m};
        }
        if (do_dump && nc.d_player < 28.0f) {
            std::printf("  [NATIVE] b=%#x r=%.2f d=%.2f hd=%.2f dy=%.2f rgb=(%.2f,%.2f,%.2f) "
                        "sl=%.2f tier=%d stat=%d vf=%d\n",
                        nc.bucket, nc.radius, nc.d_player, nc.horiz_d, nc.dy, nc.diff_rgb[0],
                        nc.diff_rgb[1], nc.diff_rgb[2], nc.spec_luma, tier,
                        int(s.is_stationary_world), nc.vis_faces);
        }
    }
    if (mode == 1) {
        return;
    }

    // Pass 2: Dynamic 48-face pool budget accounting for exact spotlight count, guaranteed
    // player-held Torch/Lantern floor (>= 1), and 1 transient fade-out slot drawn from spare
    // 48-face pool headroom (using all 8 slots on Ultra when total lights fit without overflow!).
    int eligible_candidates = 0;
    for (size_t ci = 0; ci < num_candidates; ++ci) {
        if (!candidates[ci].balanced_blocked && !candidates[ci].hiz_blocked) {
            ++eligible_candidates;
        }
    }
    const bool no_overflow_ultra =
        (!ext_faces_active && sq >= 3 && env_max_promo < 0 && pool_avail_cubes >= 8 &&
         (native_shadow_count + eligible_candidates) <= pool_avail_cubes);
    const int max_total =
        no_overflow_ultra ? pool_avail_cubes : std::min(max_total_cfg, pool_avail_cubes);
    const int pool_promo_headroom = std::max(0, pool_avail_cubes - native_shadow_count);
    const int desired_promo = std::max(reserved_for_player, max_total - native_near_count);
    const int hi_promo = std::min(max_promoted_cfg, pool_promo_headroom);
    const int lo_promo = std::min(reserved_for_player, hi_promo);
    const int total_promo_cap = std::clamp(desired_promo, lo_promo, hi_promo);
    const int active_budget = total_promo_cap;
    const int expected_active = std::min(active_budget, eligible_candidates);
    const int spare_pool_slots = std::max(0, pool_promo_headroom - expected_active);
    int fadeout_budget = std::min(spare_pool_slots, ext_faces_active ? 6 : (balanced_mode ? 4 : 1));

    if (num_candidates > 1u) {
        std::sort(candidates.begin(), candidates.begin() + ptrdiff_t(num_candidates),
                  [](const PromoCandidate& a, const PromoCandidate& b) noexcept {
                      return a.score > b.score;
                  });
    }

    // Sticky `lod0` (512px) selection across active promoted candidates: lights already holding a
    // `512px` slot receive a +25% hold bonus so `< 20%` flame-flicker score deltas never flip-flop
    // 5 close candles between `512px <-> 256px` on every step, while player-held lights always win.
    std::array<bool, 64> grant_lod0{};
    const int rem_lod0 = std::max(0, max_lod0 - lod0_used);
    if (rem_lod0 > 0 && num_candidates > 0u) {
        std::array<std::pair<float, size_t>, 64> lod0_want{};
        size_t lod0_want_n = 0u;
        int sim_active = 0;
        int sim_faces = used_faces;
        for (size_t ci = 0; ci < num_candidates; ++ci) {
            const auto& c = candidates[ci];
            if (c.balanced_blocked || c.hiz_blocked || sim_active >= active_budget ||
                (sim_faces + 6 > face_cap)) {
                continue;
            }
            ++sim_active;
            sim_faces += c.vis_faces;
            const auto& s = g_dyn_shadow_tracks[size_t(c.slot_idx)];
            const int want_tier = c.is_new ? s.tier : UpdateHysteresisTier(s.tier, c.d_eff, min_tier);
            if (want_tier == 0) {
                const float sticky_key =
                    c.is_player_held ? 1.0e9f : (c.score * (s.was_lod0 ? 1.25f : 1.0f));
                lod0_want[lod0_want_n++] = {sticky_key, ci};
            }
        }
        if (lod0_want_n > 1u) {
            std::sort(lod0_want.begin(), lod0_want.begin() + ptrdiff_t(lod0_want_n),
                      [](const auto& a, const auto& b) noexcept { return a.first > b.first; });
        }
        const size_t grant_n = std::min(lod0_want_n, static_cast<size_t>(rem_lod0));
        for (size_t k = 0; k < grant_n; ++k) {
            grant_lod0[lod0_want[k].second] = true;
        }
    }

    int promoted_this_frame = 0;
    int fadeout_this_frame = 0;
    LocalPlayerModelEntities local_player_models{};
    bool queried_player_disp_ent = false;
    std::array<NearbyNpcLanternCandidate, 64> nearby_npcs{};
    size_t nearby_npc_count = 0u;
    bool queried_nearby_npcs = false;
    const bool lantern_skip_enabled = DynShadowLanternSkipPlayerEnabled();
    for (size_t ci = 0; ci < num_candidates; ++ci) {
        const auto& c = candidates[ci];
        auto& s = g_dyn_shadow_tracks[size_t(c.slot_idx)];

        const bool has_face_headroom = (used_faces + 6 <= face_cap);
        const bool in_active = !c.balanced_blocked && !c.hiz_blocked &&
                               (promoted_this_frame < active_budget) && has_face_headroom;
        if (in_active) {
            // Smart promo_fade ramp-in:
            // - On-screen light re-entering after budget/balanced eviction ramps in smoothly over
            //   0.22 s (continuing smoothly across frames until `promo_fade >= 0.999f`, 0 pop-in).
            // - Player Torch/Lantern, Hi-Z disocclusion (stepping around corner / opening door),
            //   mode toggle, >0.5 s pause, >10 m teleport, far-distance entry (already faded by
            //   `dist_fade = 0.0625`), and offscreen -> visible camera turns activate immediately.
            const bool was_onscreen_unpromoted =
                !c.is_new && (c.prev_frame_id + 1ull == fid) && !c.was_promoted;
            const bool still_ramping_in =
                !c.is_new && c.was_promoted && (s.promo_fade < 0.999f);
            const bool force_instant =
                c.is_player_held || c.exiting_hiz_occl || (now_us < g_dyn_shadow_instant_until_us);
            const bool instant_activate =
                force_instant || (!was_onscreen_unpromoted && !still_ramping_in);
            s.promo_fade = BbDynShadow::StepDynShadowPromoFade(s.promo_fade, dt, /*in_active=*/true,
                                                               instant_activate);
            s.promoted_last_frame = true;
        } else {
            s.promoted_last_frame = false;
            s.promo_fade = BbDynShadow::StepDynShadowPromoFade(s.promo_fade, dt, /*in_active=*/false,
                                                               false);
            if (s.promo_fade <= 0.01f || fadeout_budget <= 0 || !has_face_headroom) {
                s.was_lod0 = false;
                if (inspect_on) {
                    float dbg_rgb[3]{};
                    std::memcpy(dbg_rgb, c.packed + 0x30, sizeof(dbg_rgb));
                    push_inspect(c.orig_world, c.d_player, c.horiz_d, c.dy, c.radius, dbg_rgb,
                                 c.diff_luma, c.is_warm, 2u, false, "budget");
                }
                if (do_dump && c.d_player < 25.0f) {
                    std::printf("  [BUDGET-EVICT] r=%.2f d=%.2f luma=%.2f score=%.3f vf=%d pos=(%.2f,%.2f,%.2f)\n",
                                c.radius, c.d_player, c.diff_luma, c.score, c.vis_faces,
                                c.orig_world[0], c.orig_world[1], c.orig_world[2]);
                }
                continue;
            }
            --fadeout_budget;
        }

        const float dist_fade = BbDynShadow::ComputeDynShadowDistFade(c.d_eff, c.is_player_held);
        const float luma_fade =
            c.is_player_held ? std::clamp((c.diff_luma - 0.04f) / 0.16f, 0.0f, 1.0f) : 1.0f;
        // Universal anti-inside-body proximity guard: if the Hunter walks directly through an
        // invisible warm mid-air fill light (e.g. NPC conversation / Doll / stairwell fill), smoothly
        // fade its shadow to 0 inside the Hunter's torso radius so it never casts grotesque arm shadows.
        float body_fade = 1.0f;
        if (!c.is_player_held && have_player_pos && c.dy >= -0.15f && c.dy <= 2.25f) {
            body_fade = std::clamp((c.horiz_d - 0.55f) / 0.50f, 0.0f, 1.0f);
        }
        const float target_strength = c.is_player_held ? 0.90f : 0.86f;
        const float final_strength =
            target_strength * s.promo_fade * dist_fade * luma_fade * body_fade;
        if (final_strength <= 0.01f) {
            s.was_lod0 = false;
            float dbg_rgb[3]{};
            std::memcpy(dbg_rgb, c.packed + 0x30, sizeof(dbg_rgb));
            push_inspect(c.orig_world, c.d_player, c.horiz_d, c.dy, c.radius, dbg_rgb, c.diff_luma,
                         c.is_warm, 2u, false, (body_fade <= 0.01f) ? "skip:body_fill" : "fade0");
            continue;
        }
        if (inspect_on) {
            float dbg_rgb[3]{};
            std::memcpy(dbg_rgb, c.packed + 0x30, sizeof(dbg_rgb));
            push_inspect(c.orig_world, c.d_player, c.horiz_d, c.dy, c.radius, dbg_rgb, c.diff_luma,
                         c.is_warm, 1u, false,
                         c.is_hand_lantern ? "PROMO:LANTERN"
                                           : (c.is_player_held ? "PROMO:TORCH" : "PROMO:WORLD"));
        }

        // FPS-independent player foot speed (m/s): never trigger idle settle while decelerating at
        // 170-360 FPS, and wait for the Torch arm to finish settling into idle before locking.
        const float player_speed =
            have_player_pos ? (player_step / std::clamp(dt, 0.002f, 0.05f)) : 0.0f;
        const bool feet_still = c.is_player_held && have_player_pos && (player_speed < 0.06f);
        const float target_world[3] = {c.orig_world[0], c.orig_world[1], c.orig_world[2]};
        if (c.is_new) {
            s.smooth_pos[0] = target_world[0];
            s.smooth_pos[1] = target_world[1];
            s.smooth_pos[2] = target_world[2];
            s.idle_settle_anchor[0] = target_world[0];
            s.idle_settle_anchor[1] = target_world[1];
            s.idle_settle_anchor[2] = target_world[2];
            s.idle_settled_sec = 0.0f;
            s.idle_locked = false;
            s.smooth_radius = c.radius;
            s.ts_accum_dt = 0.0f;
        } else {
            const bool ts_hold =
                (ts_stride > 1u && !c.is_player_held && s.is_moving_carrier && c.d_player > 4.5f &&
                 ((fid + static_cast<u64>(c.slot_idx)) % ts_stride) != 0ull);
            if (ts_hold) {
                // Staggered ~60 Hz time-slicing for distant (> 4.5 m) moving enemy torches:
                // keep smooth_pos/smooth_radius/tier bit-identical on hold frames so camHash hits FullFaceCache.
                s.ts_accum_dt += dt;
            } else {
                const float step_dt = std::clamp(s.ts_accum_dt + dt, 0.002f, 0.05f);
                s.ts_accum_dt = 0.0f;
                s.tier = UpdateHysteresisTier(s.tier, c.d_eff, min_tier);
                UpdateFlameDamping(s, target_world, step_dt, c.is_player_held, feet_still);
                UpdateRadiusStabilizer(s, c.radius);
            }
        }
        bool is_npc_hand_lantern = false;
        if (c.is_hand_lantern) {
            if (lantern_skip_enabled) {
                if (!queried_player_disp_ent) {
                    ReadLocalPlayerModelEntitiesForHooks(local_player_models);
                    queried_player_disp_ent = true;
                }
                ts_pub.player_lantern_pos[0] = s.smooth_pos[0];
                ts_pub.player_lantern_pos[1] = s.smooth_pos[1];
                ts_pub.player_lantern_pos[2] = s.smooth_pos[2];
                ts_pub.player_disp_entity = local_player_models.primary_disp_entity;
                ts_pub.player_extra_disp_count = local_player_models.extra_disp_count;
                for (u32 ei = 0u; ei < local_player_models.extra_disp_count; ++ei) {
                    ts_pub.player_extra_disp_entities[ei] =
                        local_player_models.extra_disp_entities[ei];
                }
                ts_pub.flags |= BbDynShadow::kLocalShadowFlagHasPlayerLantern;
            }
        } else if (c.is_player_held) {
            ts_pub.player_torch_pos[0] = s.smooth_pos[0];
            ts_pub.player_torch_pos[1] = s.smooth_pos[1];
            ts_pub.player_torch_pos[2] = s.smooth_pos[2];
            ts_pub.flags |= BbDynShadow::kLocalShadowFlagHasPlayerTorch;
        } else if (lantern_skip_enabled && c.is_warm && have_player_pos &&
                   c.d_player <= BbDynShadow::kNpcLanternMaxPlayerDistM + 2.0f) {
            if (!queried_nearby_npcs) {
                nearby_npc_count = CollectNearbyHumanoidNpcsForHooks(
                    ref_pos, nearby_npcs.data(), nearby_npcs.size());
                queried_nearby_npcs = true;
            }
            size_t best_ni = nearby_npc_count;
            float best_d2 = 1e30f;
            for (size_t ni = 0u; ni < nearby_npc_count; ++ni) {
                float d2 = 0.0f;
                if (BbDynShadow::ClassifyNpcHandLantern(s.smooth_pos, nearby_npcs[ni].chr_pos, d2) &&
                    d2 < best_d2) {
                    best_d2 = d2;
                    best_ni = ni;
                }
            }
            if (best_ni < nearby_npc_count) {
                is_npc_hand_lantern = true;
                const auto& npc = nearby_npcs[best_ni];
                bool already_recorded = false;
                for (u32 k = 0u; k < ts_pub.npc_lantern_count; ++k) {
                    if (npc.disp_entity != 0ull &&
                        ts_pub.npc_lanterns[k].disp_entity == npc.disp_entity) {
                        already_recorded = true;
                        break;
                    }
                }
                if (!already_recorded &&
                    ts_pub.npc_lantern_count < BbGuestHooks::kMaxNpcLanternCarriers) {
                    auto& dst = ts_pub.npc_lanterns[ts_pub.npc_lantern_count++];
                    dst.lantern_pos[0] = s.smooth_pos[0];
                    dst.lantern_pos[1] = s.smooth_pos[1];
                    dst.lantern_pos[2] = s.smooth_pos[2];
                    dst.chr_pos[0] = npc.chr_pos[0];
                    dst.chr_pos[1] = npc.chr_pos[1];
                    dst.chr_pos[2] = npc.chr_pos[2];
                    dst.disp_entity = npc.disp_entity;
                }
            }
        }

        int tier = in_active ? s.tier : std::max(s.tier, 1);
        if (tier == 0) {
            if (grant_lod0[ci] && lod0_used < max_lod0) {
                ++lod0_used;
            } else {
                tier = 1;
            }
        }
        s.was_lod0 = (tier == 0);

        c.packed[0xa0] = 1u;
        std::memcpy(c.packed + 0x9c, &final_strength, sizeof(final_strength));
        const float new_score = kTierScores[std::clamp(tier, 0, 3)];
        std::memcpy(c.packed + 0x98, &new_score, sizeof(new_score));
        std::memcpy(c.packed + 0x7c, &s.smooth_radius, sizeof(s.smooth_radius));

        const float ox = s.smooth_pos[0] - c.orig_world[0];
        const float oy = s.smooth_pos[1] - c.orig_world[1];
        const float oz = s.smooth_pos[2] - c.orig_world[2];
        if ((ox * ox + oy * oy + oz * oz) > 1.0e-10f) {
            float cols[4][4]{};
            if (ReadViewMatVerified(render_ctx_addr, c.orig_world, c.packed, cols)) {
                any_viewmat_ok = true;
                ApplyShadowOrigin(c.packed, c.orig_world, s.smooth_pos, cols);
            }
        }
        if (g_dyn_shadow_near_count < kDynShadowNearCap) {
            const float near_m =
                (c.is_hand_lantern || is_npc_hand_lantern)
                    ? DynShadowLanternNearM()
                    : (c.is_player_held
                           ? DynShadowTorchNearM()
                           : ((c.is_warm && s.is_moving_carrier)
                                  ? DynShadowEnemyTorchNearM()
                                  : ((c.is_warm && s.is_stationary_world)
                                         ? DynShadowStationaryFireNearM(c.radius)
                                         : DynShadowWorldNearM())));
            g_dyn_shadow_near_table[g_dyn_shadow_near_count++] = {c.packed, near_m};
        }

        used_faces += c.vis_faces;
        if (in_active) {
            ++promoted_this_frame;
        } else {
            ++fadeout_this_frame;
        }
        if (do_dump) {
            std::printf("  [%s:%s] r=%.2f d=%.2f hd=%.2f dy=%.2f luma=%.2f sl=%.2f "
                        "tier=%d str=%.2f fade=%.2f stat=%d vf=%d\n",
                        in_active ? "PROMO" : "FADEOUT",
                        c.is_hand_lantern
                            ? "LANTERN"
                            : (is_npc_hand_lantern ? "NPC_LANTERN"
                                                   : (c.is_player_held ? "TORCH" : "WORLD")),
                        c.radius, c.d_player, c.horiz_d, c.dy, c.diff_luma, c.spec_luma, tier,
                        final_strength, s.promo_fade, int(s.is_stationary_world), c.vis_faces);
        }
    }

    if (do_dump) {
        const int ext_bank_faces = std::max(0, used_faces - 48);
        std::printf("  [SUMMARY] face_cap=%d used_faces=%d ext_bank_faces=%d "
                    "cubes=%d/%d (native=%d promo=%d fade=%d spots=%d) max_total=%d ext=%d "
                    "hiz_q=%u hiz_rb=%d hiz_occl=%d\n",
                    face_cap, used_faces, ext_bank_faces,
                    native_shadow_count + promoted_this_frame + fadeout_this_frame,
                    pool_avail_cubes, native_shadow_count, promoted_this_frame, fadeout_this_frame,
                    spot_shadow_faces, max_total, int(ext_faces_active), hiz_query.count,
                    int(hiz_fresh), hiz_occl_count);
    }

    if ((ts_pub.flags & (BbDynShadow::kLocalShadowFlagHasPlayerTorch |
                         BbDynShadow::kLocalShadowFlagHasPlayerLantern)) != 0u ||
        ts_pub.npc_lantern_count > 0u) {
        PublishLocalShadowTimeSliceInfo(ts_pub);
    }

    if (inspect_on) {
        std::sort(inspect_buf.begin(), inspect_buf.begin() + ptrdiff_t(inspect_n),
                  [](const BbGuestHooks::PointLightInspectEntry& a,
                     const BbGuestHooks::PointLightInspectEntry& b) noexcept {
                      return a.d_player < b.d_player;
                  });
        const size_t keep = std::min(inspect_n, kLightInspectCap);
        std::lock_guard<std::mutex> lk(g_light_inspect_mutex);
        for (size_t k = 0; k < keep; ++k) {
            g_light_inspect_snap[k] = inspect_buf[k];
        }
        g_light_inspect_count = keep;
    }

    if (!g_dyn_shadow_enhanced_logged.exchange(true, std::memory_order_relaxed)) {
        std::printf("[DynShadow] Enhanced mode active (pool=%s [%d cubes], face_cap=%d, top=%upx, "
                    "camera-invariant hysteresis LOD%s)\n",
                    expanded ? "512/256/128/64" : "256/128/64/32", pool_avail_cubes, face_cap,
                    expanded ? (min_tier == 0 ? 512u : 256u) : 256u,
                    any_viewmat_ok ? " + flame-jitter damping" : "");
    }
    if (promoted_this_frame > 0 &&
        !g_dyn_shadow_promo_logged.exchange(true, std::memory_order_relaxed)) {
        std::printf("[DynShadow] Smart promotion active (%d promoted + %d native shadowed, "
                    "budget=%d/%d, faces=%d/%d, spots=%d, Depth-PCSS)\n",
                    promoted_this_frame, native_shadow_count, active_budget, max_total, used_faces,
                    face_cap, spot_shadow_faces);
    }
}

void PS4_SYSV_ABI PointLightShadowPreAllocHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rbx < 0x10000ull) {
        return;
    }
    auto* packed = reinterpret_cast<u8*>(r->rbx);
    if (packed[0xa0] == 0u) {
        return;
    }
    const int mode = BbSettings::EffectiveDynamicShadowsMode();
    if (mode <= 0) {
        return;
    }
    const bool expanded = g_dyn_shadow_pool_expanded.load(std::memory_order_acquire);
    if (mode == 1) {
        // Default mode: preserve authentic 256/128/64 PS4 cubemap resolution live even on the 512px pool.
        if (expanded) {
            float score = 0.0f;
            std::memcpy(&score, packed + 0x98, sizeof(score));
            if (std::isfinite(score) && score <= 15.0f) {
                if (score < 0.1f) {
                    score = 0.25f; // Lod1 = 256px
                } else if (score < 0.4f) {
                    score = 1.0f; // Lod2 = 128px
                } else if (score < 2.0f) {
                    score = 5.0f; // Lod3 = 64px
                }
                std::memcpy(packed + 0x98, &score, sizeof(score));
            }
        }
        return;
    }

    // Enhanced mode: if PreShadowLoopHook already handled this main-scene batch, do not double-process!
    if (g_dyn_preloop_installed.load(std::memory_order_acquire)) {
        return;
    }

    // Fallback per-light path if 0x22a5c9a hook was unavailable:
    float orig_world[4]{};
    float radius = 0.0f;
    std::memcpy(orig_world, packed + 0x80, sizeof(orig_world));
    std::memcpy(&radius, packed + 0x7c, sizeof(radius));
    if (!std::isfinite(orig_world[0]) || !std::isfinite(orig_world[1]) ||
        !std::isfinite(orig_world[2]) || !std::isfinite(radius) || radius <= 0.01f) {
        return;
    }

    float ref_pos[3]{0.0f, 0.0f, 0.0f};
    bool have_ref = false;
    if (g_loc_has_pos.load(std::memory_order_relaxed)) {
        ref_pos[0] = g_loc_px.load(std::memory_order_relaxed);
        ref_pos[1] = g_loc_py.load(std::memory_order_relaxed);
        ref_pos[2] = g_loc_pz.load(std::memory_order_relaxed);
        have_ref = std::isfinite(ref_pos[0]) && std::isfinite(ref_pos[1]) && std::isfinite(ref_pos[2]);
    }
    if (!have_ref && r->rax >= 0x10000ull) {
        float cam_w[3]{};
        std::memcpy(cam_w, reinterpret_cast<const void*>(r->rax + 0x100ull), sizeof(cam_w));
        if (std::isfinite(cam_w[0]) && std::isfinite(cam_w[1]) && std::isfinite(cam_w[2])) {
            ref_pos[0] = cam_w[0];
            ref_pos[1] = cam_w[1];
            ref_pos[2] = cam_w[2];
            have_ref = true;
        }
    }
    if (!have_ref) {
        return;
    }

    const float dx_ref = orig_world[0] - ref_pos[0];
    const float dy_ref = orig_world[1] - ref_pos[1];
    const float dz_ref = orig_world[2] - ref_pos[2];
    const float d_player = std::sqrt(dx_ref * dx_ref + dy_ref * dy_ref + dz_ref * dz_ref);
    const int sq = BbSettings::Get().shadow_quality.load(std::memory_order_relaxed);
    const int min_tier = (expanded && sq <= 1) ? 1 : 0;

    float smooth_world[3]{orig_world[0], orig_world[1], orig_world[2]};
    float smooth_rad = radius;
    int chosen_tier = min_tier;
    {
        std::scoped_lock lk{g_dyn_shadow_mutex};
        const u64 now_us = SteadyNowUsDyn();
        if (g_dyn_shadow_last_call_us == 0ull || (now_us - g_dyn_shadow_last_call_us) > 2000ull) {
            if (g_dyn_shadow_frame_start_us != 0ull && now_us > g_dyn_shadow_frame_start_us) {
                g_dyn_shadow_dt = std::clamp(float(now_us - g_dyn_shadow_frame_start_us) * 1.0e-6f,
                                             0.001f, 0.10f);
            } else {
                g_dyn_shadow_dt = 1.0f / 60.0f;
            }
            g_dyn_shadow_frame_start_us = now_us;
            ++g_dyn_shadow_frame_id;
        }
        g_dyn_shadow_last_call_us = now_us;
        bool is_new = false;
        const int sidx = MatchOrAllocDynShadowSlot(g_dyn_shadow_frame_id, now_us, orig_world,
                                                   radius, d_player, min_tier, is_new);
        auto& s = g_dyn_shadow_tracks[size_t(sidx)];
        s.last_frame_id = g_dyn_shadow_frame_id;
        s.last_seen_us = now_us;
        s.raw_pos[0] = orig_world[0];
        s.raw_pos[1] = orig_world[1];
        s.raw_pos[2] = orig_world[2];
        s.radius = radius;
        UpdateRadiusStabilizer(s, radius);
        if (!is_new) {
            const float d_eff = BbDynShadow::ComputeDynShadowEffectiveDist(d_player, radius);
            s.tier = UpdateHysteresisTier(s.tier, d_eff, min_tier);
            UpdateFlameDamping(s, orig_world, g_dyn_shadow_dt, false);
        }
        chosen_tier = s.tier;
        smooth_world[0] = s.smooth_pos[0];
        smooth_world[1] = s.smooth_pos[1];
        smooth_world[2] = s.smooth_pos[2];
        smooth_rad = s.smooth_radius;
    }

    static constexpr float kTierScores[4] = {0.05f, 0.25f, 1.0f, 5.0f};
    const float new_score = kTierScores[std::clamp(chosen_tier, 0, 3)];
    std::memcpy(packed + 0x98, &new_score, sizeof(new_score));
    std::memcpy(packed + 0x7c, &smooth_rad, sizeof(smooth_rad));

    float cols[4][4]{};
    if (ReadViewMatVerified(r->rax, orig_world, packed, cols)) {
        ApplyShadowOrigin(packed, orig_world, smooth_world, cols);
    }
}

void PS4_SYSV_ABI PointLightShadowNearHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || BbSettings::EffectiveDynamicShadowsMode() < 2) {
        return;
    }
    const void* packed = reinterpret_cast<const void*>(r->rbx);
    float orig_near = 0.0f;
    float far_d = 0.0f;
    std::memcpy(&orig_near, r->ymm[0].data(), sizeof(orig_near));
    std::memcpy(&far_d, r->ymm[1].data(), sizeof(far_d));
    if (!std::isfinite(far_d) || far_d <= 0.5f) {
        return;
    }
    float target_near = DynShadowWorldNearM();
    {
        std::scoped_lock lk{g_dyn_shadow_mutex};
        for (size_t i = 0; i < g_dyn_shadow_near_count; ++i) {
            if (g_dyn_shadow_near_table[i].packed == packed) {
                target_near = g_dyn_shadow_near_table[i].near_m;
                break;
            }
        }
    }
    const float new_near = std::clamp(target_near, std::max(orig_near, 0.01f), far_d * 0.14f);
    std::memcpy(const_cast<Core::GuestRegisterSnapshot*>(r)->ymm[0].data(), &new_near,
                sizeof(new_near));
}

void PS4_SYSV_ABI LocalShadowDrawMaskHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || BbSettings::EffectiveDynamicShadowsMode() < 2) {
        return;
    }
    const u64 mask = DynShadowCasterMaskBits();
    if (mask != 0x4ull) {
        // Keep the full expanded caster bitmask (`0x7` default: solid Map/walls/carriages/pillars +
        // Chr + Obj) across ALL 4 cubemap tiers (`512/256/128/64px`). `LocalShadowStaticCache` and
        // resolution-aware `< 6`-texel sub-texel culling already handle all 4 tiers cleanly, so
        // crossing a `256px <-> 128px` or `128px <-> 64px` boundary NEVER pops off architecture or
        // carriage shadows! Original instruction right after this hook does `or ecx, 0x4`.
        const_cast<Core::GuestRegisterSnapshot*>(r)->rcx |= (mask & 0x3full);
        if (!g_dyn_shadow_casters_logged.exchange(true, std::memory_order_relaxed)) {
            std::printf("[DynShadow] Expanded local shadow casters active (512/256/128/64px "
                        "drawMask=%#llx solid Map/walls/tables/books/pillars+Chr+Obj, "
                        "SFX/VFX listeners filtered)\n",
                        static_cast<unsigned long long>(mask | 0x4ull));
        }
    }
}

std::atomic<bool> g_dyn_shadow_world_align_logged{false};

void PS4_SYSV_ABI LocalShadowWorldAlignHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    static const bool native_sh_on = []() noexcept {
        const char* e = std::getenv("BB_NATIVE_SHADERS");
        return !e || e[0] != '0';
    }();
    if (!r || !native_sh_on || BbSettings::EffectiveDynamicShadowsMode() < 1) {
        return;
    }
    // Lock all 6 point-light cubemap face axes to World +X/-X/+Y/-Y/+Z/-Z (instead of main-camera
    // View space) when Depth-PCSS is active so stationary world lanterns never rotate their shadow
    // cubemaps on mouse movement — eliminating texel swim and keeping VsmShadowMemo hot!
    alignas(16) static constexpr float kIdentityMat4[4][4] = {
        {1.0f, 0.0f, 0.0f, 0.0f},
        {0.0f, 1.0f, 0.0f, 0.0f},
        {0.0f, 0.0f, 1.0f, 0.0f},
        {0.0f, 0.0f, 0.0f, 1.0f},
    };
    const_cast<Core::GuestRegisterSnapshot*>(r)->rdx =
        reinterpret_cast<u64>(&kIdentityMat4[0][0]);
    if (!g_dyn_shadow_world_align_logged.exchange(true, std::memory_order_relaxed)) {
        std::printf("[DynShadow] World-space locked cubemaps active (zero camera-rotation swim, "
                    "VsmShadowMemo invariant on stationary lights)\n");
    }
}

void PS4_SYSV_ABI LocalShadowFaceCullHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rbp < 0x10b00ull || BbSettings::EffectiveDynamicShadowsMode() < 1 ||
        !DynShadowFaceCullEnabled()) {
        return;
    }
    float planes[6][4]{};
    float fwd_sign = 1.0f;
    {
        std::scoped_lock lk{g_dyn_shadow_mutex};
        if (!g_dyn_shadow_cam_planes_valid ||
            g_dyn_shadow_cam_thread != std::this_thread::get_id()) {
            return;
        }
        std::memcpy(planes, g_dyn_shadow_cam_planes, sizeof(planes));
        fwd_sign = g_dyn_shadow_cam_fwd_sign;
    }

    u8* face_queue = nullptr;
    std::memcpy(&face_queue, reinterpret_cast<const void*>(r->rbp - 0xa58ull), sizeof(face_queue));
    if (reinterpret_cast<uintptr_t>(face_queue) < 0x10000ull) {
        return;
    }
    u64 q_begin = 0;
    u64 q_end = 0;
    std::memcpy(&q_begin, face_queue + 0x08, sizeof(q_begin));
    std::memcpy(&q_end, face_queue + 0x10, sizeof(q_end));
    constexpr u64 kFaceEntryBytes = 0x680ull;
    if (q_begin < 0x10000ull || q_end < q_begin + kFaceEntryBytes) {
        return;
    }

    float fcam[4][4]{};
    float f_a = 0.0f;
    float f_b = 0.0f;
    std::memcpy(fcam, reinterpret_cast<const void*>(r->rbp - 0xa10ull), sizeof(fcam));
    std::memcpy(&f_a, reinterpret_cast<const void*>(r->rbp - 0x9bcull), sizeof(f_a));
    std::memcpy(&f_b, reinterpret_cast<const void*>(r->rbp - 0x9b8ull), sizeof(f_b));
    const float far_d = std::max(f_a, f_b);
    if (!std::isfinite(far_d) || far_d <= 0.1f || far_d > 500.0f) {
        return;
    }

    // 5 exact world-space pyramid vertices of this 90-degree cubemap face (15% reach margin).
    const float reach = far_d * 1.15f;
    const float ox = fcam[3][0];
    const float oy = fcam[3][1];
    const float oz = fcam[3][2];
    const float rx = fcam[0][0] * reach;
    const float ry = fcam[0][1] * reach;
    const float rz = fcam[0][2] * reach;
    const float ux = fcam[1][0] * reach;
    const float uy = fcam[1][1] * reach;
    const float uz = fcam[1][2] * reach;
    const float fx = fcam[2][0] * (reach * fwd_sign);
    const float fy = fcam[2][1] * (reach * fwd_sign);
    const float fz = fcam[2][2] * (reach * fwd_sign);
    const float cx = ox + fx;
    const float cy = oy + fy;
    const float cz = oz + fz;

    const float vx[5] = {ox, cx + rx + ux, cx - rx + ux, cx + rx - ux, cx - rx - ux};
    const float vy[5] = {oy, cy + ry + uy, cy - ry + uy, cy + ry - uy, cy - ry - uy};
    const float vz[5] = {oz, cz + rz + uz, cz - rz + uz, cz + rz - uz, cz - rz - uz};

    // Conservative 1.80 m frustum margin so 12-tap PCSS taps and reused cubemap pool slots
    // never sample an unrendered face on camera turns or seam boundaries.
    constexpr float kMarginM = 1.80f;
    bool outside = false;
    for (int j = 0; j < 6; ++j) {
        const float pa = planes[j][0];
        const float pb = planes[j][1];
        const float pc = planes[j][2];
        const float pd = planes[j][3];
        bool all_out = true;
        for (int k = 0; k < 5; ++k) {
            if (pa * vx[k] + pb * vy[k] + pc * vz[k] + pd <= kMarginM) {
                all_out = false;
                break;
            }
        }
        if (all_out) {
            outside = true;
            break;
        }
    }

    const u64 tested = g_dyn_shadow_faces_tested.fetch_add(1, std::memory_order_relaxed) + 1;
    if (outside) {
        const u64 new_end = q_end - kFaceEntryBytes;
        std::memcpy(face_queue + 0x10, &new_end, sizeof(new_end));
        g_dyn_shadow_faces_culled.fetch_add(1, std::memory_order_relaxed);
    }
    if (tested == 3000 && !g_dyn_shadow_face_cull_logged.exchange(true, std::memory_order_relaxed)) {
        const u64 culled = g_dyn_shadow_faces_culled.load(std::memory_order_relaxed);
        std::printf("[DynShadow] Main-camera cubemap face culling active (culled %llu/%llu "
                    "off-screen faces = %.1f%%, fwd_sign=%+.0f)\n",
                    static_cast<unsigned long long>(culled),
                    static_cast<unsigned long long>(tested),
                    100.0 * double(culled) / double(tested), double(fwd_sign));
    } else if (tested == 15000 &&
               !g_dyn_shadow_face_cull_game_logged.exchange(true, std::memory_order_relaxed)) {
        const u64 culled = g_dyn_shadow_faces_culled.load(std::memory_order_relaxed);
        std::printf("[DynShadow] Gameplay cubemap face culling stats: culled %llu/%llu "
                    "off-screen faces = %.1f%%\n",
                    static_cast<unsigned long long>(culled),
                    static_cast<unsigned long long>(tested),
                    100.0 * double(culled) / double(tested));
    }
}

/// Cross-platform C++20 face-index -> (viewIdx, passId) encoder invoked by the `0x22b5b38`
/// redirect inside `sub_22b5b10`. Returns `out_pass | (out_view << 32)` on success, or `0` to
/// abort cleanly to `0x22b6e09` (`return 0`).
u64 PS4_SYSV_ABI ResolveLocalShadowFaceViewPass(u32 face_idx, u32 in_view_idx) noexcept {
    const u32 max_faces = DynShadowExtFacesEnabled() ? BbDynShadow::kMaxLocalShadowFaces : 48u;
    if (face_idx >= max_faces) {
        return 0ull;
    }
    u32 out_view = 0u;
    u32 out_pass = 0u;
    if (!BbDynShadow::EncodeLocalShadowFaceViewPass(face_idx, in_view_idx, out_view, out_pass)) {
        return 0ull;
    }
    return static_cast<u64>(out_pass) | (static_cast<u64>(out_view) << 32u);
}

/// Redirects `sub_22b5b10 + 0x28` (`0x22b5b38..0x22b5b4a`, 19 bytes, 0 internal jump targets)
/// so local shadow `faceIdx` 0..143 maps onto viewIdx banks `0 / 8 / 9` (`passId 5..0x34`),
/// while preserving `edi = r13d` (exact `0x680` entry index), `rsi` (`__stack_chk_guard`),
/// and every live argument register (`rcx, rdx, r9`) identically on Linux and Windows.
bool InstallLocalShadowExtFaceHook() {
    if (!HasStubPage()) {
        return false;
    }
    constexpr u64 kSiteOff = 0x22b5b38ull;
    constexpr u64 kContinueOff = 0x22b5b4bull;
    constexpr u64 kReturnZeroOff = 0x22b6e09ull;
    constexpr std::array<u8, 19> kExpected = {
        0x44, 0x89, 0xef,                   // mov edi, r13d
        0x41, 0x8d, 0x45, 0x05,             // lea eax, [r13 + 0x5]
        0x83, 0xf8, 0x34,                   // cmp eax, 0x34
        0x76, 0x07,                         // jbe 0x22b5b4b
        0x31, 0xc0,                         // xor eax, eax
        0xe9, 0xbe, 0x12, 0x00, 0x00,       // jmp 0x22b6e09
    };
    const u64 address = ImageBase + kSiteOff;
    if (std::memcmp(reinterpret_cast<const void*>(address), kExpected.data(), kExpected.size()) != 0) {
        return false;
    }
    Emitter e;
    // Save live caller-saved regs (rcx, rdx, rsi [stack canary ptr], r9, r10, r11) + r12 anchor.
    e.Bytes({0x51, 0x52, 0x56, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53, 0x41, 0x54});
    e.Bytes({0x49, 0x89, 0xe4});             // mov r12, rsp
    e.Bytes({0x48, 0x83, 0xe4, 0xf0});       // and rsp, -16
    e.Bytes({0x44, 0x89, 0xef});             // mov edi, r13d (faceIdx)
    e.Bytes({0x44, 0x89, 0xc6});             // mov esi, r8d  (inViewIdx)
    e.CallAbs(reinterpret_cast<const void*>(&ResolveLocalShadowFaceViewPass));
    e.Bytes({0x4c, 0x89, 0xe4});             // mov rsp, r12
    e.Bytes({0x41, 0x5c, 0x41, 0x5b, 0x41, 0x5a, 0x41, 0x59, 0x5e, 0x5a, 0x59});
    e.Bytes({0x44, 0x89, 0xef});             // mov edi, r13d (faceIdx -> rdi for imul 0x680)
    e.Bytes({0x85, 0xc0});                   // test eax, eax
    e.Bytes({0x74, 0x17});                   // jz reject (+23 bytes past ok path)
    e.Bytes({0x49, 0x89, 0xc0});             // mov r8, rax
    e.Bytes({0x49, 0xc1, 0xe8, 0x20});       // shr r8, 32    (r8d = outView)
    e.Bytes({0x89, 0xc0});                   // mov eax, eax  (zero-extend outPass)
    e.JmpAbs(ImageBase + kContinueOff);      // continue at 0x22b5b4b
    // reject:
    e.Bytes({0x31, 0xc0});                   // xor eax, eax
    e.JmpAbs(ImageBase + kReturnZeroOff);    // return 0 via stack-canary epilogue 0x22b6e09

    const u64 stub = PlaceStub(e);
    std::uint32_t rel = 0;
    if (!stub || !Rel32To(address + 5, stub, rel)) {
        return false;
    }
    const long page_size = sysconf(_SC_PAGESIZE);
    void* page = reinterpret_cast<void*>(address & ~u64(page_size - 1));
    const std::size_t span = (address + kExpected.size()) - reinterpret_cast<u64>(page);
    mprotect(page, span, PROT_READ | PROT_WRITE | PROT_EXEC);
    auto* p = reinterpret_cast<u8*>(address);
    p[0] = 0xcc;
    for (std::size_t i = 5; i < kExpected.size(); ++i) {
        p[i] = 0x90;
    }
    mprotect(page, span, Core::GuestCodeProtection());
    WriteJumpOverTrap(address, 0xe9, rel);
    return true;
}

struct GxCmdHeader24Guest {
    u32 packed_word;
    u32 pad04;
    u64 p_payload;
    u8 b_flag0;
    u8 b_flag1;
    u8 pad12[6];
};
static_assert(sizeof(GxCmdHeader24Guest) == 24u);

/// Hook at `sub_22b0c70 + 0xed` (`0x22b0d5d`, immediately after `sub_228c430` merges/sorts
/// `GxCmdHeader24` and before `sub_0ec6f80` replays chunks): rotates extended local-shadow
/// headers (`viewIdx in {8, 9}`, `passId in [5..0x34]`) right before `0x0D400000u` so they
/// sit adjacent to `viewIdx=0` local shadows and can never merge with `passId=0x35..0x3f`.
void PS4_SYSV_ABI ReplayCmdQueueRotateExtShadowsHook(u64 /*user*/,
                                                     const Core::GuestRegisterSnapshot* r) {
    if (!r || !DynShadowExtFacesEnabled()) {
        return;
    }
    const u64 p_queue = r->r13;
    if (!IsReadableGuestRange(p_queue, 0xc8u)) {
        return;
    }
    const u64 hdrs_addr = *reinterpret_cast<const u64*>(p_queue + 0xb8ull);
    const u32 count = *reinterpret_cast<const u32*>(p_queue + 0xc0ull);
    if (count < 2u || count > 262144u ||
        !IsReadableGuestRange(hdrs_addr,
                              static_cast<std::size_t>(count) * sizeof(GxCmdHeader24Guest))) {
        return;
    }
    auto* hdrs = reinterpret_cast<GxCmdHeader24Guest*>(hdrs_addr);
    const std::size_t moved = BbDynShadow::RotateExtendedLocalShadowSortEntries(
        hdrs, static_cast<std::size_t>(count),
        [](const GxCmdHeader24Guest& h) noexcept { return h.packed_word; });
    if (moved > 0u) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true, std::memory_order_relaxed)) {
            std::printf("[DynShadow] GxCmdHeader24 pre-replay rotation active "
                        "(moved %zu headers before pass 0x35)\n",
                        moved);
        }
    }
}

/// Hook at `sub_22d11d0 + 0xe` (`0x22d11de`, `mov r12d, [rdi+0x630]`): resets stack-allocated
/// `ReplayJob::chunkCount` (`this+0x630`) to `0` at entry of each `SplitChunks` call.
/// Verified against `sub_0ec6f80`, `sub_0ec7810`, and all `vtable 0x53611d0` methods: callers
/// immediately consume strictly `[newCount - added .. newCount)` and never read prior chunks
/// (`sub_0ec7c50` has 0 callers in `eboot.bin`), so resetting `chunkCount` completely eliminates
/// 64-chunk buffer exhaustion & `[rbp-0x30]` stack-canary corruption at 60..144 shadow faces.
void PS4_SYSV_ABI ReplayJobChunkResetHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rdi < 0x10000ull) {
        return;
    }
    auto* chunk_count = reinterpret_cast<u32*>(r->rdi + 0x630ull);
    const u32 prev = *chunk_count;
    if (prev != 0u) {
        *chunk_count = 0u;
        if (prev >= 32u) {
            static std::atomic<bool> logged{false};
            if (!logged.exchange(true, std::memory_order_relaxed)) {
                std::printf("[DynShadow] ReplayJob 64-chunk stack guard active "
                            "(reset chunkCount=%u -> 0 before SplitChunks)\n",
                            prev);
            }
        }
    }
}

bool InstallDynamicShadowHooks() {
    // 0x221b14e: mov rdi, [rbx+0x18]; lea rsi, [rbp-0x58] (right before call sub_22440b0)
    constexpr std::array<u8, 8> pool_code{0x48, 0x8b, 0x7b, 0x18, 0x48, 0x8d, 0x75, 0xa8};
    // 0x22a5c9a: lea r14, [rbp-0x8b0] (right before main-scene shadow allocation loop 0x22a5cb0)
    constexpr std::array<u8, 7> preloop_code{0x4c, 0x8d, 0xb5, 0x50, 0xf7, 0xff, 0xff};
    // 0xea0a33: cmp byte ptr [rbx+0xa0], 0 (inside sub_0ea0a20)
    constexpr std::array<u8, 7> prealloc_code{0x80, 0xbb, 0xa0, 0x00, 0x00, 0x00, 0x00};
    // 0xea0aa4: vmovss dword ptr [rbp-0x20], xmm0; mov rsi, rbx (right after near = 0.001 * far)
    constexpr std::array<u8, 8> near_code{0xc5, 0xfa, 0x11, 0x45, 0xe0, 0x48, 0x89, 0xde};
    // 0x22f8ad1: or ecx, 0x4; xor r15d, r15d; xor edi, edi (local shadow passId 5..0x34 drawMask)
    constexpr std::array<u8, 8> mask_code{0x83, 0xc9, 0x04, 0x45, 0x31, 0xff, 0x31, 0xff};
    // 0x2245344: mov [rbp-0xa50], rdx (cubemap orientation matrix saved in sub_2245320)
    constexpr std::array<u8, 7> walign_code{0x48, 0x89, 0x95, 0xb0, 0xf5, 0xff, 0xff};
    // 0x2245bff: inc r13; add r12, 0x58 (immediately after sub_2248010 pushes 0x680-B cubemap face)
    constexpr std::array<u8, 7> face_cull_code{0x49, 0xff, 0xc5, 0x49, 0x83, 0xc4, 0x58};
    // 0x22b0d5d: mov edx, dword ptr [r13+0xc0] (right before ReplayJob ctor & sub_0ec6f80)
    constexpr std::array<u8, 7> replay_rot_code{0x41, 0x8b, 0x95, 0xc0, 0x00, 0x00, 0x00};
    // 0x22d11de: mov r12d, dword ptr [rdi+0x630] (ReplayJob::SplitChunks chunkCount load)
    constexpr std::array<u8, 7> chunk_reset_code{0x44, 0x8b, 0xa7, 0x30, 0x06, 0x00, 0x00};
    const bool ok_pool = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x221b14eull), pool_code, 0, LocalShadowPoolConfigHook);
    const bool ok_loop = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x22a5c9aull), preloop_code, 0, PreShadowLoopHook);
    const bool ok_pre = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0xea0a33ull), prealloc_code, 0,
        PointLightShadowPreAllocHook);
    const bool ok_near = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0xea0aa4ull), near_code, 0, PointLightShadowNearHook);
    const bool ok_mask = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x22f8ad1ull), mask_code, 0, LocalShadowDrawMaskHook);
    const bool ok_walign = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x2245344ull), walign_code, 0,
        LocalShadowWorldAlignHook);
    const bool ok_fcull = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x2245bffull), face_cull_code, 0,
        LocalShadowFaceCullHook);
    const bool ok_rot = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x22b0d5dull), replay_rot_code, 0,
        ReplayCmdQueueRotateExtShadowsHook);
    const bool ok_chunk = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x22d11deull), chunk_reset_code, 0,
        ReplayJobChunkResetHook);
    const bool ok_ext = InstallLocalShadowExtFaceHook() && ok_rot && ok_chunk;
    g_dyn_shadow_ext_hook_installed.store(ok_ext, std::memory_order_release);
    g_dyn_preloop_installed.store(ok_loop, std::memory_order_release);
    if (!ok_near || !ok_mask || !ok_walign || !ok_fcull || !ok_ext) {
        std::printf("[DynShadow] Note: hook status pool=%d loop=%d pre=%d near=%d mask=%d walign=%d "
                    "fcull=%d ext144=%d rot=%d chunk=%d\n",
                    int(ok_pool), int(ok_loop), int(ok_pre), int(ok_near), int(ok_mask),
                    int(ok_walign), int(ok_fcull), int(ok_ext), int(ok_rot), int(ok_chunk));
    }
    return ok_pool && ok_pre;
}

} // namespace Detail

using namespace Detail;

bool ComputeAdaptiveLightGrid(std::uint32_t& out_w, std::uint32_t& out_h) noexcept {
    return ComputeAdaptiveLightGridImpl(out_w, out_h);
}


std::size_t GetPointLightInspectSnapshot(PointLightInspectEntry* out, std::size_t cap) noexcept {
    if (!out || cap == 0) {
        return 0;
    }
    std::lock_guard<std::mutex> lk(g_light_inspect_mutex);
    const std::size_t n = std::min(cap, g_light_inspect_count);
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = g_light_inspect_snap[i];
    }
    return n;
}

bool ToggleMutedLightKey(std::uint64_t key) noexcept {
    if (key == 0ull) {
        return false;
    }
    std::lock_guard<std::mutex> lk(g_light_mute_mutex);
    for (std::size_t i = 0; i < g_light_mute_len; ++i) {
        if (g_light_mute_keys[i] == key) {
            g_light_mute_keys[i] = g_light_mute_keys[--g_light_mute_len];
            g_light_mute_count.store(g_light_mute_len, std::memory_order_release);
            g_light_mute_epoch.fetch_add(1ull, std::memory_order_release);
            return false;
        }
    }
    if (g_light_mute_len >= kMaxMutedLightKeys) {
        return false;
    }
    g_light_mute_keys[g_light_mute_len++] = key;
    g_light_mute_count.store(g_light_mute_len, std::memory_order_release);
    g_light_mute_epoch.fetch_add(1ull, std::memory_order_release);
    return true;
}

bool IsMutedLightKey(std::uint64_t key) noexcept {
    if (key == 0ull || g_light_mute_count.load(std::memory_order_acquire) == 0u) {
        return false;
    }
    std::lock_guard<std::mutex> lk(g_light_mute_mutex);
    for (std::size_t i = 0; i < g_light_mute_len; ++i) {
        if (g_light_mute_keys[i] == key) {
            return true;
        }
    }
    return false;
}

void ClearMutedLightKeys() noexcept {
    std::lock_guard<std::mutex> lk(g_light_mute_mutex);
    if (g_light_mute_len != 0u) {
        g_light_mute_len = 0u;
        g_light_mute_count.store(0u, std::memory_order_release);
        g_light_mute_epoch.fetch_add(1ull, std::memory_order_release);
    }
}

std::size_t GetMutedLightKeyCount() noexcept {
    return g_light_mute_count.load(std::memory_order_acquire);
}

std::uint64_t GetMutedLightKeysEpoch() noexcept {
    return g_light_mute_epoch.load(std::memory_order_acquire);
}

std::size_t SnapshotMutedLightKeys(std::uint64_t* out, std::size_t cap) noexcept {
    if (!out || cap == 0u || g_light_mute_count.load(std::memory_order_acquire) == 0u) {
        return 0u;
    }
    std::lock_guard<std::mutex> lk(g_light_mute_mutex);
    const std::size_t n = std::min(cap, g_light_mute_len);
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = g_light_mute_keys[i];
    }
    return n;
}

void GetLocalShadowTimeSliceInfo(LocalShadowTimeSliceInfo& out) noexcept {
    for (int tries = 0; tries < 8; ++tries) {
        const u32 s0 = g_local_shadow_ts_box.seq.load(std::memory_order_acquire);
        if ((s0 & 1u) != 0u) {
            continue;
        }
        const LocalShadowTimeSliceInfo snap = g_local_shadow_ts_box.data;
        std::atomic_thread_fence(std::memory_order_acquire);
        const u32 s1 = g_local_shadow_ts_box.seq.load(std::memory_order_acquire);
        if (s0 == s1) {
            out = snap;
            return;
        }
    }
    out = {};
    out.stride = 1u;
}


void PublishDynShadowHizQuery(const DynShadowHizQueryBatch& batch) noexcept {
    if (batch.count == 0u || batch.count > kDynShadowHizMaxLights) {
        return;
    }
    std::lock_guard<std::mutex> lk(g_dyn_hiz_query_mutex);
    g_dyn_hiz_query_box = batch;
    g_dyn_hiz_query_pending.store(true, std::memory_order_release);
}

bool ConsumeDynShadowHizQuery(DynShadowHizQueryBatch& out) noexcept {
    if (!g_dyn_hiz_query_pending.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lk(g_dyn_hiz_query_mutex);
    if (!g_dyn_hiz_query_pending.load(std::memory_order_relaxed) ||
        g_dyn_hiz_query_box.count == 0u) {
        g_dyn_hiz_query_pending.store(false, std::memory_order_relaxed);
        return false;
    }
    out = g_dyn_hiz_query_box;
    g_dyn_hiz_query_pending.store(false, std::memory_order_release);
    return true;
}

void PublishDynShadowHizResult(const DynShadowHizResult& result) noexcept {
    if (result.count == 0u || result.count > kDynShadowHizMaxLights) {
        return;
    }
    std::lock_guard<std::mutex> lk(g_dyn_hiz_result_mutex);
    if (result.query_gen >= g_dyn_hiz_result_box.query_gen) {
        g_dyn_hiz_result_box = result;
        g_dyn_hiz_result_valid.store(true, std::memory_order_release);
    }
}

bool ReadDynShadowHizResult(DynShadowHizResult& out) noexcept {
    if (!g_dyn_hiz_result_valid.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lk(g_dyn_hiz_result_mutex);
    if (!g_dyn_hiz_result_valid.load(std::memory_order_relaxed) ||
        g_dyn_hiz_result_box.count == 0u) {
        return false;
    }
    out = g_dyn_hiz_result_box;
    return true;
}


} // namespace BbGuestHooks

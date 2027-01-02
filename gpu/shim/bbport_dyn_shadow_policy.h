// SPDX-License-Identifier: GPL-2.0-or-later
// Pure C++20 policy helpers for Enhanced Dynamic Shadows (zero Vulkan/guest dependencies) so
// distance/tier hysteresis, radius-aware effective distance, continuous frustum weighting, and
// fade transitions are 100% deterministic and unit-testable.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace BbDynShadow {

/// Radius-aware effective distance for dynamic point-light shadow tiering & fade gates.
/// Small candles/torches (`r <= 5 m`) get 0 bonus; large bonfires/streetlamps (`r > 5 m`, e.g.
/// `r = 10 m` -> `+2.5 m`, capped at `+5.0 m`) keep higher resolution & fade range while the
/// player stands near the edge of their illumination radius.
[[nodiscard]] constexpr float ComputeDynShadowEffectiveDist(float d_player, float radius) noexcept {
    const float rad_bonus = std::clamp((radius - 5.0f) * 0.5f, 0.0f, 5.0f);
    return std::max(0.0f, d_player - rad_bonus);
}

/// Initial cubemap resolution tier (`0 = 512px`, `1 = 256px`, `2 = 128px`, `3 = 64px`) from
/// effective distance `d_eff`, clamped to `[min_tier, 3]`.
[[nodiscard]] constexpr int InitialDynShadowTier(float d_eff, int min_tier) noexcept {
    const int lo = std::clamp(min_tier, 0, 3);
    int t = 3;
    if (d_eff < 9.0f) {
        t = 0;
    } else if (d_eff < 15.0f) {
        t = 1;
    } else if (d_eff < 28.0f) {
        t = 2;
    }
    return std::clamp(t, lo, 3);
}

/// Hysteretic tier update on effective distance `d_eff` (`9.0/10.5`, `15.0/17.0`, `28.0/31.0 m`)
/// eliminating back-and-forth resolution oscillation at tier boundaries.
[[nodiscard]] constexpr int UpdateDynShadowHysteresisTier(int cur_tier, float d_eff,
                                                          int min_tier) noexcept {
    const int lo = std::clamp(min_tier, 0, 3);
    int t = std::clamp(cur_tier, lo, 3);
    if (t > 0 && d_eff < 9.0f) {
        t = 0;
    } else if (t == 0 && d_eff > 10.5f) {
        t = (d_eff < 15.0f) ? 1 : ((d_eff < 28.0f) ? 2 : 3);
    } else if (t > 1 && d_eff < 15.0f) {
        t = 1;
    } else if (t == 1 && d_eff > 17.0f) {
        t = (d_eff < 28.0f) ? 2 : 3;
    } else if (t > 2 && d_eff < 28.0f) {
        t = 2;
    } else if (t == 2 && d_eff > 31.0f) {
        t = 3;
    }
    return std::clamp(t, lo, 3);
}

/// Smooth spatial distance fade aligned with the `32.5 m` entry / `34.5 m` exit hysteresis gate
/// (`1.0` at `<= 25 m`, `0.0625` at `32.5 m`, `0.0` at `>= 33 m`). Player-held lights never fade.
[[nodiscard]] constexpr float ComputeDynShadowDistFade(float d_eff, bool is_player_held) noexcept {
    return is_player_held ? 1.0f : std::clamp((33.0f - d_eff) / 8.0f, 0.0f, 1.0f);
}

/// Continuous camera-frustum & behind-camera/behind-Hunter scoring multiplier (zero step
/// discontinuity at `max_pd == 0` as a light crosses the screen edge, strong `5.0x` in-view boost,
/// and smooth rear-hemisphere rolloff down to `0.08x` for distant lights behind the camera OR
/// behind the Hunter in third-person view; close lights `<= 3.0 m` behind the Hunter stay
/// unpenalized so the Hunter keeps casting a shadow forward onto the floor).
[[nodiscard]] constexpr float ComputeDynShadowFrustumWeight(float max_pd, float radius, float cos_v,
                                                            float d_player,
                                                            float player_fwd_d) noexcept {
    float vis = 5.0f;
    if (max_pd > 0.0f) {
        const float span = std::max(radius, 3.0f);
        const float t = std::clamp(max_pd / span, 0.0f, 1.0f);
        vis = 5.0f - 4.0f * t;
    }
    float rear_scale = 1.0f;
    if (cos_v < -0.05f && d_player > 2.5f) {
        const float t_ang = std::clamp((-cos_v - 0.05f) / 0.35f, 0.0f, 1.0f);
        const float t_back = std::clamp((d_player - 2.5f) / 2.0f, 0.0f, 1.0f);
        rear_scale = std::min(rear_scale, 1.0f - 0.90f * t_back * t_ang);
    }
    if (player_fwd_d < -0.5f && d_player > 3.0f) {
        const float t_d = std::clamp((d_player - 3.0f) / 1.5f, 0.0f, 1.0f);
        const float t_bp = std::clamp((-player_fwd_d - 0.5f) / 2.0f, 0.0f, 1.0f);
        rear_scale = std::min(rear_scale, 1.0f - 0.92f * t_d * t_bp);
    }
    return vis * rear_scale;
}

/// Perceptually compressed base promotion score (`luma^0.35`, softer `0.05` distance falloff) so
/// extreme outdoor HDR lights (`luma=3.8..7.7`) never starve normal visible interior lamps 15:1,
/// while large in-view bonfires still rank cleanly above minor candles.
[[nodiscard]] inline float ComputeDynShadowPromoBaseScore(float score_luma, float eff_rad,
                                                          float d_player, bool is_warm) noexcept {
    const float eff_luma = std::pow(std::clamp(score_luma, 0.05f, 16.0f), 0.35f);
    return ((eff_luma * eff_rad) / (1.0f + 0.05f * d_player * d_player)) *
           (is_warm ? 1.25f : 0.85f);
}

/// True iff a native shadowed light lies strictly outside the view frustum, behind the camera OR
/// behind the Hunter (`player_fwd_d < -2.0 m`), and beyond the player's forward-shadow zone
/// (`> 4.5 m`). Near lights (`<= 4.5 m`) and in-frustum lights (`max_pd <= 1.0 m`) are NEVER
/// flagged `behind_cam`.
[[nodiscard]] constexpr bool IsDynShadowBehindCameraNative(float max_pd, float cos_v,
                                                           float d_player,
                                                           float player_fwd_d) noexcept {
    return (max_pd > 1.0f) && (d_player > 4.5f) && ((cos_v < -0.15f) || (player_fwd_d < -2.0f));
}

/// Advances promotion fade: instant (`1.0`) when `instant_activate`, smooth `0.22 s` ramp-in for
/// on-screen budget re-entry, and smooth `0.25 s` fade-out when evicted (`!in_active`).
[[nodiscard]] constexpr float StepDynShadowPromoFade(float cur_fade, float dt, bool in_active,
                                                     bool instant_activate) noexcept {
    if (in_active) {
        return instant_activate ? 1.0f : std::min(1.0f, cur_fade + dt * (1.0f / 0.22f));
    }
    return std::max(0.0f, cur_fade - dt * (1.0f / 0.25f));
}

// ============================================================================
// Extended Local Shadow Face Addressing (Phase 1: 48 -> 144 Faces / 24 Cubemaps)
// Exact mirror of `gx_csm` constants & helpers (verified via static_assert in bb_golden_engine.cpp).
// ============================================================================
inline constexpr std::uint32_t kLocalShadowExtViewBank1 = 8u;
inline constexpr std::uint32_t kLocalShadowExtViewBank2 = 9u;
inline constexpr std::uint32_t kMaxLocalShadowFaces = 144u;
inline constexpr std::uint32_t kMaxShadowPassSlots = 160u;

[[nodiscard]] constexpr bool IsLocalShadowViewPass(std::uint32_t view_idx,
                                                   std::uint32_t pass_id) noexcept {
    return pass_id >= 5u && pass_id <= 0x34u &&
           (view_idx == 0u || view_idx == kLocalShadowExtViewBank1 ||
            view_idx == kLocalShadowExtViewBank2);
}

[[nodiscard]] constexpr std::uint32_t LocalShadowFaceIndex(std::uint32_t view_idx,
                                                           std::uint32_t pass_id) noexcept {
    if (pass_id < 5u || pass_id > 0x34u) {
        return 0xFFFFFFFFu;
    }
    if (view_idx == 0u) {
        return pass_id - 5u;
    }
    if (view_idx == kLocalShadowExtViewBank1) {
        return 48u + (pass_id - 5u);
    }
    if (view_idx == kLocalShadowExtViewBank2) {
        return 96u + (pass_id - 5u);
    }
    return 0xFFFFFFFFu;
}

[[nodiscard]] constexpr std::uint32_t ShadowPassSlotIndex(std::uint32_t view_idx,
                                                          std::uint32_t pass_id) noexcept {
    if (view_idx == 0u && pass_id < 64u) {
        return pass_id;
    }
    if (view_idx == kLocalShadowExtViewBank1 && pass_id >= 5u && pass_id <= 0x34u) {
        return 64u + (pass_id - 5u);
    }
    if (view_idx == kLocalShadowExtViewBank2 && pass_id >= 5u && pass_id <= 0x34u) {
        return 112u + (pass_id - 5u);
    }
    return 0xFFFFFFFFu;
}

[[nodiscard]] constexpr bool EncodeLocalShadowFaceViewPass(std::uint32_t face_idx,
                                                           std::uint32_t in_view_idx,
                                                           std::uint32_t& out_view_idx,
                                                           std::uint32_t& out_pass_id) noexcept {
    if (face_idx < 48u) {
        out_view_idx = in_view_idx;
        out_pass_id = face_idx + 5u;
        return true;
    }
    if (in_view_idx == 0u && face_idx < kMaxLocalShadowFaces) {
        const std::uint32_t bank = face_idx / 48u;
        out_view_idx = 7u + bank;
        out_pass_id = 5u + (face_idx % 48u);
        return true;
    }
    return false;
}

[[nodiscard]] constexpr bool ShouldUpdateRenderJobHighestSortKey(std::uint32_t sort_key) noexcept {
    return (sort_key >> 28u) < kLocalShadowExtViewBank1;
}

/// Rotates already-sorted extended local-shadow render jobs (`viewIdx in {8, 9}` and
/// `passId in [5..0x34]`) from the high sort-key tail right before `sortKey >= 0x0D400000u`
/// (i.e. strictly AFTER `viewIdx=0, passId<=0x34` and strictly BEFORE `passId=0x35..0x3f`
/// reflections, CSM DynOverlay `0x3d`, Main Scene `0x3e`, PostFX `0x3f`, and `viewIdx>=1`/HUD).
/// Preserves exact stability within every bank, touches zero non-shadow jobs, and is idempotent
/// (returns the number of extended entries moved before `0x0D400000u`).
template <typename EntryT, typename KeyFn>
inline std::size_t RotateExtendedLocalShadowSortEntries(EntryT* first, std::size_t count,
                                                        KeyFn&& get_key) noexcept {
    if (!first || count < 2u) {
        return 0u;
    }
    EntryT* const last = first + count;
    auto cmp_key = [&](const EntryT& entry, std::uint32_t key) noexcept {
        return get_key(entry) < key;
    };
    constexpr std::uint32_t kExtBank1Begin = (kLocalShadowExtViewBank1 << 28u) | (5u << 22u);
    constexpr std::uint32_t kExtBank1End = (kLocalShadowExtViewBank1 << 28u) | (0x35u << 22u);
    constexpr std::uint32_t kExtBank2Begin = (kLocalShadowExtViewBank2 << 28u) | (5u << 22u);
    constexpr std::uint32_t kExtBank2End = (kLocalShadowExtViewBank2 << 28u) | (0x35u << 22u);
    constexpr std::uint32_t kInsertKey = 0x0D400000u; // viewIdx=0, passId=0x35

    // Note: if already rotated once (idempotency check), ext entries sit BEFORE kInsertKey
    // while everything >= kInsertKey sits strictly after them; only rotate extended banks
    // found at or after `insert_pos`.
    EntryT* insert_pos = std::find_if(first, last, [&](const EntryT& e) noexcept {
        const std::uint32_t k = get_key(e);
        const std::uint32_t v = k >> 28u;
        return (v < kLocalShadowExtViewBank1 && k >= kInsertKey) ||
               (v >= kLocalShadowExtViewBank1 && !IsLocalShadowViewPass(v, (k >> 22u) & 0x3Fu));
    });
    if (insert_pos == last) {
        return 0u;
    }
    EntryT* const ext1_begin = std::lower_bound(insert_pos, last, kExtBank1Begin, cmp_key);
    EntryT* const ext1_end = std::lower_bound(ext1_begin, last, kExtBank1End, cmp_key);
    EntryT* const ext2_begin = std::lower_bound(ext1_end, last, kExtBank2Begin, cmp_key);
    EntryT* const ext2_end = std::lower_bound(ext2_begin, last, kExtBank2End, cmp_key);

    const bool has1 = (ext1_begin < ext1_end);
    const bool has2 = (ext2_begin < ext2_end);
    if (!has1 && !has2) {
        return 0u;
    }

    std::size_t moved = 0u;
    if (has1 && has2 && ext1_end == ext2_begin) {
        if (insert_pos < ext1_begin) {
            moved = static_cast<std::size_t>(ext2_end - ext1_begin);
            std::rotate(insert_pos, ext1_begin, ext2_end);
        }
        return moved;
    }
    if (has1 && insert_pos < ext1_begin) {
        const std::size_t n1 = static_cast<std::size_t>(ext1_end - ext1_begin);
        std::rotate(insert_pos, ext1_begin, ext1_end);
        insert_pos += n1;
        moved += n1;
    }
    if (has2 && insert_pos < ext2_begin) {
        const std::size_t n2 = static_cast<std::size_t>(ext2_end - ext2_begin);
        std::rotate(insert_pos, ext2_begin, ext2_end);
        moved += n2;
    }
    return moved;
}

/// Counts visible world-aligned cubemap faces (`1..6`) against the 6 main-camera frustum planes
/// (`dot(pl.xyz, P) + pl.w <= 0` = inside) using the exact 5-vertex 90-degree pyramid test,
/// `1.15x` reach, and `1.80 m` conservative margin from `LocalShadowFaceCullHook` so 12-tap PCSS
/// and reused pool slots never touch an unrendered face on camera turns.
[[nodiscard]] inline int CountVisibleCubemapFaces(const float pos[3], float radius,
                                                  const float planes[6][4]) noexcept {
    const float reach = std::max(0.1f, radius) * 1.15f;
    const float ox = pos[0];
    const float oy = pos[1];
    const float oz = pos[2];
    constexpr float kMarginM = 1.80f;
    // 6 world-aligned cubemap faces (+X, -X, +Y, -Y, +Z, -Z): each face pyramid has apex O and
    // 4 far corners C +- R +- U spanning the face of the cube [O - reach, O + reach]^3.
    static constexpr float kAxes[6][3][3] = {
        {{1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, {0.f, 0.f, 1.f}},  // +X
        {{-1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, {0.f, 0.f, 1.f}}, // -X
        {{0.f, 1.f, 0.f}, {1.f, 0.f, 0.f}, {0.f, 0.f, 1.f}},  // +Y
        {{0.f, -1.f, 0.f}, {1.f, 0.f, 0.f}, {0.f, 0.f, 1.f}}, // -Y
        {{0.f, 0.f, 1.f}, {1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}},  // +Z
        {{0.f, 0.f, -1.f}, {1.f, 0.f, 0.f}, {0.f, 1.f, 0.f}}, // -Z
    };
    int visible = 0;
    for (int f = 0; f < 6; ++f) {
        const float cx = ox + kAxes[f][0][0] * reach;
        const float cy = oy + kAxes[f][0][1] * reach;
        const float cz = oz + kAxes[f][0][2] * reach;
        const float rx = kAxes[f][1][0] * reach;
        const float ry = kAxes[f][1][1] * reach;
        const float rz = kAxes[f][1][2] * reach;
        const float ux = kAxes[f][2][0] * reach;
        const float uy = kAxes[f][2][1] * reach;
        const float uz = kAxes[f][2][2] * reach;

        const float vx[5] = {ox, cx + rx + ux, cx - rx + ux, cx + rx - ux, cx - rx - ux};
        const float vy[5] = {oy, cy + ry + uy, cy - ry + uy, cy + ry - uy, cy - ry - uy};
        const float vz[5] = {oz, cz + rz + uz, cz - rz + uz, cz + rz - uz, cz - rz - uz};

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
        if (!outside) {
            ++visible;
        }
    }
    return std::clamp(visible, 1, 6);
}

/// Computes target simultaneous cubemap budget for Enhanced Dynamic Shadows:
/// - Extended faces active (`144` faces / `24` cubemaps, or `96` / `16` on low-VRAM):
///   Both Enhanced (Full) (`mode == 2`) and Enhanced (Balanced) (`mode == 3`) scale cleanly by
///   `shadow_quality` (`Low=12, Default=16, High=20, Ultra=24`, clamped to `pool_cap_cubes`);
///   Balanced already saves GPU budget by skipping moving NPC torches while static candles/lamps
///   replay from `LocalShadowStaticCache` at ~0.002 ms/face.
/// - Stock 48-face fallback (`BB_DYN_SHADOW_EXT_FACES=0` or unexpanded pool):
///   `sq <= 1` -> 5, `sq == 2` -> 6, `sq >= 3` -> 7.
[[nodiscard]] constexpr int ComputeEnhancedDynShadowMaxTotal(int mode, int shadow_quality,
                                                             int pool_cap_cubes,
                                                             bool ext_faces_active) noexcept {
    (void)mode;
    if (!ext_faces_active) {
        const int base = (shadow_quality <= 1) ? 5 : ((shadow_quality == 2) ? 6 : 7);
        return std::clamp(base, 1, std::max(1, pool_cap_cubes));
    }
    int budget = 12;
    if (shadow_quality >= 4) {
        budget = 24;
    } else if (shadow_quality == 3) {
        budget = 20;
    } else if (shadow_quality == 2) {
        budget = 16;
    } else {
        budget = 12;
    }
    return std::clamp(budget, 1, std::max(1, pool_cap_cubes));
}

// ============================================================================
// Hand Lantern Sticky Classification & Player Self-Shadow Exclusion Predicates
// Exact mirror of `gx_csm` constants & predicates (verified in `bb_golden_engine.cpp`).
// ============================================================================
inline constexpr std::uint32_t kLocalShadowFlagHasPlayerPos = 1u << 0;
inline constexpr std::uint32_t kLocalShadowFlagHasPlayerTorch = 1u << 1;
inline constexpr std::uint32_t kLocalShadowFlagShadowBisectBypass = 1u << 2;
inline constexpr std::uint32_t kLocalShadowFlagForceLegacyMdi = 1u << 3;
inline constexpr std::uint32_t kLocalShadowFlagHasPlayerLantern = 1u << 4;

inline constexpr std::uint32_t kMaxNpcLanternCarriers = 4u;
inline constexpr std::uint32_t kMaxPlayerLanternExtraDispEntities = 24u;

[[nodiscard]] constexpr bool MatchesExtraCarrierDispEntity(
    std::uint64_t entity_addr, const std::uint64_t* extra_disp_entities,
    std::uint32_t extra_count) noexcept {
    if (entity_addr == 0ull || extra_disp_entities == nullptr) {
        return false;
    }
    const std::uint32_t cnt = (extra_count <= kMaxPlayerLanternExtraDispEntities)
                                  ? extra_count
                                  : kMaxPlayerLanternExtraDispEntities;
    for (std::uint32_t i = 0u; i < cnt; ++i) {
        if (extra_disp_entities[i] == entity_addr) {
            return true;
        }
    }
    return false;
}

inline constexpr float kHandLanternFaceMatchRadiusM = 0.35f;
inline constexpr float kHandLanternPlayerMaxHorizM = 0.55f;
inline constexpr float kHandLanternPlayerMinDyM = -0.35f;
inline constexpr float kHandLanternPlayerMaxDyM = 2.20f;
inline constexpr float kHandLanternPlayerMaxHalfExtentM = 1.50f;
inline constexpr float kNpcLanternMaxHorizM = 0.44f;
inline constexpr float kNpcLanternMinDyM = 0.50f;
inline constexpr float kNpcLanternMaxDyM = 1.35f;
inline constexpr float kNpcLanternMaxPlayerDistM = 30.0f;

/// Classifies whether a player-held light is the waist-mounted Hand Lantern (as opposed to the
/// extended Torch). Uses a tight initial latch (`horiz_d < 0.44 m`, `dy in [0.55, 1.30] m`) and
/// a wider sticky hold (`horiz_d < 0.65 m`, `dy in [0.10, 1.55] m`) so dodge rolls, crouches,
/// and attacks never momentarily drop Hand Lantern identity for a couple of frames.
[[nodiscard]] constexpr bool ClassifyPlayerHandLantern(bool is_player_held,
                                                       bool was_hand_lantern,
                                                       float horiz_d, float dy) noexcept {
    if (!is_player_held) {
        return false;
    }
    if (was_hand_lantern) {
        return (horiz_d < 0.65f) && (dy >= 0.10f) && (dy <= 1.55f);
    }
    return (horiz_d < 0.44f) && (dy >= 0.55f) && (dy <= 1.30f);
}

/// Classifies whether a non-player warm point light sits at an NPC's waist Hand Lantern mount
/// (e.g. Simon the Harrowed in Hunter's Nightmare): `hd <= 0.44 m`, `dy in [0.50, 1.35] m`.
[[nodiscard]] constexpr bool ClassifyNpcHandLantern(const float light_pos[3],
                                                    const float chr_pos[3],
                                                    float& out_score_d2) noexcept {
    const float dx = light_pos[0] - chr_pos[0];
    const float dy = light_pos[1] - chr_pos[1];
    const float dz = light_pos[2] - chr_pos[2];
    const float dh_sq = dx * dx + dz * dz;
    if (dh_sq > (kNpcLanternMaxHorizM * kNpcLanternMaxHorizM) ||
        dy < kNpcLanternMinDyM || dy > kNpcLanternMaxDyM) {
        return false;
    }
    const float dy_waist = dy - 0.95f;
    out_score_d2 = dh_sq + dy_waist * dy_waist;
    return true;
}

[[nodiscard]] constexpr bool IsPointNearHandLanternPos(const float light_pos[3],
                                                       const float lantern_pos[3]) noexcept {
    const float dx = light_pos[0] - lantern_pos[0];
    const float dy = light_pos[1] - lantern_pos[1];
    const float dz = light_pos[2] - lantern_pos[2];
    const float d2 = dx * dx + dy * dy + dz * dz;
    return d2 <= (kHandLanternFaceMatchRadiusM * kHandLanternFaceMatchRadiusM);
}

[[nodiscard]] constexpr bool IsHandLanternShadowFace(std::uint32_t ts_flags,
                                                     const float light_pos[3],
                                                     const float lantern_pos[3]) noexcept {
    if ((ts_flags & kLocalShadowFlagHasPlayerLantern) == 0u) {
        return false;
    }
    return IsPointNearHandLanternPos(light_pos, lantern_pos);
}

struct MatchedLanternCarrier {
    bool matched = false;
    bool has_carrier_pos = false;
    float carrier_pos[3]{0.0f, 0.0f, 0.0f};
    std::uint64_t carrier_disp_entity = 0ull;
};

template <typename NpcCarrierT>
[[nodiscard]] constexpr MatchedLanternCarrier MatchHandLanternCarrier(
    std::uint32_t ts_flags, const float light_pos[3], const float player_pos[3],
    const float player_lantern_pos[3], std::uint64_t player_disp_entity,
    const NpcCarrierT* npc_lanterns, std::uint32_t npc_lantern_count) noexcept {
    MatchedLanternCarrier out{};
    if (IsHandLanternShadowFace(ts_flags, light_pos, player_lantern_pos)) {
        out.matched = true;
        out.has_carrier_pos = (ts_flags & kLocalShadowFlagHasPlayerPos) != 0u;
        out.carrier_pos[0] = player_pos[0];
        out.carrier_pos[1] = player_pos[1];
        out.carrier_pos[2] = player_pos[2];
        out.carrier_disp_entity = player_disp_entity;
        return out;
    }
    if (!npc_lanterns) {
        return out;
    }
    const std::uint32_t cnt =
        (npc_lantern_count <= kMaxNpcLanternCarriers) ? npc_lantern_count : kMaxNpcLanternCarriers;
    for (std::uint32_t i = 0u; i < cnt; ++i) {
        if (IsPointNearHandLanternPos(light_pos, npc_lanterns[i].lantern_pos)) {
            out.matched = true;
            out.has_carrier_pos = true;
            out.carrier_pos[0] = npc_lanterns[i].chr_pos[0];
            out.carrier_pos[1] = npc_lanterns[i].chr_pos[1];
            out.carrier_pos[2] = npc_lanterns[i].chr_pos[2];
            out.carrier_disp_entity = npc_lanterns[i].disp_entity;
            return out;
        }
    }
    return out;
}

[[nodiscard]] constexpr bool IsCarrierSelfCasterAabbForHandLantern(
    std::uint64_t entity_addr, std::uint64_t carrier_disp_entity, bool is_map_or_obj,
    bool has_carrier_pos, const float carrier_pos[3], const float aabb_min[3],
    const float aabb_max[3]) noexcept {
    if (carrier_disp_entity != 0ull && entity_addr == carrier_disp_entity) {
        return true;
    }
    if (is_map_or_obj || !has_carrier_pos) {
        return false;
    }
    const float ex = 0.5f * (aabb_max[0] - aabb_min[0]);
    const float ey = 0.5f * (aabb_max[1] - aabb_min[1]);
    const float ez = 0.5f * (aabb_max[2] - aabb_min[2]);
    if (ex < 0.0f || ey < 0.0f || ez < 0.0f) {
        return false;
    }
    if (ex > kHandLanternPlayerMaxHalfExtentM || ey > kHandLanternPlayerMaxHalfExtentM ||
        ez > kHandLanternPlayerMaxHalfExtentM) {
        return false;
    }
    const float cx = 0.5f * (aabb_min[0] + aabb_max[0]);
    const float cy = 0.5f * (aabb_min[1] + aabb_max[1]);
    const float cz = 0.5f * (aabb_min[2] + aabb_max[2]);
    const float dx = cx - carrier_pos[0];
    const float dz = cz - carrier_pos[2];
    const float dh_sq = dx * dx + dz * dz;
    return (dh_sq <= (kHandLanternPlayerMaxHorizM * kHandLanternPlayerMaxHorizM)) &&
           (cy >= carrier_pos[1] + kHandLanternPlayerMinDyM) &&
           (cy <= carrier_pos[1] + kHandLanternPlayerMaxDyM);
}

[[nodiscard]] constexpr bool IsPlayerSelfCasterAabbForHandLantern(
    std::uint64_t entity_addr, std::uint64_t player_disp_entity, bool is_map_or_obj,
    bool has_player_pos, const float player_pos[3], const float aabb_min[3],
    const float aabb_max[3]) noexcept {
    return IsCarrierSelfCasterAabbForHandLantern(entity_addr, player_disp_entity, is_map_or_obj,
                                                 has_player_pos, player_pos, aabb_min, aabb_max);
}

// ============================================================================
// Phase 2 Enhanced Dynamic Shadows: GPU Hi-Z Point-Light Sphere Occlusion Policy
// ============================================================================
inline constexpr std::uint8_t kDynShadowHizHideFrames = 6u;
inline constexpr std::uint64_t kDynShadowHizMaxStaleFrames = 6ull;
inline constexpr float kDynShadowHizCamTurnDotMin = 0.985f; // ~10 deg/frame guard
inline constexpr float kDynShadowHizCamStepMaxM = 1.50f;

/// Conservative padded sphere radius (`r_test = radius * 1.05 + 0.35 m`) so any light whose
/// illumination or shadow spills around a corner or through a doorway projects onto visible pixels.
[[nodiscard]] constexpr float ComputeDynShadowHizTestRadius(float radius) noexcept {
    return std::max(0.0f, radius) * 1.05f + 0.35f;
}

/// Hard fail-open bypass: never Hi-Z-cull player-held lights (Torch / Hand Lantern) or lights
/// close to the Hunter (`d_player <= 4.0 m` or `d_player <= radius + 1.5 m`).
[[nodiscard]] constexpr bool ShouldBypassDynShadowHizCull(bool is_player_held, float d_player,
                                                          float radius) noexcept {
    return is_player_held || (d_player <= 4.0f) || (d_player <= (radius + 1.5f));
}

/// Decouples GPU Hi-Z query submission from occlusion application so Frame 0 bootstrap (before the
/// first GPU readback arrives) and transient camera-turn fail-open guards NEVER starve the GPU
/// query stream into a stale deadlock.
[[nodiscard]] constexpr bool ShouldSubmitDynShadowHizQuery(bool hiz_cull_enabled, bool bypass_hiz,
                                                           bool balanced_blocked) noexcept {
    return hiz_cull_enabled && !bypass_hiz && !balanced_blocked;
}

/// Fail-open camera guard: rapid camera rotation (`dot < 0.985`, > ~10 deg/frame), camera teleport
/// (`cam_step > 1.5 m`), or missing camera basis immediately resets occlusion hysteresis.
[[nodiscard]] constexpr bool IsDynShadowHizCameraGuardTriggered(bool have_cam_basis,
                                                                bool has_prev_cam,
                                                                float fwd_dot,
                                                                float cam_step_m) noexcept {
    if (!have_cam_basis) {
        return true;
    }
    if (!has_prev_cam) {
        return false;
    }
    return (fwd_dot < kDynShadowHizCamTurnDotMin) || (cam_step_m > kDynShadowHizCamStepMaxM);
}

/// Parses `BB_DYN_SHADOW_HIZ_CULL` env value (default ON; `"0"` disables).
[[nodiscard]] constexpr bool ParseDynShadowHizCullEnv(const char* raw) noexcept {
    return !raw || (raw[0] != '0');
}

/// Asymmetric occlusion hysteresis:
///   - Show (`visible == true` or `fail_open == true`): instant reset to `0` (0-frame pop-in lag!).
///   - Hide (`visible == false`): saturating increment up to `255` (occluded once `>= 6` consecutive).
[[nodiscard]] constexpr std::uint8_t UpdateDynShadowHizOcclusionFrames(std::uint8_t cur_frames,
                                                                       bool visible,
                                                                       bool fail_open) noexcept {
    if (fail_open || visible) {
        return 0u;
    }
    return (cur_frames < 255u) ? static_cast<std::uint8_t>(cur_frames + 1u) : 255u;
}

} // namespace BbDynShadow

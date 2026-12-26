// SPDX-License-Identifier: GPL-2.0-or-later
// Pure C++20 policy helpers for Enhanced Dynamic Shadows (zero Vulkan/guest dependencies) so
// distance/tier hysteresis, radius-aware effective distance, continuous frustum weighting, and
// fade transitions are 100% deterministic and unit-testable.
#pragma once

#include <algorithm>
#include <cmath>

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

} // namespace BbDynShadow

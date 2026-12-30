// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Experimental Native Cloth & Wind Engine (C++20)
// File: gpu/cloth_exp/cloth_exp_xpbd.h
//
// Mode 1.2: Small-Steps FP64 XPBD Cloth Solver (Native Any-FPS)
//   - Character-anchor-centered FP64 positions & explicit FP64 velocities
//   - Binary compilation of PS4 Havok scalar + 16-wide Mx SoA constraint sets
//     (`StandardLink`, `StretchLink`, `CompressibleLink`, `BendLink`,
//     `BendStiffness`, `LocalRange`) into compliant XPBD constraints with
//     dimensionless critical-ratio Rayleigh fiber damping
//   - Single-pass Small-Steps XPBD (`120 Hz` `[1..4]` substeps with hysteresis;
//     `2` passes strictly for micro-straps & rare no-LRA layers)
//   - Passive double-sided thin-plate triangle aerodynamics (drag + perpendicular
//     lift, O(1) idle early-out) with independent authentic `SprjWind`
//   - Hybrid collision: analytical FP64 midpoint swept anti-tunneling guard +
//     local-space Havok `collideParticles` (`0x0774260`) + per-collider AABB/mask
//     inelastic normal velocity clamping.
// ============================================================================
#pragma once

#include <cmath>
#include <cstdint>
#include <immintrin.h>

#include "common/types.h"

namespace BbClothExp {

struct XpbdTuningParams {
    float compliance_scale = 1.00f; // Calibrated natural heavy wool/leather default (1.00x)
    float aero_lift_scale = 1.00f;  // Calibrated physical thin-plate air drag & perpendicular lift
    float damping_scale = 1.00f;    // Calibrated critical-ratio fiber & velocity settling inertia
};

/// Lightweight periodic quality & performance snapshot consumed by the 16-second perf logger.
struct XpbdTelemetrySnapshot {
    std::uint64_t sim_calls = 0;
    std::uint64_t reinit_calls = 0;
    std::uint64_t lod_throttled_calls = 0;
    std::uint64_t substeps_total = 0;
    std::uint64_t sim_ns_total = 0;
    std::uint64_t aero_substeps = 0;
    std::uint64_t aero_skipped = 0;
    std::uint64_t ccd_substeps = 0;
    std::uint64_t ccd_skipped = 0;
    // Free-cloth tensile stretch histogram on steady instances (`steady_frames >= 16`,
    // `both-ends-hard` skin-pinned links excluded):
    // [0]: <=2%, [1]: 2..5%, [2]: 5..15%, [3]: 15..50%, [4]: 50..100%, [5]: >100%
    std::uint64_t stretch_hist[6]{};
    // Pre-collision (`after 4e`, before `4f/4g`) steady stretch comparison to isolate constraint
    // stretch from collision/LocalRange push separation:
    std::uint64_t pre4f_links_total = 0;
    std::uint64_t pre4f_links_over15 = 0;
    double pre4f_max_stretch_pct = 0.0;
    // Steady-state (`steady_frames >= 16`) worst free link after `4f/4g`:
    double free_max_stretch_pct = 0.0;
    std::uint32_t worst_stretch_npart = 0;
    double worst_stretch_rest_mm = 0.0;
    bool worst_stretch_is_tether = false;
    bool worst_stretch_has_pin = false;
    // Post-reinit wake transient (`1 <= steady_frames < 16`) peak free stretch:
    double wake_max_stretch_pct = 0.0;
    std::uint32_t wake_stretch_npart = 0;
    // Pre-4g (`LocalRange` minNormalDist push magnitude) & post-4g residual skin penetration:
    double pre4g_pen_mm = 0.0;
    std::uint64_t pre4g_pen_gt20_verts = 0;
    double post_res_pen_mm = 0.0;
    std::uint64_t post_res_pen_gt20_verts = 0;
};

/// Apples-to-apples Mode 0 / Mode 1 original Havok Cloth baseline stretch snapshot using the
/// identical link filter (`L >= 10 mm`, `both-ends-hard` excluded) as `XpbdTelemetrySnapshot`.
struct HavokBaselineTelemetrySnapshot {
    std::uint64_t sampled_steps = 0;
    std::uint64_t stretch_hist[6]{};
    double free_max_stretch_pct = 0.0;
    std::uint32_t worst_stretch_npart = 0;
    double worst_stretch_rest_mm = 0.0;
    bool worst_stretch_is_tether = false;
    bool worst_stretch_has_pin = false;
};

XpbdTuningParams Xpbd_GetTuning() noexcept;
void Xpbd_SetTuning(const XpbdTuningParams& params) noexcept;
void Xpbd_ResetTuningDefaults() noexcept;
XpbdTelemetrySnapshot Xpbd_ConsumeTelemetrySnapshot() noexcept;
void Xpbd_SampleHavokBaselineStretch(const u8* op, const u8* sim,
                                     const float* cur_pos_f) noexcept;
HavokBaselineTelemetrySnapshot Xpbd_ConsumeHavokBaselineSnapshot() noexcept;

/// Analytical conversion from Havok's authored per-PS4-substep normalized PBD stiffness
/// `k_unit` in `(0, 1]` at reference substep `ps4_sdt` to physical XPBD compliance `alpha` (m/N):
///   `alpha = w_sum * ps4_sdt^2 * (1 - k_unit) / k_unit`.
/// Makes physical Hookean stiffness `K = 1 / alpha` strictly invariant to frame rate and substeps!
inline double ComputeXpbdComplianceFromHavok(double k_unit, double w_sum,
                                             double ps4_sdt,
                                             double compliance_scale = 1.0) noexcept {
    if (!(w_sum > 1e-12)) {
        return 0.0;
    }
    const double k_clamped = (k_unit < 1e-4) ? 1e-4 : ((k_unit > 0.99995) ? 0.99995 : k_unit);
    if (k_clamped >= 0.9995) {
        // Authored as inextensible structural/tether fiber (`k == 1.0`).
        return 0.0;
    }
    const double base_alpha = w_sum * (ps4_sdt * ps4_sdt) * ((1.0 - k_clamped) / k_clamped);
    return base_alpha * ((compliance_scale > 0.05) ? compliance_scale : 0.05);
}

/// Quadrature-floored XPBD compliance matching Havok Cloth across multi-row curved garments
/// (`bd_m_1300` etc.): preserves 90-100% of authored `.hkx` stiffness on `< 1.0` leather/wool bends
/// (`hypot(intrinsic, stencil_compliance)` instead of `intrinsic + stencil_compliance`, which
/// previously softened `k = 0.6..0.9` coat panels by 2.5-11x!) while smoothly flooring `k >= 1.0`
/// links at `stencil_compliance` so conical capes/skirts never suffer `alpha = 0` membrane locking.
inline double ComputeXpbdMeshCalibratedCompliance(double k_raw, double w_sum,
                                                  double ps4_sdt,
                                                  double stencil_compliance,
                                                  double compliance_scale = 1.0) noexcept {
    if (!(w_sum > 1e-12)) {
        return 0.0;
    }
    const double kr = (k_raw < 1e-4) ? 1e-4 : k_raw;
    const double intrinsic = (kr < 1.0) ? ((1.0 - kr) / kr) : 0.0;
    const double sc = (compliance_scale > 0.05) ? compliance_scale : 0.05;
    const double eff_c = std::hypot(intrinsic, stencil_compliance);
    return w_sum * (ps4_sdt * ps4_sdt) * eff_c * sc;
}

/// Single bilateral/unilateral 2-particle XPBD distance constraint step in FP64 with Lagrange
/// multiplier `io_lambda` accumulation and dimensionless critical-ratio Rayleigh fiber damping
/// (`rayleigh_zeta` in `[0, 1]`: `c = 2 * zeta * sqrt(K * m_eff)` => `gamma = 2 * zeta * sqrt(alpha_tilde / w_sum)`).
/// Strictly mass-invariant, stiffness-invariant, and frame-rate-invariant.
/// Exposed inline for deterministic offline unit verification in `camera-motion-test`.
inline void SolveXpbdDistanceLinkFp64(double* x_a, double* x_b, const double* x_old_a,
                                      const double* x_old_b, double w_a, double w_b,
                                      double target_len, double alpha, double rayleigh_zeta,
                                      double sdt, bool unilateral_max, bool unilateral_min,
                                      double& io_lambda) noexcept {
    const double w_sum = w_a + w_b;
    if (!(w_sum > 1e-12)) {
        return;
    }
    const double dx = x_b[0] - x_a[0];
    const double dy = x_b[1] - x_a[1];
    const double dz = x_b[2] - x_a[2];
    const double len2 = dx * dx + dy * dy + dz * dz;
    if (!(len2 > 1e-18)) {
        return;
    }
    const double len = std::sqrt(len2);
    const double C = len - target_len;
    if (unilateral_max && !(C > 0.0) && !(io_lambda < 0.0)) {
        return;
    }
    if (unilateral_min && !(C < 0.0) && !(io_lambda > 0.0)) {
        return;
    }

    const double inv_len = 1.0 / len;
    const double nx = dx * inv_len;
    const double ny = dy * inv_len;
    const double nz = dz * inv_len;

    const double alpha_tilde = alpha / (sdt * sdt);
    const double gamma = (alpha_tilde > 0.0 && rayleigh_zeta > 0.0)
                             ? (2.0 * rayleigh_zeta * std::sqrt(alpha_tilde / w_sum))
                             : 0.0;
    double vel_term = 0.0;
    if (gamma > 0.0 && x_old_a != nullptr && x_old_b != nullptr) {
        const double rel_disp_n = ((x_b[0] - x_old_b[0]) - (x_a[0] - x_old_a[0])) * nx +
                                  ((x_b[1] - x_old_b[1]) - (x_a[1] - x_old_a[1])) * ny +
                                  ((x_b[2] - x_old_b[2]) - (x_a[2] - x_old_a[2])) * nz;
        vel_term = gamma * rel_disp_n;
    }

    const double denom = (1.0 + gamma) * w_sum + alpha_tilde;
    if (!(denom > 1e-18)) {
        return;
    }
    double d_lambda = -(C + alpha_tilde * io_lambda + vel_term) / denom;
    if (unilateral_max && (io_lambda + d_lambda > 0.0)) {
        d_lambda = -io_lambda;
    } else if (unilateral_min && (io_lambda + d_lambda < 0.0)) {
        d_lambda = -io_lambda;
    }
    io_lambda += d_lambda;

    // Note: C = |x_b - x_a| - L0 -> grad_b C = +n, grad_a C = -n:
    //   dx_a = w_a * grad_a C * d_lambda = -w_a * d_lambda * n
    //   dx_b = w_b * grad_b C * d_lambda = +w_b * d_lambda * n
    if (w_a > 0.0) {
        const double sa = -w_a * d_lambda;
        x_a[0] += sa * nx;
        x_a[1] += sa * ny;
        x_a[2] += sa * nz;
    }
    if (w_b > 0.0) {
        const double sb = w_b * d_lambda;
        x_b[0] += sb * nx;
        x_b[1] += sb * ny;
        x_b[2] += sb * nz;
    }
}

/// Fast single-pass Small-Steps XPBD distance solver (`gs_passes == 1`, `lambda == 0` on entry)
/// with dimensionless critical-ratio Rayleigh damping (`gamma = 2 * zeta * sqrt(alpha_tilde / w_sum)`).
/// Avoids all Lagrange-multiplier memory traffic (Macklin et al. 2019 Small-Steps theorem).
inline void SolveXpbdDistanceLinkSinglePassFp64(double* x_a, double* x_b, const double* x_old_a,
                                                const double* x_old_b, double w_a, double w_b,
                                                double target_len, double alpha,
                                                double rayleigh_zeta, double inv_sdt2,
                                                bool unilateral_max,
                                                bool unilateral_min) noexcept {
    const double w_sum = w_a + w_b;
    if (!(w_sum > 1e-12)) {
        return;
    }
    const double dx = x_b[0] - x_a[0];
    const double dy = x_b[1] - x_a[1];
    const double dz = x_b[2] - x_a[2];
    const double len2 = dx * dx + dy * dy + dz * dz;
    if (!(len2 > 1e-18)) {
        return;
    }
    const double len = std::sqrt(len2);
    const double C = len - target_len;
    if ((unilateral_max && !(C > 0.0)) || (unilateral_min && !(C < 0.0))) {
        return;
    }

    const double inv_len = 1.0 / len;
    const double nx = dx * inv_len;
    const double ny = dy * inv_len;
    const double nz = dz * inv_len;

    const double alpha_tilde = alpha * inv_sdt2;
    const double gamma = (alpha_tilde > 0.0 && rayleigh_zeta > 0.0)
                             ? (2.0 * rayleigh_zeta * std::sqrt(alpha_tilde / w_sum))
                             : 0.0;
    double vel_term = 0.0;
    if (gamma > 0.0) {
        const double rel_disp_n = ((x_b[0] - x_old_b[0]) - (x_a[0] - x_old_a[0])) * nx +
                                  ((x_b[1] - x_old_b[1]) - (x_a[1] - x_old_a[1])) * ny +
                                  ((x_b[2] - x_old_b[2]) - (x_a[2] - x_old_a[2])) * nz;
        vel_term = gamma * rel_disp_n;
    }

    const double denom = (1.0 + gamma) * w_sum + alpha_tilde;
    if (!(denom > 1e-18)) {
        return;
    }
    double d_lambda = -(C + vel_term) / denom;
    if (unilateral_max && d_lambda > 0.0) {
        return;
    }
    if (unilateral_min && d_lambda < 0.0) {
        return;
    }

    if (w_a > 0.0) {
        const double sa = -w_a * d_lambda;
        x_a[0] += sa * nx;
        x_a[1] += sa * ny;
        x_a[2] += sa * nz;
    }
    if (w_b > 0.0) {
        const double sb = w_b * d_lambda;
        x_b[0] += sb * nx;
        x_b[1] += sb * ny;
        x_b[2] += sb * nz;
    }
}

/// Physically-based thin-plate fluid-cloth aerodynamic acceleration (m/s^2) on a triangle with
/// unit normal `n` and relative air velocity `rv = v_air - v_tri`:
///   - Normal pressure drag: `a_drag = 0.5 * (rho / sigma) * C_d * |rv|^2 * cos(theta) * |cos(theta)| * n`
///     (strictly dissipative, slows swings and smoothly trails capes behind sprinting characters).
///   - True airfoil lift perpendicular to `rv`:
///     `l_perp = n - (n . u) * u`, `a_lift = 0.5 * (rho / sigma) * C_l * |rv|^2 * cos(theta) * l_perp`
///     (strictly satisfies `a_lift . rv == 0`, so it can never inject energy or levitate vertical cloth).
inline void ComputeXpbdThinPlateAeroAccelFp64(const double n[3], const double rv[3],
                                              double aero_scale, double out_acc[3]) noexcept {
    out_acc[0] = 0.0;
    out_acc[1] = 0.0;
    out_acc[2] = 0.0;
    const double v2_rel = rv[0] * rv[0] + rv[1] * rv[1] + rv[2] * rv[2];
    if (!(aero_scale > 1e-4) || !(v2_rel > 0.04)) { // < 0.20 m/s idle deadband
        return;
    }
    const double v_mag_raw = std::sqrt(v2_rel);
    const double v_mag = (v_mag_raw > 10.0) ? 10.0 : v_mag_raw;
    const double inv_vmag = 1.0 / v_mag_raw;
    const double ux = rv[0] * inv_vmag;
    const double uy = rv[1] * inv_vmag;
    const double uz = rv[2] * inv_vmag;

    const double cos_theta = ux * n[0] + uy * n[1] + uz * n[2];
    const double abs_cos = std::fabs(cos_theta);
    if (!(abs_cos > 1e-5)) {
        return;
    }

    // Physical air density (`1.225 kg/m^3`) over heavy Victorian oiled-leather/wool coat areal
    // density (`2.40 kg/m^2`), with strictly dissipative drag & zero-work perpendicular lift:
    constexpr double kAirOverFabricDensity = 1.225 / 2.40; // 0.5104 m^-1
    constexpr double kDragCoeff = 0.85;
    constexpr double kLiftCoeff = 0.35;
    const double q_accel = 0.5 * kAirOverFabricDensity * (v_mag * v_mag) * aero_scale;

    const double a_drag = q_accel * kDragCoeff * cos_theta * abs_cos;
    const double lift_fac = q_accel * kLiftCoeff * cos_theta;
    // Perpendicular lift vector `l_perp = n - cos_theta * u` (`l_perp . u == 0`, `|l_perp| == sin(theta)`):
    const double lx = n[0] - cos_theta * ux;
    const double ly = n[1] - cos_theta * uy;
    const double lz = n[2] - cos_theta * uz;

    out_acc[0] = a_drag * n[0] + lift_fac * lx;
    out_acc[1] = a_drag * n[1] + lift_fac * ly;
    out_acc[2] = a_drag * n[2] + lift_fac * lz;
}

/// Clamps artificial normal recoil velocity (`e = 0` driver-velocity-aware inelastic contact /
/// unilateral tether law) in FP64:
/// When a unilateral constraint or collider pushes `x` from `pre_x` to `post_x` along
/// `u = (post_x - pre_x) / |post_x - pre_x|`, ensures `(post_x - io_old_x) . u` never exceeds
/// `max(0, (pre_x - ref_old_x) . u, max_driver_step)`, preserving 100% of tangential motion and
/// friction while eliminating `push / sdt` lateral slingshot oscillations on belt straps & skirts.
inline void ClampXpbdInelasticPushFp64(const double pre_x[3], const double post_x[3],
                                       const double ref_old_x[3], double io_old_x[3],
                                       double max_driver_step = 0.0) noexcept {
    const double cdx = post_x[0] - pre_x[0];
    const double cdy = post_x[1] - pre_x[1];
    const double cdz = post_x[2] - pre_x[2];
    const double cd2 = cdx * cdx + cdy * cdy + cdz * cdz;
    if (!(cd2 > 1e-24)) {
        return;
    }
    const double inv_cd = 1.0 / std::sqrt(cd2);
    const double ux = cdx * inv_cd;
    const double uy = cdy * inv_cd;
    const double uz = cdz * inv_cd;

    const double pre_n = (pre_x[0] - ref_old_x[0]) * ux + (pre_x[1] - ref_old_x[1]) * uy +
                         (pre_x[2] - ref_old_x[2]) * uz;
    const double post_n = (post_x[0] - io_old_x[0]) * ux + (post_x[1] - io_old_x[1]) * uy +
                          (post_x[2] - io_old_x[2]) * uz;
    const double pre_pos = (pre_n > 0.0) ? pre_n : 0.0;
    const double allowed = (max_driver_step > pre_pos) ? max_driver_step : pre_pos;
    if (post_n > allowed) {
        const double corr = post_n - allowed;
        io_old_x[0] += ux * corr;
        io_old_x[1] += uy * corr;
        io_old_x[2] += uz * corr;
    }
}

/// Selects Small-Steps XPBD substep count in `[1, 4]` for `target_sdt` (default `1/120 s` =
/// `8.333 ms` for active player/nearby cloth; `1/60 s` = `16.667 ms` for distance-LOD throttled
/// distant NPCs) with `+/-15%` deadband hysteresis around `prev_substeps` so minor frame-time
/// variance never toggles substeps from frame to frame. At >=120 FPS native (`smooth_dt <= 8.333 ms`),
/// 1 substep already runs at or finer than the 120 Hz Small-Steps target.
inline int SelectXpbdSubstepsWithHysteresis(double smooth_dt, int prev_substeps,
                                            double target_sdt = 1.0 / 120.0) noexcept {
    const double t_sdt = (target_sdt > 1e-4) ? target_sdt : (1.0 / 120.0);
    const int raw_cld = static_cast<int>(std::ceil(smooth_dt / t_sdt));
    const int raw_sub = (raw_cld < 1) ? 1 : ((raw_cld > 4) ? 4 : raw_cld);
    if (prev_substeps < 1 || prev_substeps > 4) {
        return raw_sub;
    }
    const double upper_dt = static_cast<double>(prev_substeps) * t_sdt * 1.15;
    const double lower_dt = static_cast<double>(prev_substeps - 1) * t_sdt * 0.85;
    if (smooth_dt > upper_dt || (prev_substeps > 1 && smooth_dt < lower_dt)) {
        return raw_sub;
    }
    return prev_substeps;
}

/// Classifies narrow 1D/ribbon accessories (belts, straps, chains, pouches) and micro `MeshDeform`
/// proxy rigs (such as `bd_m_2200` `BD_M_2200_belt` `Sim[3]`: `n_part = 3`, `n_tris = 1`, `0`
/// `StretchLink`s driving `hclMeshMeshDeformOperator` with `scaleNormalBehaviour = 1`) versus wide
/// 2D garment sheets (coats, capes, skirts):
///   - Proxy triangles & narrow ribbons (`n_tris <= 32` or `>= 45%` open boundary edges, or small
///     layers lacking `StretchLink`) do not suffer from 2D conical skirt membrane locking and MUST
///     keep inextensible leather `StandardLink` compliance (`0.004`) so `MeshDeform` triangles never
///     inflate 3D belt geometry or bounce like rubber!
inline bool IsXpbdStrapOrProxyTopology(std::int32_t n_part, std::int32_t n_tris,
                                       std::int32_t boundary_edges, std::int32_t total_edges,
                                       bool has_stretch_links) noexcept {
    (void)n_part;
    if (n_tris <= 32) {
        return true;
    }
    if (!has_stretch_links) {
        // Any layer authored without `hclStretchLinkConstraintSet` (belts, micro-proxies, or
        // boss flesh/tentacle meshes) relies solely on `StandardLink` to prevent elongation.
        return true;
    }
    if (total_edges > 0 && (boundary_edges * 100 >= total_edges * 45)) {
        return true;
    }
    return false;
}

/// Maps `XPBD Fabric Softness (Compliance)` (`compliance_scale`) onto in-plane `StandardLink`
/// fiber compliance:
///   - Rigid articulated plate-armor shells (`is_rigid_plate == true`) clamp to `[0.70, 1.00]`
///     (matching `ComputeXpbdEffectiveBendScale`) so lowering softness to `0.10x` never membrane-
///     locks curved steel plates into a T-pose wing and raising it to `3.00x` never softens plates.
///   - Narrow belts/straps/proxies (`is_strap_or_proxy == true`) never soften `StandardLink` above
///     `1.0`, eliminating belt size growth & rubber-banding at high `Compliance`.
///   - Wide garment sheets floor in-plane stiffening at `0.35` (preventing curved-shell membrane
///     locking at `0.10x`) and allow at most a small `4%` shear cushion above `1.0`.
inline double ComputeXpbdEffectiveWeaveScale(double compliance_scale, bool is_strap_or_proxy,
                                             bool is_rigid_plate = false) noexcept {
    if (is_rigid_plate) {
        if (compliance_scale < 0.70) {
            return 0.70;
        }
        return (compliance_scale > 1.0) ? 1.0 : compliance_scale;
    }
    const double c = (compliance_scale > 0.05) ? compliance_scale : 0.05;
    if (is_strap_or_proxy) {
        return (c < 1.0) ? c : 1.0;
    }
    if (c <= 1.0) {
        return (c < 0.35) ? 0.35 : c;
    }
    return 1.0 + 0.04 * (c - 1.0);
}

/// Classifies rigid articulated plate-armor shells (such as Cainhurst Armor's 16-tile upper back
/// `BD_M_3200_back` / `BD_F_3200_back` / `BD_A_3209_back` and armored enemy rig `c1080`):
///   - FromSoftware explicitly authored ALL THREE constraint families (`StandardLink`, 2-particle
///     anti-folding `BendLink`, and 4-vertex dihedral `BendStiffness`) at near-rigid unit stiffness
///     (`>= 0.90` mean, with `BendStiffness` `~1.46x` stiffer than `StandardLink`).
///   - Soft-cloth XPBD stencils (`0.24 / 1.15`) invert that ratio by `7x`, buckling the curved
///     plate shell into a staircase step; conversely ultra-stiff stencils (`0.01 / 0.02`) cause
///     Gauss-curvature membrane locking that lifts the shoulder corner into a horizontal T-pose wing.
///   - Using Havok-proportional rigid-plate compliance (`0.50` weave/bend-link, `0.30` bend-quad,
///     `1` pass, `0` aero) matches `Classic` idle droop within `~7-8 mm` across `30..240 FPS` while
///     eliminating the staircase step completely.
inline bool IsXpbdRigidPlateTopology(double avg_std_k, std::int32_t std_cnt,
                                     double avg_bend_link_k, std::int32_t bend_link_cnt,
                                     double avg_bend_quad_k,
                                     std::int32_t bend_quad_cnt) noexcept {
    return std_cnt > 0 && bend_link_cnt > 0 && bend_quad_cnt > 0 && avg_std_k >= 0.90 &&
           avg_bend_link_k >= 0.90 && avg_bend_quad_k >= 0.90;
}

/// Maps `XPBD Fabric Softness (Compliance)` (`compliance_scale`) onto bending compliance:
///   - Rigid articulated plate-armor shells (`is_rigid_plate == true`) clamp to `[0.70, 1.00]`,
///     locking the calibrated `0.50 : 0.30` weave-to-dihedral ratio across the full `0.10..3.00`
///     slider range so steel plates neither wing up at `0.10x` nor staircase-buckle at `3.00x`.
///   - At `1.00x`: exact calibrated `1.00` drape parity.
///   - Below `1.00x` (`0.10..1.00`): smoothly ramps down to a `0.30` firm-leather floor so
///     shoulder capelets stay supple instead of freezing into rigid T-pose cones at `0.10x`.
///   - Above `1.00x` (`1.00..3.00`): linear softening for flowing silk/capes.
inline double ComputeXpbdEffectiveBendScale(double compliance_scale,
                                            bool is_rigid_plate = false) noexcept {
    if (is_rigid_plate) {
        if (compliance_scale < 0.70) {
            return 0.70;
        }
        return (compliance_scale > 1.0) ? 1.0 : compliance_scale;
    }
    if (compliance_scale < 1.0) {
        const double t = (compliance_scale - 0.10) / 0.90;
        return 0.30 + 0.70 * ((t > 0.0) ? t : 0.0);
    }
    return compliance_scale;
}

/// Converts Havok's authored `globalDampingPerSecond` (`damp_cfg`) into a per-substep velocity
/// retention factor in `[0, 1]`:
///   - `damp_cfg >= 1.0f` (e.g., quasi-static boss meshes `c5500` `damp=5.0` / `c5510` `damp=3.0`)
///     returns `0.0` (exact Havok `0x076fb90` parity).
///   - `damp_cfg < 1.0f` adds a `+0.65 s^-1` continuous-time settling floor so low-damping layers
///     (`damp = 0.001` on `269 / 1511` game layers) settle cleanly without ringing.
inline double ComputeXpbdVelocityDampFactor(float damp_cfg, double damp_scale,
                                            double sdt) noexcept {
    if (damp_cfg >= 1.0f) {
        return 0.0;
    }
    const double authored_rate =
        (damp_cfg > 0.0f) ? (-std::log(1.0 - static_cast<double>(damp_cfg))) : 0.0;
    const double base_rate = authored_rate + 0.65;
    return std::exp(-base_rate * damp_scale * sdt);
}

/// Selects Gauss-Seidel constraint pass count for `dist_constraints` & `bend_quads`:
///   - Normal garments & rigid plate-armor shells with LRA `StretchLink` tethers (`96.9%` of game
///     layers): `1` pass (Small-Steps XPBD; 1-hop LRA bounds global stretch in O(1) passes across
///     30..240 FPS without over-stiffening doubly-curved shells).
///   - Micro-straps/belt proxies (`is_strap_or_proxy && n_dist <= 48 && n_bend <= 16`, e.g.
///     `bd_m_2200` `Sim[3]` V-link belt) or rare layers without `StretchLink` (`n_tether == 0`):
///     `2` passes for tight V-link/chain convergence at negligible CPU cost.
inline int ComputeXpbdConstraintPassCount(bool is_strap_or_proxy, std::size_t n_dist,
                                          std::size_t n_bend, std::size_t n_tether) noexcept {
    if (n_tether == 0u || (is_strap_or_proxy && n_dist <= 48u && n_bend <= 16u)) {
        return 2;
    }
    return 1;
}

/// Determines whether an XPBD cloth instance was truly culled/paused (`elapsed_ns > 150 ms`)
/// rather than simply distance-LOD throttled at high FPS (e.g., an NPC updated every 4th frame at
/// 170 FPS = `23.5 ms`, which would falsely reset velocities under a hardcoded `> 2 frames` gate).
inline bool IsXpbdGapStaleNs(std::int64_t last_sim_ns, std::int64_t now_ns) noexcept {
    return (last_sim_ns > 0 && now_ns > last_sim_ns && (now_ns - last_sim_ns) > 150'000'000LL);
}

/// Computes effective step `dt` for an instance that may have been distance-LOD throttled across
/// multiple world frames (`wseq > prev_wseq + 1` while `!stale_gap`): if the engine passed a single
/// render-frame `dt` instead of the elapsed wall time between LOD updates, uses `max(dt, elapsed)`
/// clamped to `[0.00025, 0.10]` s so pin/collider velocities stay accurate without wooden resets.
inline float ComputeXpbdLodEffectiveDt(float dt, bool initialized, bool stale_gap,
                                       std::uint64_t prev_wseq, std::uint64_t cur_wseq,
                                       std::int64_t elapsed_ns) noexcept {
    if (initialized && !stale_gap && prev_wseq != 0u && cur_wseq > prev_wseq + 1u &&
        elapsed_ns > 0) {
        const float elapsed_s = static_cast<float>(static_cast<double>(elapsed_ns) * 1e-9);
        const float eff = (elapsed_s > dt) ? elapsed_s : dt;
        return (eff < 0.00025f) ? 0.00025f : ((eff > 0.10f) ? 0.10f : eff);
    }
    return dt;
}

/// Records pinned-vertex `hclMoveParticlesOperator` targets in exact FP64 for Mode 1.2.
void Xpbd_RecordMoveParticles(const u8* move_op, u8* sim, const u8* ref_buf) noexcept;

/// Prunes stale XPBD cloth instance states once per 64 world steps.
void Xpbd_OnWorldStepBegin(std::uint64_t world_seq) noexcept;

/// Mode 1.2 `hclSimulateOperator::preStep` replacement.
void Xpbd_PreStep(u8* op, u8* step_info) noexcept;

/// Mode 1.2 `hclSimulateOperator::simulate` replacement.
int Xpbd_Simulate(u8* op, u8* ctx, float dt) noexcept;

/// Thread-safe FP64 particle velocity readout for `04_SprjWind` in Mode 1.2.
bool Xpbd_CopyParticleVelocities(const u8* sim, __m128* out_vel, std::int32_t max_n) noexcept;

} // namespace BbClothExp

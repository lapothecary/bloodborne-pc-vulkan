// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Experimental Native Cloth & Wind Engine (C++20)
// File: gpu/cloth_exp/cloth_exp_xpbd.cpp
//
// Mode 1.2: Small-Steps FP64 XPBD Cloth Solver (Native Any-FPS)
//   1. Character-Anchor FP64 Coordinates + Explicit FP64 Velocities:
//      Eliminates world-space FP32 precision loss far from origin (`+0 B` TLS).
//   2. Binary Compilation of PS4 Havok Cloth Constraint Sets:
//      Compiles scalar and 16-wide `Mx` SoA `StandardLink`, `StretchLink`,
//      `CompressibleLink`, `BendLink`, and 4-vertex `BendStiffness` (planar
//      cotangent and dihedral rest-pose curvature) into calibrated XPBD
//      constraints with dimensionless critical-ratio Rayleigh damping.
//   3. Single-Pass Small-Steps XPBD (`120 Hz` `[1..4]` substeps w/ hysteresis):
//      Runs 1 pass on LRA-equipped garments (`96.9%` of game layers) and 2
//      passes strictly on micro-straps (`<=48` links) & rare no-LRA meshes.
//   4. Passive Double-Sided Thin-Plate Aerodynamics (`2.40 kg/m^2`):
//      Normal pressure drag + perpendicular airfoil lift with O(1) idle skip,
//      zero artificial upward levitation, and authentic 1.0x `SprjWind`.
//   5. Hybrid Local-Space Collision:
//      Pre-transformed `LocalRange` substep interpolation, FP64 swept midpoint
//      anti-tunneling guard (O(1) idle skip), local-space Havok `collideParticles`
//      (`0x0774260`), and per-collider AABB/mask inelastic recoil clamping.
// ============================================================================

#include "cloth_exp/cloth_exp_xpbd.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include "shim/bbport_toggles.h"
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include "cloth_exp/cloth_exp_local_fp64.h"
#include "cloth_exp/cloth_exp_runtime.h"
#include "shim/bbport_cheats.h"

namespace BbClothExp {

namespace {

// Centralized material, damping, and collision tuning constants calibrated across
// `bd_m_2200`, `bd_m_1300`, and a full 1,511-layer `.hkx` audit of all armor & boss rigs.
namespace XpbdConfig {
constexpr double kWeaveStencilCompliance = 0.24;       // wide 2D garment sheets (`StandardLink`)
constexpr double kStrapWeaveStencilCompliance = 0.0005;// belts, straps, proxies & no-LRA layers
constexpr double kRigidPlateWeaveStencilCompliance = 0.50; // Havok-proportional shell compliance (`StandardLink` + `BendLink`)
constexpr double kBendQuadStencilCompliance = 1.15;    // dihedral & `BendLink` fold floor
constexpr double kRigidPlateBendQuadStencilCompliance = 0.30; // Havok-proportional dihedral hinges (`BendStiffness`, 0.60x weave)
constexpr double kTetherStencilCompliance = 0.002;     // LRA `StretchLink` unilateral tethers
constexpr double kWeaveRayleighZeta = 0.50;            // dimensionless critical damping ratio
constexpr double kStrapRayleighZeta = 0.65;
constexpr double kBendRayleighZeta = 0.55;
constexpr double kTetherRayleighZeta = 0.50;
constexpr double kIdleAeroSpeed2 = 0.04;               // (0.20 m/s)^2 O(1) aero early-out
constexpr double kSweptCcdStep2 = 1.44e-4;             // (12 mm)^2 O(1) swept CCD early-out
constexpr double kColliderAabbPad = 0.10;              // m local AABB margin for post-clamp filter
constexpr double kColliderRotArm = 0.45;               // m effective angular lever arm
constexpr double kMaxParticleSpeed = 28.0;             // m/s velocity stability clamp
constexpr double kTeleportDist2 = 9.0;                 // (3.0 m)^2 frame jump reinit threshold
constexpr std::int32_t kEdgeScanMaxTris = 8192;        // covers all 1,511 game layers (max 5,928)
constexpr std::uint64_t kPruneStaleWorldFrames = 1024; // ~6 s at 170 FPS (avoids culling thrash)
} // namespace XpbdConfig

struct XpbdTelemetryAccum {
    std::atomic<std::uint64_t> sim_calls{0};
    std::atomic<std::uint64_t> reinit_calls{0};
    std::atomic<std::uint64_t> lod_throttled_calls{0};
    std::atomic<std::uint64_t> substeps_total{0};
    std::atomic<std::uint64_t> sim_ns_total{0};
    std::atomic<std::uint64_t> aero_substeps{0};
    std::atomic<std::uint64_t> aero_skipped{0};
    std::atomic<std::uint64_t> ccd_substeps{0};
    std::atomic<std::uint64_t> ccd_skipped{0};
    std::atomic<std::uint64_t> stretch_hist[6]{};
    // Pre-collision (`after 4e`, before `4f/4g`) steady stretch comparison:
    std::atomic<std::uint64_t> pre4f_links_total{0};
    std::atomic<std::uint64_t> pre4f_links_over15{0};
    std::atomic<std::uint64_t> pre4f_max_stretch_permille{0};
    // Packed peak free-cloth stretch (lock-free atomic max):
    //   bits 63..32: stretch_pct * 1000 (0.001% precision)
    //   bit  31:     is_tether (0 = dist, 1 = tether)
    //   bit  30:     has_pin_end (1 = PF, 0 = FF)
    //   bits 29..16: n_part (clamped <= 16383)
    //   bits 15..0:  rest_len in tenths of mm (rest_m * 10000)
    std::atomic<std::uint64_t> free_max_stretch_packed{0};
    std::atomic<std::uint64_t> wake_max_stretch_packed{0};
    // Pre-4g (`LocalRange` minNormalDist push) & post-4g residual skin penetration:
    std::atomic<std::uint64_t> pre4g_pen_um{0};
    std::atomic<std::uint64_t> pre4g_pen_gt20_verts{0};
    std::atomic<std::uint64_t> post_res_pen_um{0};
    std::atomic<std::uint64_t> post_res_pen_gt20_verts{0};
    // Apples-to-apples Mode 0 / Mode 1 Havok baseline stretch accumulators:
    std::atomic<std::uint64_t> havok_sampled_steps{0};
    std::atomic<std::uint64_t> havok_stretch_hist[6]{};
    std::atomic<std::uint64_t> havok_max_stretch_packed{0};
};

XpbdTelemetryAccum g_xpbd_telemetry{};

inline void AtomicFetchMax(std::atomic<std::uint64_t>& dst, std::uint64_t val) noexcept {
    std::uint64_t cur = dst.load(std::memory_order_relaxed);
    while (val > cur && !dst.compare_exchange_weak(cur, val, std::memory_order_relaxed)) {
    }
}

using GetActiveCfgFn = u8*(PS4_SYSV_ABI*)(u8*);

struct alignas(16) HkTransform4x4 {
    __m128 col[4];
};

std::atomic<float> g_xpbd_compliance_scale{1.00f};
std::atomic<float> g_xpbd_aero_lift_scale{1.00f};
std::atomic<float> g_xpbd_damping_scale{1.00f};

[[gnu::always_inline]] inline __m128 NormalizeQuatNR(__m128 q) noexcept {
    const __m128 half_v = _mm_set1_ps(0.5f);
    const __m128 three_v = _mm_set1_ps(3.0f);
    const __m128 d = _mm_dp_ps(q, q, 0xff);
    const __m128 r = _mm_rsqrt_ps(d);
    const __m128 nr =
        _mm_mul_ps(_mm_mul_ps(r, half_v), _mm_sub_ps(three_v, _mm_mul_ps(d, _mm_mul_ps(r, r))));
    return _mm_mul_ps(q, nr);
}

struct XpbdDistConstraint {
    std::uint16_t p_a = 0;
    std::uint16_t p_b = 0;
    std::uint8_t flags = 0; // bit 0: uni_max, bit 1: uni_min, bit 2: both-ends-hard (telemetry filter)
    double w_a = 0.0;
    double w_b = 0.0;
    double target_len = 0.0;
    double base_alpha = 0.0;    // physical compliance at scale=1.0
    double rayleigh_zeta = 0.0; // dimensionless critical damping ratio in [0, 1]
};

struct XpbdBendQuadConstraint {
    std::uint16_t p[4]{};
    bool use_rest_pose = false;
    double w_cot[4]{};
    double inv_m[4]{};
    double w_quad_sum = 0.0;
    double rest_curvature = 0.0;
    double base_alpha = 0.0;
};

struct XpbdLocalRangeEntry {
    std::uint16_t p_idx = 0;
    std::uint16_t ref_vtx_idx = 0;
    float max_dist = 0.0f;
    float max_normal_dist = 0.0f;
    float min_normal_dist = 0.0f;
};

struct XpbdLocalRangeSet {
    std::int32_t buffer_idx = 0;
    std::uint32_t shape_mode = 0;
    bool use_normal_range = false;
    bool is_feedback_buf = false;
    float stiffness = 1.0f;
    std::vector<XpbdLocalRangeEntry> entries;

    // Pre-transformed per-frame character-local reference points & unit normals so
    // multi-substep simulation (30/60 FPS) interpolates `LocalRange` synchronously with
    // pinned vertices and capsules while transforming `ref_buf` only ONCE per frame!
    bool prev_valid = false;
    bool cur_valid = false;
    bool has_normals_cur = false;
    std::vector<double> prev_ref_p; // [3 * entries.size()]
    std::vector<double> cur_ref_p;  // [3 * entries.size()]
    std::vector<double> prev_wn;    // [3 * entries.size()]
    std::vector<double> cur_wn;     // [3 * entries.size()]
};

struct XpbdFallbackCset {
    u8* cset = nullptr;
    std::int32_t cset_idx = 0;
};

struct XpbdColliderSnapshot {
    double m_prev[12]{}; // col0(0..2), col1(3..5), col2(6..8), pos_w(9..11)
    double m_cur[12]{};
    double lin_vel[3]{};
    float ang_vel[4]{};
    const u8* shape = nullptr;
    std::uint32_t shape_type = 0xffffffffu;
    bool valid = false;
    bool analytic_supported = false;
};

struct XpbdInstanceState {
    // Recursive because `Xpbd_Simulate` invokes `ClothExp_SprjWindAction_apply` ->
    // `Xpbd_CopyParticleVelocities` re-entrantly on the same Havok worker thread.
    std::recursive_mutex instance_mtx;
    const u8* sim_data = nullptr;
    std::int32_t n_part = 0;
    bool initialized = false;
    bool topology_compiled = false;
    bool mode_resumed = true;
    bool has_move_pins = false;
    bool is_strap_or_proxy = false;
    bool is_rigid_plate = false;
    std::uint64_t last_world_seq = 0;
    std::int64_t last_sim_ns = 0;
    std::uint32_t steady_frames = 0;

    double anchor_w[3]{0.0, 0.0, 0.0};
    double ps4_sdt = 1.0 / 30.0;
    double smooth_dt = 1.0 / 60.0;
    int active_substeps = 0;
    std::vector<double> x_loc;       // [3 * n_part]
    std::vector<double> x_old_sub;   // [3 * n_part]
    std::vector<double> pre_col_loc; // [3 * n_part] pre-collision local positions for inelastic clamp
    std::vector<double> v_world;     // [3 * n_part]
    std::vector<double> mass;        // [n_part]
    std::vector<double> inv_mass;    // [n_part]
    std::vector<double> radius;      // [n_part]
    std::vector<double> friction;    // [n_part]
    std::vector<std::uint8_t> pin_mask;

    std::vector<double> pin_world_prev; // [3 * n_part]
    std::vector<double> pin_world_cur;  // [3 * n_part]
    std::vector<double> vtx_area;       // [n_part] tributary surface area (m^2) for mass-invariant aero
    std::vector<double> aero_dv_accum;  // [3 * n_part] per-substep area-weighted aero delta-v
    double max_free_speed2 = 0.0;       // cached peak |v_world|^2 across free particles (O(1) idle aero skip)

    bool ref_xform_valid = false;
    double prev_ref_m[12]{};

    // Compiled Small-Steps XPBD constraints (`gs_passes = 1` => zero lambda array traffic!):
    std::vector<XpbdDistConstraint> dist_constraints;
    std::vector<XpbdBendQuadConstraint> bend_quads;
    std::vector<XpbdDistConstraint> tether_constraints;

    std::vector<XpbdLocalRangeSet> local_ranges;
    std::vector<XpbdFallbackCset> fallback_csets;
    bool has_non_analytic_colliders = false;
    std::vector<XpbdColliderSnapshot> col_snaps;
};

std::shared_mutex g_xpbd_map_mtx;
std::unordered_map<const u8*, std::shared_ptr<XpbdInstanceState>> g_xpbd_states;
std::atomic<std::uint64_t> g_xpbd_world_seq{1};
std::atomic<std::int64_t> g_xpbd_frame_now_ns{0};

// Returns an owning shared_ptr so periodic stale pruning in Xpbd_OnWorldStepBegin
// can never free an XpbdInstanceState while a worker thread holds its mutex or
// reads particle velocities (refs #60).
std::shared_ptr<XpbdInstanceState> GetOrCreateXpbdState(const u8* sim) {
    {
        std::shared_lock<std::shared_mutex> rlk(g_xpbd_map_mtx);
        auto it = g_xpbd_states.find(sim);
        if (it != g_xpbd_states.end()) [[likely]] {
            return it->second;
        }
    }
    std::unique_lock<std::shared_mutex> wlk(g_xpbd_map_mtx);
    auto& slot = g_xpbd_states[sim];
    if (!slot) {
        slot = std::make_shared<XpbdInstanceState>();
    }
    return slot;
}

void LoadTransformToFp64(const float* src16, double out12[12]) noexcept {
    out12[0] = src16[0];
    out12[1] = src16[1];
    out12[2] = src16[2];
    out12[3] = src16[4];
    out12[4] = src16[5];
    out12[5] = src16[6];
    out12[6] = src16[8];
    out12[7] = src16[9];
    out12[8] = src16[10];
    out12[9] = src16[12];
    out12[10] = src16[13];
    out12[11] = src16[14];
}

[[gnu::always_inline]] inline void TransformLocalPointFp64(const double m[12], const float lp[3],
                                                           double out[3]) noexcept {
    const double lx = lp[0], ly = lp[1], lz = lp[2];
    out[0] = m[9] + m[0] * lx + m[3] * ly + m[6] * lz;
    out[1] = m[10] + m[1] * lx + m[4] * ly + m[7] * lz;
    out[2] = m[11] + m[2] * lx + m[5] * ly + m[8] * lz;
}

[[gnu::always_inline]] inline void RotateLocalDirFp64(const double m[12], const float ld[3],
                                                      double out[3]) noexcept {
    const double lx = ld[0], ly = ld[1], lz = ld[2];
    out[0] = m[0] * lx + m[3] * ly + m[6] * lz;
    out[1] = m[1] * lx + m[4] * ly + m[7] * lz;
    out[2] = m[2] * lx + m[5] * ly + m[8] * lz;
}

/// Computes character anchor in exact FP64 from pinned particles (`pin_world_cur` or `invMass==0`).
void ComputeAnchorWorldFp64(const XpbdInstanceState& st, const float* cur_pos_f32,
                            double out_anc[3]) noexcept {
    double sx = 0.0, sy = 0.0, sz = 0.0;
    int cnt = 0;
    if (st.has_move_pins) {
        for (std::int32_t i = 0; i < st.n_part; ++i) {
            if ((st.pin_mask[std::size_t(i)] & 4u) != 0u) {
                sx += st.pin_world_cur[std::size_t(i) * 3u + 0u];
                sy += st.pin_world_cur[std::size_t(i) * 3u + 1u];
                sz += st.pin_world_cur[std::size_t(i) * 3u + 2u];
                ++cnt;
            }
        }
    }
    if (cnt == 0) {
        for (std::int32_t i = 0; i < st.n_part; ++i) {
            if (st.pin_mask[std::size_t(i)] != 0u) {
                sx += static_cast<double>(cur_pos_f32[i * 4 + 0]);
                sy += static_cast<double>(cur_pos_f32[i * 4 + 1]);
                sz += static_cast<double>(cur_pos_f32[i * 4 + 2]);
                ++cnt;
            }
        }
    }
    if (cnt == 0 && st.n_part > 0) {
        sx = static_cast<double>(cur_pos_f32[0]);
        sy = static_cast<double>(cur_pos_f32[1]);
        sz = static_cast<double>(cur_pos_f32[2]);
        cnt = 1;
    }
    const double inv = (cnt > 0) ? (1.0 / static_cast<double>(cnt)) : 0.0;
    out_anc[0] = sx * inv;
    out_anc[1] = sy * inv;
    out_anc[2] = sz * inv;
}

void EnsureParticlesAllocatedLocked(XpbdInstanceState& st, const u8* sim_data, std::int32_t n_part,
                                    const float* cur_pos_f32) {
    if (st.sim_data == sim_data && st.n_part == n_part &&
        static_cast<std::int32_t>(st.pin_mask.size()) == n_part) {
        return;
    }

    st.sim_data = sim_data;
    st.n_part = n_part;
    st.initialized = false;
    st.topology_compiled = false;
    st.has_move_pins = false;
    st.is_strap_or_proxy = false;
    st.is_rigid_plate = false;
    st.ref_xform_valid = false;

    const std::size_t n3 = static_cast<std::size_t>(n_part) * 3u;
    st.x_loc.assign(n3, 0.0);
    st.x_old_sub.assign(n3, 0.0);
    st.pre_col_loc.assign(n3, 0.0);
    st.v_world.assign(n3, 0.0);
    st.mass.assign(static_cast<std::size_t>(n_part), 0.02);
    st.inv_mass.assign(static_cast<std::size_t>(n_part), 0.0);
    st.radius.assign(static_cast<std::size_t>(n_part), 0.005);
    st.friction.assign(static_cast<std::size_t>(n_part), 0.25);
    st.pin_mask.assign(static_cast<std::size_t>(n_part), 0u);
    st.pin_world_prev.assign(n3, 0.0);
    st.pin_world_cur.assign(n3, 0.0);
    st.vtx_area.assign(static_cast<std::size_t>(n_part), 0.0);
    st.aero_dv_accum.assign(n3, 0.0);
    st.max_free_speed2 = 0.0;

    const u8* pdata = *reinterpret_cast<const u8* const*>(sim_data + 0x38);
    for (std::int32_t i = 0; i < n_part; ++i) {
        const float* pf = reinterpret_cast<const float*>(pdata + (std::size_t(i) << 4));
        const double m = std::max(1e-5, static_cast<double>(pf[0]));
        const double inv_m = static_cast<double>(pf[1]);
        st.mass[std::size_t(i)] = m;
        st.inv_mass[std::size_t(i)] = (inv_m > 1e-8) ? inv_m : 0.0;
        st.radius[std::size_t(i)] = std::clamp(static_cast<double>(pf[2]), 0.0, 0.25);
        st.friction[std::size_t(i)] = std::clamp(static_cast<double>(pf[3]), 0.0, 1.0);
        if (!(inv_m > 1e-8)) {
            st.pin_mask[std::size_t(i)] |= 1u;
        }
        st.pin_world_cur[std::size_t(i) * 3u + 0u] = cur_pos_f32[i * 4 + 0];
        st.pin_world_cur[std::size_t(i) * 3u + 1u] = cur_pos_f32[i * 4 + 1];
        st.pin_world_cur[std::size_t(i) * 3u + 2u] = cur_pos_f32[i * 4 + 2];
    }
    const std::int32_t n_fixed = *reinterpret_cast<const std::int32_t*>(sim_data + 0x50);
    const std::uint16_t* fixed_ids = *reinterpret_cast<const std::uint16_t* const*>(sim_data + 0x48);
    if (fixed_ids != nullptr && n_fixed > 0) {
        for (std::int32_t k = 0; k < n_fixed; ++k) {
            const std::uint16_t pid = fixed_ids[k];
            if (pid < n_part) {
                st.pin_mask[pid] |= 2u;
                st.inv_mass[pid] = 0.0;
            }
        }
    }
    st.pin_world_prev = st.pin_world_cur;
}

/// Compiles all Havok Cloth scalar & `Mx` 16-wide SoA constraint sets (`sim_data + 0xb8`) into
/// unified FP64 XPBD constraints once per cloth instance. Verified byte-for-byte against eboot.bin.
void CompileXpbdTopologyLocked(XpbdInstanceState& st, const u8* op, u8* sim, const u8* ctx) {
    if (st.topology_compiled) {
        return;
    }

    st.dist_constraints.clear();
    st.bend_quads.clear();
    st.tether_constraints.clear();
    st.local_ranges.clear();
    st.fallback_csets.clear();

    // Detect feedback `hclLocalRangeConstraintSet` reference buffers (Cleric Beast `c5000` and
    // Laurence `c4500` fur layers, where `LocalRange` reads the GPU render-output vertex buffer
    // copied by `hclInputConvertOperator` (`op_type == 14`) instead of a skinned skeleton buffer
    // written by `SimpleMeshBoneDeform` (`8`), `BoneSpaceSkin` (`18..21`), or `ObjectSpaceSkin`
    // (`22..25`)). On spawn/wake, that GPU vertex buffer still holds the unskinned standing FLVER
    // bind pose (`Y = 5..7.4 m`), so snapping to it or re-enforcing it after `StretchLink` locks
    // hair strands straight up toward the ceiling.
    std::uint64_t inconv_buf_mask = 0ULL;
    std::uint64_t skinned_buf_mask = 0ULL;
    if (ctx != nullptr) {
        const u8* cloth_data = *reinterpret_cast<const u8* const*>(ctx + 0x10);
        if (cloth_data != nullptr) {
            u8* const* all_ops = *reinterpret_cast<u8* const* const*>(cloth_data + 0x48);
            const std::int32_t n_all_ops =
                *reinterpret_cast<const std::int32_t*>(cloth_data + 0x50);
            auto classify_op = [&](const u8* op_k) {
                if (!op_k) {
                    return;
                }
                const std::uint32_t op_type =
                    *reinterpret_cast<const std::uint32_t*>(op_k + 0x18);
                auto mark = [](std::uint64_t& mask, std::int32_t idx) {
                    if (idx >= 0 && idx < 64) {
                        mask |= (1ULL << static_cast<unsigned>(idx));
                    }
                };
                if (op_type == 14u) { // hclInputConvertOperator
                    mark(inconv_buf_mask, *reinterpret_cast<const std::int32_t*>(op_k + 0x1c));
                    mark(inconv_buf_mask, *reinterpret_cast<const std::int32_t*>(op_k + 0x20));
                } else if (op_type == 8u) { // hclSimpleMeshBoneDeformOperator
                    mark(skinned_buf_mask, *reinterpret_cast<const std::int32_t*>(op_k + 0x68));
                } else if (op_type >= 18u && op_type <= 21u) { // BoneSpaceSkin*
                    mark(skinned_buf_mask, *reinterpret_cast<const std::int32_t*>(op_k + 0x30));
                } else if (op_type >= 22u && op_type <= 25u) { // ObjectSpaceSkin*
                    mark(skinned_buf_mask, *reinterpret_cast<const std::int32_t*>(op_k + 0x40));
                }
            };
            const std::int32_t state_idx = *reinterpret_cast<const std::int32_t*>(ctx + 0x18);
            const u8* const* states =
                *reinterpret_cast<const u8* const* const*>(cloth_data + 0x58);
            const std::int32_t n_states =
                *reinterpret_cast<const std::int32_t*>(cloth_data + 0x60);
            bool used_state_ops = false;
            if (all_ops != nullptr && n_all_ops > 0 && states != nullptr && state_idx >= 0 &&
                state_idx < n_states && states[state_idx] != nullptr) {
                const u8* state = states[state_idx];
                const std::int32_t n_state_ops =
                    *reinterpret_cast<const std::int32_t*>(state + 0x20);
                const std::int32_t* op_idxs =
                    *reinterpret_cast<const std::int32_t* const*>(state + 0x18);
                if (op_idxs != nullptr && n_state_ops > 0) {
                    used_state_ops = true;
                    for (std::int32_t k = 0; k < n_state_ops; ++k) {
                        const std::int32_t oi = op_idxs[k];
                        if (oi >= 0 && oi < n_all_ops) {
                            classify_op(all_ops[oi]);
                        }
                    }
                }
            }
            if (!used_state_ops && all_ops != nullptr && n_all_ops > 0) {
                for (std::int32_t k = 0; k < n_all_ops; ++k) {
                    classify_op(all_ops[k]);
                }
            }
        }
    }

    const u8* sim_data = st.sim_data;
    const std::int32_t n_part = st.n_part;
    const u8* cfg = ResolveFn<GetActiveCfgFn>(0x0748c50ULL)(sim);
    std::int32_t ps4_substeps = *reinterpret_cast<const std::int32_t*>(cfg + 0x18);
    if (ps4_substeps == 0) {
        ps4_substeps = *reinterpret_cast<const std::int32_t*>(op + 0x20);
    }
    ps4_substeps = std::max(1, ps4_substeps);
    const double ps4_sdt = (1.0 / 30.0) / static_cast<double>(ps4_substeps);
    st.ps4_sdt = ps4_sdt;

    // Exact Havok `0x1167a80` `adaptConstraintStiffness` base factor & `0x0772180` execution schedule:
    int mode = *reinterpret_cast<const std::int32_t*>(sim + 0x1cc);
    const float f0 = *reinterpret_cast<const float*>(sim + 0x1d0);
    const float f1 = *reinterpret_cast<const float*>(sim + 0x1d4);
    if (mode == 1) {
        mode = (op[0x38] != 0u) ? 2 : 1;
    }
    const bool adapts = (mode == 2) && !(ps4_substeps == 1 && f0 == 1.0f && f1 == 1.0f);
    double elastic_game_base = 1.0;
    if (adapts) {
        const double x = static_cast<double>(ps4_substeps) * double(f0) * double(f1);
        if (x > 0.0 && std::fabs(x - 1.0) > 1e-6) {
            elastic_game_base = std::pow(x, -1.725000023841858);
        }
    }

    const std::int32_t n_csets = *reinterpret_cast<const std::int32_t*>(sim_data + 0xc0);
    u8* const* csets = *reinterpret_cast<u8* const* const*>(sim_data + 0xb8);
    const std::int32_t n_cset_iters = std::max(1, *reinterpret_cast<const std::int32_t*>(op + 0x24));
    const std::int32_t n_execs = *reinterpret_cast<const std::int32_t*>(op + 0x30);
    std::vector<int> exec_counts(static_cast<std::size_t>(std::max(0, n_csets)),
                                 (n_execs > 0) ? 0 : 1);
    if (n_execs > 0) {
        const std::int32_t* exec_arr = *reinterpret_cast<const std::int32_t* const*>(op + 0x28);
        if (exec_arr != nullptr) {
            for (std::int32_t k = 0; k < n_execs; ++k) {
                const std::int32_t eid = exec_arr[k];
                if (eid >= 0 && eid < n_csets) {
                    ++exec_counts[static_cast<std::size_t>(eid)];
                }
            }
        }
    }

    constexpr double kWeaveStencilCompliance = XpbdConfig::kWeaveStencilCompliance;
    constexpr double kStrapWeaveStencilCompliance = XpbdConfig::kStrapWeaveStencilCompliance;
    constexpr double kBendQuadStencilCompliance = XpbdConfig::kBendQuadStencilCompliance;
    constexpr double kTetherStencilCompliance = XpbdConfig::kTetherStencilCompliance;
    constexpr double kTetherRayleighZeta = XpbdConfig::kTetherRayleighZeta;
    constexpr double kBendLinkRayleighZeta = XpbdConfig::kBendRayleighZeta;

    const std::uintptr_t vma_local_range = ResolveVma(0x06fb220ULL);
    const std::uintptr_t vma_stretch = ResolveVma(0x071ac50ULL);
    const std::uintptr_t vma_stretch_mx = ResolveVma(0x0720dc0ULL);
    const std::uintptr_t vma_std = ResolveVma(0x07422b0ULL);
    const std::uintptr_t vma_std_mx = ResolveVma(0x07420c0ULL);
    const std::uintptr_t vma_bend_stiff = ResolveVma(0x07386e0ULL);
    const std::uintptr_t vma_bend_stiff_mx = ResolveVma(0x0741f20ULL);
    const std::uintptr_t vma_bend_link = ResolveVma(0x07464d0ULL);
    const std::uintptr_t vma_bend_link_mx = ResolveVma(0x072b2d0ULL);
    const std::uintptr_t vma_comp_link = ResolveVma(0x07308c0ULL);

    // Pre-scan triangle mesh boundary-to-total edge ratio & `StretchLink` presence to classify
    // narrow belts / straps / chains / 1-triangle `MeshDeform` proxies (`BD_M_2200_belt` `Sim[3]`):
    bool has_stretch_cset = false;
    for (std::int32_t ci = 0; ci < n_csets; ++ci) {
        if (exec_counts[static_cast<std::size_t>(ci)] <= 0 || csets[ci] == nullptr) {
            continue;
        }
        void* const* vtbl = *reinterpret_cast<void* const* const*>(csets[ci]);
        const auto fn_addr = reinterpret_cast<std::uintptr_t>(vtbl[0x50 / 8]);
        if (fn_addr == vma_stretch || fn_addr == vma_stretch_mx) {
            has_stretch_cset = true;
            break;
        }
    }
    const std::int32_t mesh_n_idx = *reinterpret_cast<const std::int32_t*>(sim_data + 0x60);
    const std::uint16_t* mesh_tri_idx = *reinterpret_cast<const std::uint16_t* const*>(sim_data + 0x58);
    const std::int32_t mesh_n_tris = (mesh_tri_idx != nullptr && mesh_n_idx >= 3) ? (mesh_n_idx / 3) : 0;
    std::int32_t boundary_edges = 0;
    std::int32_t total_edges = 0;
    if (mesh_n_tris > 0 && mesh_n_tris <= XpbdConfig::kEdgeScanMaxTris) {
        std::vector<std::uint32_t> edges;
        edges.reserve(static_cast<std::size_t>(mesh_n_tris) * 3u);
        for (std::int32_t t = 0; t < mesh_n_tris; ++t) {
            const std::uint16_t v[3] = {
                mesh_tri_idx[std::size_t(t) * 3u + 0u],
                mesh_tri_idx[std::size_t(t) * 3u + 1u],
                mesh_tri_idx[std::size_t(t) * 3u + 2u],
            };
            if (v[0] >= n_part || v[1] >= n_part || v[2] >= n_part) {
                continue;
            }
            for (int e = 0; e < 3; ++e) {
                const std::uint32_t a = std::min(v[e], v[(e + 1) % 3]);
                const std::uint32_t b = std::max(v[e], v[(e + 1) % 3]);
                if (a != b) {
                    edges.push_back((a << 16u) | b);
                }
            }
        }
        std::sort(edges.begin(), edges.end());
        std::size_t idx_e = 0;
        while (idx_e < edges.size()) {
            std::size_t run = idx_e + 1u;
            while (run < edges.size() && edges[run] == edges[idx_e]) {
                ++run;
            }
            ++total_edges;
            if ((run - idx_e) == 1u) {
                ++boundary_edges;
            }
            idx_e = run;
        }
    }
    st.is_strap_or_proxy = IsXpbdStrapOrProxyTopology(n_part, mesh_n_tris, boundary_edges,
                                                      total_edges, has_stretch_cset);

    auto eff_inv_mass = [&](std::uint16_t pid) noexcept -> double {
        return (pid < n_part && st.pin_mask[pid] == 0u) ? st.inv_mass[pid] : 0.0;
    };

    auto fold_multi_exec = [&](double k_single, int reps) noexcept -> double {
        if (reps <= 1 || k_single >= 1.0) {
            return k_single;
        }
        return 1.0 - std::pow(std::max(0.0, 1.0 - k_single), static_cast<double>(reps));
    };

    // Pre-scan mean authored unit stiffness across StandardLink, BendLink, and BendStiffness to
    // classify rigid articulated plate-armor assemblies (e.g. Cainhurst `BD_M_3200_back`, where
    // 16 single-triangle steel tiles have `k >= 1.0` across all three constraint families and
    // must never receive soft-cloth `0.24 / 1.15` stencil compliance or silk-curtain aero lift).
    double sum_std_k = 0.0;
    std::int32_t cnt_std_k = 0;
    double sum_blk_k = 0.0;
    std::int32_t cnt_blk_k = 0;
    double sum_bq_k = 0.0;
    std::int32_t cnt_bq_k = 0;
    for (std::int32_t ci = 0; ci < n_csets; ++ci) {
        if (exec_counts[static_cast<std::size_t>(ci)] <= 0 || csets[ci] == nullptr) {
            continue;
        }
        const int cset_reps = n_cset_iters * exec_counts[static_cast<std::size_t>(ci)];
        const u8* cset = csets[ci];
        void* const* vtbl = *reinterpret_cast<void* const* const*>(cset);
        const auto fn_addr = reinterpret_cast<std::uintptr_t>(vtbl[0x50 / 8]);
        if (fn_addr == vma_std) {
            const std::int32_t cnt = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* link = *reinterpret_cast<const u8* const*>(cset + 0x20);
            for (std::int32_t i = 0; i < cnt; ++i, link += 0x0cu) {
                const std::uint16_t pa = *reinterpret_cast<const std::uint16_t*>(link + 0x00);
                const std::uint16_t pb = *reinterpret_cast<const std::uint16_t*>(link + 0x02);
                const float stiff = *reinterpret_cast<const float*>(link + 0x08);
                const double w_sum = eff_inv_mass(pa) + eff_inv_mass(pb);
                if (w_sum > 1e-12 && stiff > 1e-6f) {
                    sum_std_k += fold_multi_exec(double(stiff) * w_sum * elastic_game_base, cset_reps);
                    ++cnt_std_k;
                }
            }
        } else if (fn_addr == vma_std_mx) {
            const std::int32_t n_b = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* b_ptr = *reinterpret_cast<const u8* const*>(cset + 0x20);
            for (std::int32_t b = 0; b < n_b; ++b, b_ptr += 0x100u) {
                const auto* s_a = reinterpret_cast<const float*>(b_ptr + 0x40);
                const auto* s_b = reinterpret_cast<const float*>(b_ptr + 0x80);
                const auto* p_a = reinterpret_cast<const std::uint16_t*>(b_ptr + 0xc0);
                const auto* p_b = reinterpret_cast<const std::uint16_t*>(b_ptr + 0xe0);
                for (int lane = 0; lane < 16; ++lane) {
                    const double k_u = double(s_a[lane]) - double(s_b[lane]);
                    if (k_u > 1e-6 && (eff_inv_mass(p_a[lane]) + eff_inv_mass(p_b[lane])) > 1e-12) {
                        sum_std_k += fold_multi_exec(k_u * elastic_game_base, cset_reps);
                        ++cnt_std_k;
                    }
                }
            }
            const std::int32_t n_s = *reinterpret_cast<const std::int32_t*>(cset + 0x38);
            const u8* s_ptr = *reinterpret_cast<const u8* const*>(cset + 0x30);
            for (std::int32_t i = 0; i < n_s; ++i, s_ptr += 0x10u) {
                const double k_u = double(*reinterpret_cast<const float*>(s_ptr + 0x04)) -
                                   double(*reinterpret_cast<const float*>(s_ptr + 0x08));
                const std::uint16_t pa = *reinterpret_cast<const std::uint16_t*>(s_ptr + 0x0c);
                const std::uint16_t pb = *reinterpret_cast<const std::uint16_t*>(s_ptr + 0x0e);
                if (k_u > 1e-6 && (eff_inv_mass(pa) + eff_inv_mass(pb)) > 1e-12) {
                    sum_std_k += fold_multi_exec(k_u * elastic_game_base, cset_reps);
                    ++cnt_std_k;
                }
            }
        } else if (fn_addr == vma_bend_link) {
            const std::int32_t cnt = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* link = *reinterpret_cast<const u8* const*>(cset + 0x20);
            for (std::int32_t i = 0; i < cnt; ++i, link += 0x14u) {
                const std::uint16_t pa = *reinterpret_cast<const std::uint16_t*>(link + 0x00);
                const std::uint16_t pb = *reinterpret_cast<const std::uint16_t*>(link + 0x02);
                const float b_stiff = *reinterpret_cast<const float*>(link + 0x0c);
                const double w_sum = eff_inv_mass(pa) + eff_inv_mass(pb);
                if (w_sum > 1e-12 && b_stiff > 1e-6f) {
                    sum_blk_k +=
                        fold_multi_exec(double(b_stiff) * w_sum * elastic_game_base, cset_reps);
                    ++cnt_blk_k;
                }
            }
        } else if (fn_addr == vma_bend_link_mx) {
            const std::int32_t n_b = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* b_ptr = *reinterpret_cast<const u8* const*>(cset + 0x20);
            for (std::int32_t b = 0; b < n_b; ++b, b_ptr += 0x1c0u) {
                const auto* b_stiffs = reinterpret_cast<const float*>(b_ptr + 0xc0);
                const auto* p_a = reinterpret_cast<const std::uint16_t*>(b_ptr + 0x180);
                const auto* p_b = reinterpret_cast<const std::uint16_t*>(b_ptr + 0x1a0);
                for (int lane = 0; lane < 16; ++lane) {
                    const double w_sum = eff_inv_mass(p_a[lane]) + eff_inv_mass(p_b[lane]);
                    if (w_sum > 1e-12 && b_stiffs[lane] > 1e-6f) {
                        sum_blk_k += fold_multi_exec(
                            double(b_stiffs[lane]) * w_sum * elastic_game_base, cset_reps);
                        ++cnt_blk_k;
                    }
                }
            }
            const std::int32_t n_s = *reinterpret_cast<const std::int32_t*>(cset + 0x38);
            const u8* s_ptr = *reinterpret_cast<const u8* const*>(cset + 0x30);
            for (std::int32_t i = 0; i < n_s; ++i, s_ptr += 0x1cu) {
                const float b_stiff = *reinterpret_cast<const float*>(s_ptr + 0x0c);
                const std::uint16_t pa = *reinterpret_cast<const std::uint16_t*>(s_ptr + 0x18);
                const std::uint16_t pb = *reinterpret_cast<const std::uint16_t*>(s_ptr + 0x1a);
                const double w_sum = eff_inv_mass(pa) + eff_inv_mass(pb);
                if (w_sum > 1e-12 && b_stiff > 1e-6f) {
                    sum_blk_k +=
                        fold_multi_exec(double(b_stiff) * w_sum * elastic_game_base, cset_reps);
                    ++cnt_blk_k;
                }
            }
        } else if (fn_addr == vma_bend_stiff || fn_addr == vma_bend_stiff_mx) {
            auto accum_quad = [&](std::uint16_t pa, std::uint16_t pb, std::uint16_t pc,
                                  std::uint16_t pd, float wa_c, float wb_c, float wc_c, float wd_c,
                                  float bend_stiff) {
                const double wq = eff_inv_mass(pa) * double(wa_c) * double(wa_c) +
                                  eff_inv_mass(pb) * double(wb_c) * double(wb_c) +
                                  eff_inv_mass(pc) * double(wc_c) * double(wc_c) +
                                  eff_inv_mass(pd) * double(wd_c) * double(wd_c);
                if (wq > 1e-12 && std::fabs(bend_stiff) > 1e-8f) {
                    sum_bq_k += fold_multi_exec(
                        std::fabs(double(bend_stiff)) * wq * elastic_game_base, cset_reps);
                    ++cnt_bq_k;
                }
            };
            if (fn_addr == vma_bend_stiff) {
                const std::int32_t cnt = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
                const u8* link = *reinterpret_cast<const u8* const*>(cset + 0x20);
                for (std::int32_t i = 0; i < cnt; ++i, link += 0x20u) {
                    accum_quad(*reinterpret_cast<const std::uint16_t*>(link + 0x18),
                               *reinterpret_cast<const std::uint16_t*>(link + 0x1a),
                               *reinterpret_cast<const std::uint16_t*>(link + 0x1c),
                               *reinterpret_cast<const std::uint16_t*>(link + 0x1e),
                               *reinterpret_cast<const float*>(link + 0x00),
                               *reinterpret_cast<const float*>(link + 0x04),
                               *reinterpret_cast<const float*>(link + 0x08),
                               *reinterpret_cast<const float*>(link + 0x0c),
                               *reinterpret_cast<const float*>(link + 0x10));
                }
            } else {
                const std::int32_t n_b = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
                const u8* b_ptr = *reinterpret_cast<const u8* const*>(cset + 0x20);
                for (std::int32_t b = 0; b < n_b; ++b, b_ptr += 0x300u) {
                    const auto* wa = reinterpret_cast<const float*>(b_ptr + 0x000);
                    const auto* wb = reinterpret_cast<const float*>(b_ptr + 0x040);
                    const auto* wc = reinterpret_cast<const float*>(b_ptr + 0x080);
                    const auto* wd = reinterpret_cast<const float*>(b_ptr + 0x0c0);
                    const auto* bs = reinterpret_cast<const float*>(b_ptr + 0x100);
                    const auto* pa = reinterpret_cast<const std::uint16_t*>(b_ptr + 0x280);
                    const auto* pb = reinterpret_cast<const std::uint16_t*>(b_ptr + 0x2a0);
                    const auto* pc = reinterpret_cast<const std::uint16_t*>(b_ptr + 0x2c0);
                    const auto* pd = reinterpret_cast<const std::uint16_t*>(b_ptr + 0x2e0);
                    for (int lane = 0; lane < 16; ++lane) {
                        accum_quad(pa[lane], pb[lane], pc[lane], pd[lane], wa[lane], wb[lane],
                                   wc[lane], wd[lane], bs[lane]);
                    }
                }
                const std::int32_t n_s = *reinterpret_cast<const std::int32_t*>(cset + 0x38);
                const u8* s_ptr = *reinterpret_cast<const u8* const*>(cset + 0x30);
                for (std::int32_t i = 0; i < n_s; ++i, s_ptr += 0x30u) {
                    accum_quad(*reinterpret_cast<const std::uint16_t*>(s_ptr + 0x28),
                               *reinterpret_cast<const std::uint16_t*>(s_ptr + 0x2a),
                               *reinterpret_cast<const std::uint16_t*>(s_ptr + 0x2c),
                               *reinterpret_cast<const std::uint16_t*>(s_ptr + 0x2e),
                               *reinterpret_cast<const float*>(s_ptr + 0x00),
                               *reinterpret_cast<const float*>(s_ptr + 0x04),
                               *reinterpret_cast<const float*>(s_ptr + 0x08),
                               *reinterpret_cast<const float*>(s_ptr + 0x0c),
                               *reinterpret_cast<const float*>(s_ptr + 0x10));
                }
            }
        }
    }

    const double avg_std_k = (cnt_std_k > 0) ? (sum_std_k / double(cnt_std_k)) : 0.0;
    const double avg_blk_k = (cnt_blk_k > 0) ? (sum_blk_k / double(cnt_blk_k)) : 0.0;
    const double avg_bq_k = (cnt_bq_k > 0) ? (sum_bq_k / double(cnt_bq_k)) : 0.0;
    st.is_rigid_plate = IsXpbdRigidPlateTopology(avg_std_k, cnt_std_k, avg_blk_k, cnt_blk_k,
                                                 avg_bq_k, cnt_bq_k);

    const double weave_stencil =
        st.is_rigid_plate
            ? XpbdConfig::kRigidPlateWeaveStencilCompliance
            : (st.is_strap_or_proxy ? kStrapWeaveStencilCompliance : kWeaveStencilCompliance);
    const double bend_link_stencil =
        st.is_rigid_plate ? XpbdConfig::kRigidPlateWeaveStencilCompliance
                          : kBendQuadStencilCompliance;
    const double bend_quad_stencil =
        st.is_rigid_plate ? XpbdConfig::kRigidPlateBendQuadStencilCompliance
                          : kBendQuadStencilCompliance;
    const double weave_rayleigh_zeta =
        st.is_strap_or_proxy ? XpbdConfig::kStrapRayleighZeta : XpbdConfig::kWeaveRayleighZeta;

    for (std::int32_t ci = 0; ci < n_csets; ++ci) {
        if (exec_counts[static_cast<std::size_t>(ci)] <= 0) {
            continue;
        }
        const int cset_reps = n_cset_iters * exec_counts[static_cast<std::size_t>(ci)];
        u8* cset = csets[ci];
        if (!cset) {
            continue;
        }
        void* const* vtbl = *reinterpret_cast<void* const* const*>(cset);
        const auto fn_addr = reinterpret_cast<std::uintptr_t>(vtbl[0x50 / 8]);

        if (fn_addr == vma_std) {
            // hclStandardLinkConstraintSet (stride 0x0c):
            //   +0x00 u16 pA, +0x02 u16 pB, +0x04 f32 restLen, +0x08 f32 stiff (= k_unit / (wA+wB))
            const std::int32_t cnt = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* link = *reinterpret_cast<const u8* const*>(cset + 0x20);
            const double std_stencil = weave_stencil / static_cast<double>(std::max(1, cset_reps));
            for (std::int32_t i = 0; i < cnt; ++i, link += 0x0cu) {
                const std::uint16_t pa = *reinterpret_cast<const std::uint16_t*>(link + 0x00);
                const std::uint16_t pb = *reinterpret_cast<const std::uint16_t*>(link + 0x02);
                const float rest = *reinterpret_cast<const float*>(link + 0x04);
                const float stiff = *reinterpret_cast<const float*>(link + 0x08);
                if (pa >= n_part || pb >= n_part || !(rest >= 0.0f && rest < 20.0f)) {
                    continue;
                }
                const double wa = eff_inv_mass(pa);
                const double wb = eff_inv_mass(pb);
                const double w_sum = wa + wb;
                if (!(w_sum > 1e-12)) {
                    continue;
                }
                const double k_raw =
                    fold_multi_exec(double(stiff) * w_sum * elastic_game_base, cset_reps);
                st.dist_constraints.push_back(XpbdDistConstraint{
                    .p_a = pa,
                    .p_b = pb,
                    .flags = 0u,
                    .w_a = wa,
                    .w_b = wb,
                    .target_len = double(rest),
                    .base_alpha = ComputeXpbdMeshCalibratedCompliance(
                        k_raw, w_sum, ps4_sdt, std_stencil, 1.0),
                    .rayleigh_zeta = weave_rayleigh_zeta,
                });
            }
        } else if (fn_addr == vma_std_mx) {
            // hclStandardLinkConstraintSetMx:
            //   Batches (stride 0x100, 16 links): +0x00 rest[16], +0x40 stiffA[16], +0x80 stiffB[16],
            //                                     +0xc0 pA[16], +0xe0 pB[16]
            //   Singles (stride 0x10): +0x00 rest, +0x04 stiffA, +0x08 stiffB, +0x0c pA, +0x0e pB
            const std::int32_t n_b = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* b_ptr = *reinterpret_cast<const u8* const*>(cset + 0x20);
            const double std_stencil = weave_stencil / static_cast<double>(std::max(1, cset_reps));
            for (std::int32_t b = 0; b < n_b; ++b, b_ptr += 0x100u) {
                const auto* rests = reinterpret_cast<const float*>(b_ptr + 0x00);
                const auto* s_a = reinterpret_cast<const float*>(b_ptr + 0x40);
                const auto* s_b = reinterpret_cast<const float*>(b_ptr + 0x80);
                const auto* p_a = reinterpret_cast<const std::uint16_t*>(b_ptr + 0xc0);
                const auto* p_b = reinterpret_cast<const std::uint16_t*>(b_ptr + 0xe0);
                for (int lane = 0; lane < 16; ++lane) {
                    const std::uint16_t pa = p_a[lane];
                    const std::uint16_t pb = p_b[lane];
                    const float rest = rests[lane];
                    const double k_unit = double(s_a[lane]) - double(s_b[lane]);
                    if (pa >= n_part || pb >= n_part || !(k_unit > 1e-6) || !(rest >= 0.0f && rest < 20.0f)) {
                        continue;
                    }
                    const double wa = eff_inv_mass(pa);
                    const double wb = eff_inv_mass(pb);
                    const double w_sum = wa + wb;
                    if (!(w_sum > 1e-12)) {
                        continue;
                    }
                    const double k_raw = fold_multi_exec(k_unit * elastic_game_base, cset_reps);
                    st.dist_constraints.push_back(XpbdDistConstraint{
                        .p_a = pa,
                        .p_b = pb,
                        .flags = 0u,
                        .w_a = wa,
                        .w_b = wb,
                        .target_len = double(rest),
                        .base_alpha = ComputeXpbdMeshCalibratedCompliance(
                            k_raw, w_sum, ps4_sdt, std_stencil, 1.0),
                        .rayleigh_zeta = weave_rayleigh_zeta,
                    });
                }
            }
            const std::int32_t n_s = *reinterpret_cast<const std::int32_t*>(cset + 0x38);
            const u8* s_ptr = *reinterpret_cast<const u8* const*>(cset + 0x30);
            for (std::int32_t i = 0; i < n_s; ++i, s_ptr += 0x10u) {
                const float rest = *reinterpret_cast<const float*>(s_ptr + 0x00);
                const float sa = *reinterpret_cast<const float*>(s_ptr + 0x04);
                const float sb = *reinterpret_cast<const float*>(s_ptr + 0x08);
                const std::uint16_t pa = *reinterpret_cast<const std::uint16_t*>(s_ptr + 0x0c);
                const std::uint16_t pb = *reinterpret_cast<const std::uint16_t*>(s_ptr + 0x0e);
                const double k_unit = double(sa) - double(sb);
                if (pa >= n_part || pb >= n_part || !(k_unit > 1e-6) || !(rest >= 0.0f && rest < 20.0f)) {
                    continue;
                }
                const double wa = eff_inv_mass(pa);
                const double wb = eff_inv_mass(pb);
                const double w_sum = wa + wb;
                if (!(w_sum > 1e-12)) {
                    continue;
                }
                const double k_raw = fold_multi_exec(k_unit * elastic_game_base, cset_reps);
                st.dist_constraints.push_back(XpbdDistConstraint{
                    .p_a = pa,
                    .p_b = pb,
                    .flags = 0u,
                    .w_a = wa,
                    .w_b = wb,
                    .target_len = double(rest),
                    .base_alpha = ComputeXpbdMeshCalibratedCompliance(
                        k_raw, w_sum, ps4_sdt, std_stencil, 1.0),
                    .rayleigh_zeta = weave_rayleigh_zeta,
                });
            }
        } else if (fn_addr == vma_stretch) {
            // hclStretchLinkConstraintSet (LRA unilateral tether from anchor pA -> dynamic pB):
            const std::int32_t cnt = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* link = *reinterpret_cast<const u8* const*>(cset + 0x20);
            for (std::int32_t i = 0; i < cnt; ++i, link += 0x0cu) {
                const std::uint16_t pa = *reinterpret_cast<const std::uint16_t*>(link + 0x00);
                const std::uint16_t pb = *reinterpret_cast<const std::uint16_t*>(link + 0x02);
                const float rest = *reinterpret_cast<const float*>(link + 0x04);
                const float stiff = *reinterpret_cast<const float*>(link + 0x08);
                if (pa >= n_part || pb >= n_part || !(stiff > 1e-6f) || !(rest >= 0.0f && rest < 20.0f)) {
                    continue;
                }
                const double wb = eff_inv_mass(pb);
                if (!(wb > 1e-12)) {
                    continue;
                }
                const double k_raw = fold_multi_exec(double(stiff) * elastic_game_base, cset_reps);
                st.tether_constraints.push_back(XpbdDistConstraint{
                    .p_a = pa,
                    .p_b = pb,
                    .flags = 1u, // unilateral_max (`C = len - rest > 0`)
                    .w_a = 0.0,
                    .w_b = wb,
                    .target_len = double(rest),
                    .base_alpha = ComputeXpbdMeshCalibratedCompliance(
                        k_raw, wb, ps4_sdt, kTetherStencilCompliance, 1.0),
                    .rayleigh_zeta = kTetherRayleighZeta,
                });
            }
        } else if (fn_addr == vma_stretch_mx) {
            // hclStretchLinkConstraintSetMx:
            //   Batches (stride 0xc0, 16 links): +0x00 rest[16], +0x40 stiff[16], +0x80 pA[16], +0xa0 pB[16]
            //   Singles (stride 0x10): +0x00 rest, +0x04 stiff, +0x08 u32 pA, +0x0c u32 pB
            const std::int32_t n_b = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* b_ptr = *reinterpret_cast<const u8* const*>(cset + 0x20);
            for (std::int32_t b = 0; b < n_b; ++b, b_ptr += 0xc0u) {
                const auto* rests = reinterpret_cast<const float*>(b_ptr + 0x00);
                const auto* stiffs = reinterpret_cast<const float*>(b_ptr + 0x40);
                const auto* p_a = reinterpret_cast<const std::uint16_t*>(b_ptr + 0x80);
                const auto* p_b = reinterpret_cast<const std::uint16_t*>(b_ptr + 0xa0);
                for (int lane = 0; lane < 16; ++lane) {
                    const std::uint16_t pa = p_a[lane];
                    const std::uint16_t pb = p_b[lane];
                    const float rest = rests[lane];
                    const float stiff = stiffs[lane];
                    if (pa >= n_part || pb >= n_part || !(stiff > 1e-6f) || !(rest >= 0.0f && rest < 20.0f)) {
                        continue;
                    }
                    const double wb = eff_inv_mass(pb);
                    if (!(wb > 1e-12)) {
                        continue;
                    }
                    const double k_raw =
                        fold_multi_exec(double(stiff) * elastic_game_base, cset_reps);
                    st.tether_constraints.push_back(XpbdDistConstraint{
                        .p_a = pa,
                        .p_b = pb,
                        .flags = 1u,
                        .w_a = 0.0,
                        .w_b = wb,
                        .target_len = double(rest),
                        .base_alpha = ComputeXpbdMeshCalibratedCompliance(
                            k_raw, wb, ps4_sdt, kTetherStencilCompliance, 1.0),
                        .rayleigh_zeta = kTetherRayleighZeta,
                    });
                }
            }
            const std::int32_t n_s = *reinterpret_cast<const std::int32_t*>(cset + 0x38);
            const u8* s_ptr = *reinterpret_cast<const u8* const*>(cset + 0x30);
            if (s_ptr != nullptr && n_s > 0) {
                for (std::int32_t i = 0; i < n_s; ++i) {
                    const u8* cur_s = s_ptr + std::size_t(i) * 0x10u;
                    const float rest = *reinterpret_cast<const float*>(cur_s + 0x00);
                    const float stiff = *reinterpret_cast<const float*>(cur_s + 0x04);
                    const std::uint32_t pa32 = *reinterpret_cast<const std::uint32_t*>(cur_s + 0x08);
                    const std::uint32_t pb32 = *reinterpret_cast<const std::uint32_t*>(cur_s + 0x0c);
                    if (pa32 >= static_cast<std::uint32_t>(n_part) ||
                        pb32 >= static_cast<std::uint32_t>(n_part) ||
                        !(stiff > 1e-6f && stiff <= 1.05f) || !(rest >= 0.0f && rest < 20.0f)) {
                        break;
                    }
                    const double wb = eff_inv_mass(static_cast<std::uint16_t>(pb32));
                    if (!(wb > 1e-12)) {
                        continue;
                    }
                    const double k_raw =
                        fold_multi_exec(double(stiff) * elastic_game_base, cset_reps);
                    st.tether_constraints.push_back(XpbdDistConstraint{
                        .p_a = static_cast<std::uint16_t>(pa32),
                        .p_b = static_cast<std::uint16_t>(pb32),
                        .flags = 1u,
                        .w_a = 0.0,
                        .w_b = wb,
                        .target_len = double(rest),
                        .base_alpha = ComputeXpbdMeshCalibratedCompliance(
                            k_raw, wb, ps4_sdt, kTetherStencilCompliance, 1.0),
                        .rayleigh_zeta = kTetherRayleighZeta,
                    });
                }
            }
        } else if (fn_addr == vma_bend_link) {
            // hclBendLinkConstraintSet (stride 0x14):
            //   +0x00 u16 pA, +0x02 u16 pB, +0x04 bendMin, +0x08 stretchMax, +0x0c bendStiff, +0x10 stretchStiff
            const std::int32_t cnt = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* link = *reinterpret_cast<const u8* const*>(cset + 0x20);
            for (std::int32_t i = 0; i < cnt; ++i, link += 0x14u) {
                const std::uint16_t pa = *reinterpret_cast<const std::uint16_t*>(link + 0x00);
                const std::uint16_t pb = *reinterpret_cast<const std::uint16_t*>(link + 0x02);
                const float b_min = *reinterpret_cast<const float*>(link + 0x04);
                const float s_max = *reinterpret_cast<const float*>(link + 0x08);
                const float b_stiff = *reinterpret_cast<const float*>(link + 0x0c);
                const float s_stiff = *reinterpret_cast<const float*>(link + 0x10);
                if (pa >= n_part || pb >= n_part) {
                    continue;
                }
                const double wa = eff_inv_mass(pa);
                const double wb = eff_inv_mass(pb);
                const double w_sum = wa + wb;
                if (!(w_sum > 1e-12)) {
                    continue;
                }
                if (b_stiff > 1e-6f && b_min > 0.0f && b_min < 20.0f) {
                    const double k_b =
                        fold_multi_exec(double(b_stiff) * w_sum * elastic_game_base, cset_reps);
                    st.dist_constraints.push_back(XpbdDistConstraint{
                        .p_a = pa,
                        .p_b = pb,
                        .flags = 2u, // unilateral_min (`len < bendMin`)
                        .w_a = wa,
                        .w_b = wb,
                        .target_len = double(b_min),
                        .base_alpha = ComputeXpbdMeshCalibratedCompliance(
                            k_b, w_sum, ps4_sdt, bend_link_stencil, 1.0),
                        .rayleigh_zeta = kBendLinkRayleighZeta,
                    });
                }
                if (s_stiff > 1e-6f && s_max > 0.0f && s_max < 20.0f) {
                    const double k_s =
                        fold_multi_exec(double(s_stiff) * w_sum * elastic_game_base, cset_reps);
                    st.dist_constraints.push_back(XpbdDistConstraint{
                        .p_a = pa,
                        .p_b = pb,
                        .flags = 1u, // unilateral_max (`len > stretchMax`)
                        .w_a = wa,
                        .w_b = wb,
                        .target_len = double(s_max),
                        .base_alpha = ComputeXpbdMeshCalibratedCompliance(
                            k_s, w_sum, ps4_sdt, weave_stencil, 1.0),
                        .rayleigh_zeta = weave_rayleigh_zeta,
                    });
                }
            }
        } else if (fn_addr == vma_bend_link_mx) {
            // hclBendLinkConstraintSetMx:
            //   Batches (stride 0x1c0, 16 links): +0x00 bendMin[16], +0x40 stretchMax[16],
            //   +0x80 stretchStiff[16], +0xc0 bendStiff[16], +0x100 invMassA[16], +0x140 invMassB[16],
            //   +0x180 pA[16], +0x1a0 pB[16]
            const std::int32_t n_b = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* b_ptr = *reinterpret_cast<const u8* const*>(cset + 0x20);
            auto emit_bend_link = [&](std::uint16_t pa, std::uint16_t pb, float b_min, float s_max,
                                      float s_stiff, float b_stiff) {
                if (pa >= n_part || pb >= n_part) {
                    return;
                }
                const double wa = eff_inv_mass(pa);
                const double wb = eff_inv_mass(pb);
                const double w_sum = wa + wb;
                if (!(w_sum > 1e-12)) {
                    return;
                }
                if (b_stiff > 1e-6f && b_min > 0.0f && b_min < 20.0f) {
                    const double k_b =
                        fold_multi_exec(double(b_stiff) * w_sum * elastic_game_base, cset_reps);
                    st.dist_constraints.push_back(XpbdDistConstraint{
                        .p_a = pa,
                        .p_b = pb,
                        .flags = 2u,
                        .w_a = wa,
                        .w_b = wb,
                        .target_len = double(b_min),
                        .base_alpha = ComputeXpbdMeshCalibratedCompliance(
                            k_b, w_sum, ps4_sdt, bend_link_stencil, 1.0),
                        .rayleigh_zeta = kBendLinkRayleighZeta,
                    });
                }
                if (s_stiff > 1e-6f && s_max > 0.0f && s_max < 20.0f) {
                    const double k_s =
                        fold_multi_exec(double(s_stiff) * w_sum * elastic_game_base, cset_reps);
                    st.dist_constraints.push_back(XpbdDistConstraint{
                        .p_a = pa,
                        .p_b = pb,
                        .flags = 1u,
                        .w_a = wa,
                        .w_b = wb,
                        .target_len = double(s_max),
                        .base_alpha = ComputeXpbdMeshCalibratedCompliance(
                            k_s, w_sum, ps4_sdt, weave_stencil, 1.0),
                        .rayleigh_zeta = weave_rayleigh_zeta,
                    });
                }
            };
            for (std::int32_t b = 0; b < n_b; ++b, b_ptr += 0x1c0u) {
                const auto* b_mins = reinterpret_cast<const float*>(b_ptr + 0x00);
                const auto* s_maxs = reinterpret_cast<const float*>(b_ptr + 0x40);
                const auto* s_stiffs = reinterpret_cast<const float*>(b_ptr + 0x80);
                const auto* b_stiffs = reinterpret_cast<const float*>(b_ptr + 0xc0);
                const auto* p_a = reinterpret_cast<const std::uint16_t*>(b_ptr + 0x180);
                const auto* p_b = reinterpret_cast<const std::uint16_t*>(b_ptr + 0x1a0);
                for (int lane = 0; lane < 16; ++lane) {
                    emit_bend_link(p_a[lane], p_b[lane], b_mins[lane], s_maxs[lane], s_stiffs[lane],
                                   b_stiffs[lane]);
                }
            }
            const std::int32_t n_s = *reinterpret_cast<const std::int32_t*>(cset + 0x38);
            const u8* s_ptr = *reinterpret_cast<const u8* const*>(cset + 0x30);
            for (std::int32_t i = 0; i < n_s; ++i, s_ptr += 0x1cu) {
                const float b_min = *reinterpret_cast<const float*>(s_ptr + 0x00);
                const float s_max = *reinterpret_cast<const float*>(s_ptr + 0x04);
                const float s_stiff = *reinterpret_cast<const float*>(s_ptr + 0x08);
                const float b_stiff = *reinterpret_cast<const float*>(s_ptr + 0x0c);
                const std::uint16_t pa = *reinterpret_cast<const std::uint16_t*>(s_ptr + 0x18);
                const std::uint16_t pb = *reinterpret_cast<const std::uint16_t*>(s_ptr + 0x1a);
                emit_bend_link(pa, pb, b_min, s_max, s_stiff, b_stiff);
            }
        } else if (fn_addr == vma_comp_link) {
            // hclCompressibleLinkConstraintSet (stride 0x10):
            //   +0x00 u16 pA, +0x02 u16 pB, +0x04 restLen (max), +0x08 compLen (min), +0x0c stiff
            const std::int32_t cnt = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* link = *reinterpret_cast<const u8* const*>(cset + 0x20);
            const double comp_stencil =
                weave_stencil / static_cast<double>(std::max(1, cset_reps));
            for (std::int32_t i = 0; i < cnt; ++i, link += 0x10u) {
                const std::uint16_t pa = *reinterpret_cast<const std::uint16_t*>(link + 0x00);
                const std::uint16_t pb = *reinterpret_cast<const std::uint16_t*>(link + 0x02);
                const float rest = *reinterpret_cast<const float*>(link + 0x04);
                const float comp = *reinterpret_cast<const float*>(link + 0x08);
                const float stiff = *reinterpret_cast<const float*>(link + 0x0c);
                if (pa >= n_part || pb >= n_part || !(stiff > 1e-6f)) {
                    continue;
                }
                const double wa = eff_inv_mass(pa);
                const double wb = eff_inv_mass(pb);
                const double w_sum = wa + wb;
                if (!(w_sum > 1e-12)) {
                    continue;
                }
                const double k_raw =
                    fold_multi_exec(double(stiff) * w_sum * elastic_game_base, cset_reps);
                const double alpha = ComputeXpbdMeshCalibratedCompliance(
                    k_raw, w_sum, ps4_sdt, comp_stencil, 1.0);
                st.dist_constraints.push_back(XpbdDistConstraint{
                    .p_a = pa,
                    .p_b = pb,
                    .flags = 1u,
                    .w_a = wa,
                    .w_b = wb,
                    .target_len = double(rest),
                    .base_alpha = alpha,
                    .rayleigh_zeta = weave_rayleigh_zeta,
                });
                if (comp > 0.0f) {
                    st.dist_constraints.push_back(XpbdDistConstraint{
                        .p_a = pa,
                        .p_b = pb,
                        .flags = 2u,
                        .w_a = wa,
                        .w_b = wb,
                        .target_len = double(comp),
                        .base_alpha = alpha,
                        .rayleigh_zeta = weave_rayleigh_zeta,
                    });
                }
            }
        } else if (fn_addr == vma_bend_stiff || fn_addr == vma_bend_stiff_mx) {
            auto emit_quad = [&](std::uint16_t pa, std::uint16_t pb, std::uint16_t pc,
                                 std::uint16_t pd, float wa_c, float wb_c, float wc_c, float wd_c,
                                 float bend_stiff, float rest_curv, bool rest_pose) {
                if (pa >= n_part || pb >= n_part || pc >= n_part || pd >= n_part) {
                    return;
                }
                XpbdBendQuadConstraint q{};
                q.p[0] = pa;
                q.p[1] = pb;
                q.p[2] = pc;
                q.p[3] = pd;
                q.use_rest_pose = rest_pose;
                q.w_cot[0] = wa_c;
                q.w_cot[1] = wb_c;
                q.w_cot[2] = wc_c;
                q.w_cot[3] = wd_c;
                q.inv_m[0] = eff_inv_mass(pa);
                q.inv_m[1] = eff_inv_mass(pb);
                q.inv_m[2] = eff_inv_mass(pc);
                q.inv_m[3] = eff_inv_mass(pd);
                q.w_quad_sum = q.inv_m[0] * q.w_cot[0] * q.w_cot[0] +
                               q.inv_m[1] * q.w_cot[1] * q.w_cot[1] +
                               q.inv_m[2] * q.w_cot[2] * q.w_cot[2] +
                               q.inv_m[3] * q.w_cot[3] * q.w_cot[3];
                if (!(q.w_quad_sum > 1e-12) || !(std::fabs(bend_stiff) > 1e-8f)) {
                    return;
                }
                // Stored `bendStiff` is `-k_unit / w_quad_sum` (may exceed 1.0 on over-relaxed
                // shoulder capelets in `bd_m_1300`: `k_unit ~ 1.04..1.93` -> series stencil `1.00`!).
                const double k_raw = fold_multi_exec(
                    std::fabs(double(bend_stiff)) * q.w_quad_sum * elastic_game_base, cset_reps);
                q.rest_curvature = rest_curv;
                q.base_alpha = ComputeXpbdMeshCalibratedCompliance(
                    k_raw, q.w_quad_sum, ps4_sdt, bend_quad_stencil, 1.0);
                st.bend_quads.push_back(q);
            };

            if (fn_addr == vma_bend_stiff) {
                const bool use_rp = (cset[0x30] != 0u);
                const std::int32_t cnt = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
                const u8* link = *reinterpret_cast<const u8* const*>(cset + 0x20);
                for (std::int32_t i = 0; i < cnt; ++i, link += 0x20u) {
                    emit_quad(*reinterpret_cast<const std::uint16_t*>(link + 0x18),
                              *reinterpret_cast<const std::uint16_t*>(link + 0x1a),
                              *reinterpret_cast<const std::uint16_t*>(link + 0x1c),
                              *reinterpret_cast<const std::uint16_t*>(link + 0x1e),
                              *reinterpret_cast<const float*>(link + 0x00),
                              *reinterpret_cast<const float*>(link + 0x04),
                              *reinterpret_cast<const float*>(link + 0x08),
                              *reinterpret_cast<const float*>(link + 0x0c),
                              *reinterpret_cast<const float*>(link + 0x10),
                              *reinterpret_cast<const float*>(link + 0x14), use_rp);
                }
            } else {
                const bool use_rp = (cset[0x40] != 0u);
                const std::int32_t n_b = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
                const u8* b_ptr = *reinterpret_cast<const u8* const*>(cset + 0x20);
                for (std::int32_t b = 0; b < n_b; ++b, b_ptr += 0x300u) {
                    const auto* wa = reinterpret_cast<const float*>(b_ptr + 0x000);
                    const auto* wb = reinterpret_cast<const float*>(b_ptr + 0x040);
                    const auto* wc = reinterpret_cast<const float*>(b_ptr + 0x080);
                    const auto* wd = reinterpret_cast<const float*>(b_ptr + 0x0c0);
                    const auto* bs = reinterpret_cast<const float*>(b_ptr + 0x100);
                    const auto* rc = reinterpret_cast<const float*>(b_ptr + 0x140);
                    const auto* pa = reinterpret_cast<const std::uint16_t*>(b_ptr + 0x280);
                    const auto* pb = reinterpret_cast<const std::uint16_t*>(b_ptr + 0x2a0);
                    const auto* pc = reinterpret_cast<const std::uint16_t*>(b_ptr + 0x2c0);
                    const auto* pd = reinterpret_cast<const std::uint16_t*>(b_ptr + 0x2e0);
                    for (int lane = 0; lane < 16; ++lane) {
                        emit_quad(pa[lane], pb[lane], pc[lane], pd[lane], wa[lane], wb[lane],
                                  wc[lane], wd[lane], bs[lane], rc[lane], use_rp);
                    }
                }
                const std::int32_t n_s = *reinterpret_cast<const std::int32_t*>(cset + 0x38);
                const u8* s_ptr = *reinterpret_cast<const u8* const*>(cset + 0x30);
                for (std::int32_t i = 0; i < n_s; ++i, s_ptr += 0x30u) {
                    emit_quad(*reinterpret_cast<const std::uint16_t*>(s_ptr + 0x28),
                              *reinterpret_cast<const std::uint16_t*>(s_ptr + 0x2a),
                              *reinterpret_cast<const std::uint16_t*>(s_ptr + 0x2c),
                              *reinterpret_cast<const std::uint16_t*>(s_ptr + 0x2e),
                              *reinterpret_cast<const float*>(s_ptr + 0x00),
                              *reinterpret_cast<const float*>(s_ptr + 0x04),
                              *reinterpret_cast<const float*>(s_ptr + 0x08),
                              *reinterpret_cast<const float*>(s_ptr + 0x0c),
                              *reinterpret_cast<const float*>(s_ptr + 0x10),
                              *reinterpret_cast<const float*>(s_ptr + 0x14), use_rp);
                }
            }
        } else if (fn_addr == vma_local_range) {
            // hclLocalRangeConstraintSet (`0x06fb220` / `0x2553210` stride `0x10`):
            XpbdLocalRangeSet lr{};
            lr.buffer_idx = *reinterpret_cast<const std::int32_t*>(cset + 0x30);
            lr.stiffness = *reinterpret_cast<const float*>(cset + 0x34);
            lr.shape_mode = *reinterpret_cast<const std::uint32_t*>(cset + 0x38);
            lr.use_normal_range = (cset[0x3c] != 0u);
            if (lr.buffer_idx >= 0 && lr.buffer_idx < 64) {
                const std::uint64_t bit = (1ULL << static_cast<unsigned>(lr.buffer_idx));
                lr.is_feedback_buf =
                    ((inconv_buf_mask & bit) != 0ULL) && ((skinned_buf_mask & bit) == 0ULL);
            }
            const std::int32_t cnt = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* entries = *reinterpret_cast<const u8* const*>(cset + 0x20);
            if (entries != nullptr && cnt > 0) {
                lr.entries.reserve(static_cast<std::size_t>(cnt));
                for (std::int32_t i = 0; i < cnt; ++i) {
                    const u8* e = entries + std::size_t(i) * 0x10u;
                    const std::uint16_t pid = *reinterpret_cast<const std::uint16_t*>(e + 0x00);
                    if (pid >= n_part) {
                        continue;
                    }
                    lr.entries.push_back(XpbdLocalRangeEntry{
                        .p_idx = pid,
                        .ref_vtx_idx = *reinterpret_cast<const std::uint16_t*>(e + 0x02),
                        .max_dist = *reinterpret_cast<const float*>(e + 0x04),
                        .max_normal_dist = *reinterpret_cast<const float*>(e + 0x08),
                        .min_normal_dist = *reinterpret_cast<const float*>(e + 0x0c),
                    });
                }
            }
            const std::size_t lr3 = lr.entries.size() * 3u;
            lr.prev_ref_p.assign(lr3, 0.0);
            lr.cur_ref_p.assign(lr3, 0.0);
            lr.prev_wn.assign(lr3, 0.0);
            lr.cur_wn.assign(lr3, 0.0);
            lr.prev_valid = false;
            lr.cur_valid = false;
            lr.has_normals_cur = false;
            st.local_ranges.push_back(std::move(lr));
        } else {
            // Rare constraint sets (e.g. `hclVolumeConstraint` `0x076c7e0`): run in local space.
            st.fallback_csets.push_back(XpbdFallbackCset{.cset = cset, .cset_idx = ci});
        }
    }

    // Tag links whose BOTH endpoints are hard-pinned to the skinned skeleton (`pin_mask != 0` or
    // `LocalRange` with `stiffness >= 0.99 && max_dist < 5 mm`, e.g. 144/625 links on `bd_m_2200`
    // mantle) with `flags |= 4u` so stretch telemetry measures true free-cloth elongation only:
    {
        std::vector<std::uint8_t> hard_pinned(static_cast<std::size_t>(n_part), 0u);
        for (std::int32_t i = 0; i < n_part; ++i) {
            if (st.pin_mask[std::size_t(i)] != 0u) {
                hard_pinned[std::size_t(i)] = 1u;
            }
        }
        for (const XpbdLocalRangeSet& lr : st.local_ranges) {
            if (!lr.is_feedback_buf && lr.stiffness >= 0.99f) {
                for (const XpbdLocalRangeEntry& e : lr.entries) {
                    if (e.max_dist < 0.005f && e.p_idx < n_part) {
                        hard_pinned[std::size_t(e.p_idx)] = 1u;
                    }
                }
            }
        }
        for (XpbdDistConstraint& dc : st.dist_constraints) {
            if (hard_pinned[dc.p_a] != 0u && hard_pinned[dc.p_b] != 0u) {
                dc.flags |= 4u;
            }
        }
        for (XpbdDistConstraint& tc : st.tether_constraints) {
            if (hard_pinned[tc.p_a] != 0u && hard_pinned[tc.p_b] != 0u) {
                tc.flags |= 4u;
            }
        }
    }

    // Precompute tributary surface area `vtx_area[i]` (m^2) from initial positions so thin-plate
    // aerodynamics uses physical heavy wool/leather areal density (`2.40 kg/m^2`) rather than
    // Havok's arbitrary authored vertex masses (`bd_m_1300` uses 0.05..0.75 kg per vertex):
    st.vtx_area.assign(static_cast<std::size_t>(n_part), 0.0);
    const std::int32_t n_tri_idx = *reinterpret_cast<const std::int32_t*>(sim_data + 0x60);
    const std::uint16_t* tri_idx = *reinterpret_cast<const std::uint16_t* const*>(sim_data + 0x58);
    const float* init_pos = *reinterpret_cast<const float* const*>(sim + 0x18);
    if (tri_idx != nullptr && init_pos != nullptr && n_tri_idx >= 3) {
        const std::int32_t n_tris = n_tri_idx / 3;
        for (std::int32_t t = 0; t < n_tris; ++t) {
            const std::uint16_t i0 = tri_idx[std::size_t(t) * 3u + 0u];
            const std::uint16_t i1 = tri_idx[std::size_t(t) * 3u + 1u];
            const std::uint16_t i2 = tri_idx[std::size_t(t) * 3u + 2u];
            if (i0 >= n_part || i1 >= n_part || i2 >= n_part) {
                continue;
            }
            const double e1x = double(init_pos[i1 * 4 + 0]) - double(init_pos[i0 * 4 + 0]);
            const double e1y = double(init_pos[i1 * 4 + 1]) - double(init_pos[i0 * 4 + 1]);
            const double e1z = double(init_pos[i1 * 4 + 2]) - double(init_pos[i0 * 4 + 2]);
            const double e2x = double(init_pos[i2 * 4 + 0]) - double(init_pos[i0 * 4 + 0]);
            const double e2y = double(init_pos[i2 * 4 + 1]) - double(init_pos[i0 * 4 + 1]);
            const double e2z = double(init_pos[i2 * 4 + 2]) - double(init_pos[i0 * 4 + 2]);
            const double cx = e1y * e2z - e1z * e2y;
            const double cy = e1z * e2x - e1x * e2z;
            const double cz = e1x * e2y - e1y * e2x;
            const double a_third = (0.5 * std::sqrt(cx * cx + cy * cy + cz * cz)) * (1.0 / 3.0);
            if (std::isfinite(a_third) && a_third > 1e-9 && a_third < 1.0) {
                st.vtx_area[i0] += a_third;
                st.vtx_area[i1] += a_third;
                st.vtx_area[i2] += a_third;
            }
        }
    }

    st.topology_compiled = true;
}

/// Applies Havok's `hclSimulateOperator::transferMotion` (`0x0771290`) in exact FP64 (`sd+0x158`
/// translation ramp, `sd+0x16c` rotation ramp in deg/s, `R_old * R_blend * R_old^T` around pivot).
void ApplyTransferMotionXpbdFp64(const u8* sim_data, XpbdInstanceState& st,
                                 const void* old_xform_ptr, const void* new_xform_ptr,
                                 float dt) noexcept {
    if (!(dt > 1e-6f)) {
        return;
    }
    const float inv_dt = 1.0f / dt;

    using SetInverseFn = void(PS4_SYSV_ABI*)(void*, const void*);
    using SetMulFn = void(PS4_SYSV_ABI*)(void*, const void*, const void*);
    using MatToQuatFn = void(PS4_SYSV_ABI*)(__m128*, const void*);
    using QuatAngleFn = float(PS4_SYSV_ABI*)(const __m128*);
    using QuatAxisAngleFn = void(PS4_SYSV_ABI*)(__m128*, const __m128*, float);
    using QuatToMatFn = void(PS4_SYSV_ABI*)(void*, const __m128*);

    HkTransform4x4 inv_old{};
    HkTransform4x4 delta_xform{};
    ResolveFn<SetInverseFn>(0x043b980ULL)(&inv_old, old_xform_ptr);
    ResolveFn<SetMulFn>(0x043b9f0ULL)(&delta_xform, &inv_old, new_xform_ptr);

    alignas(16) float dx_col3[4]{};
    _mm_store_ps(dx_col3, delta_xform.col[3]);

    float trans_frac = 0.0f;
    if (sim_data[0x158] != 0u) {
        const double vx = static_cast<double>(dx_col3[0]) * static_cast<double>(inv_dt);
        const double vy = static_cast<double>(dx_col3[1]) * static_cast<double>(inv_dt);
        const double vz = static_cast<double>(dx_col3[2]) * static_cast<double>(inv_dt);
        const float lin_speed = static_cast<float>(std::sqrt(vx * vx + vy * vy + vz * vz));

        const float min_s = *reinterpret_cast<const float*>(sim_data + 0x15c);
        const float max_s = *reinterpret_cast<const float*>(sim_data + 0x160);
        const float min_b = *reinterpret_cast<const float*>(sim_data + 0x164);
        const float max_b = *reinterpret_cast<const float*>(sim_data + 0x168);
        if (lin_speed >= max_s) {
            trans_frac = max_b;
        } else if (!(lin_speed > min_s)) {
            trans_frac = min_b;
        } else {
            const float span = max_s - min_s;
            const float inv_s = (std::fabs(span) > 1e-5f) ? (1.0f / span) : 0.0f;
            trans_frac = min_b + ((max_b - min_b) * (lin_speed - min_s)) * inv_s;
        }
    }

    alignas(16) __m128 delta_quat{};
    ResolveFn<MatToQuatFn>(0x0449900ULL)(&delta_quat, &delta_xform);

    float rot_frac = 0.0f;
    if (sim_data[0x16c] != 0u) {
        const float angle_rad = ResolveFn<QuatAngleFn>(0x04497d0ULL)(&delta_quat);
        const float deg_per_sec = (inv_dt * angle_rad) * 57.295776f;
        const float min_s = *reinterpret_cast<const float*>(sim_data + 0x170);
        const float max_s = *reinterpret_cast<const float*>(sim_data + 0x174);
        const float min_b = *reinterpret_cast<const float*>(sim_data + 0x178);
        const float max_b = *reinterpret_cast<const float*>(sim_data + 0x17c);
        if (deg_per_sec >= max_s) {
            rot_frac = max_b;
        } else if (!(deg_per_sec > min_s)) {
            rot_frac = min_b;
        } else {
            const float span = max_s - min_s;
            const float inv_s = (std::fabs(span) > 1e-5f) ? (1.0f / span) : 0.0f;
            rot_frac = min_b + ((max_b - min_b) * (deg_per_sec - min_s)) * inv_s;
        }
    }

    if (!(trans_frac > 0.0f || rot_frac > 0.0f)) {
        return;
    }

    HkTransform4x4 local_blend{};
    local_blend.col[0] = _mm_setr_ps(1.0f, 0.0f, 0.0f, 0.0f);
    local_blend.col[1] = _mm_setr_ps(0.0f, 1.0f, 0.0f, 0.0f);
    local_blend.col[2] = _mm_setr_ps(0.0f, 0.0f, 1.0f, 0.0f);
    local_blend.col[3] = _mm_mul_ps(_mm_set1_ps(trans_frac), delta_xform.col[3]);

    const __m128 dq_v = delta_quat;
    const __m128 axis_sq = _mm_dp_ps(dq_v, dq_v, 0x7f);
    if (_mm_cvtss_f32(axis_sq) > 1.42e-14f && rot_frac > 0.0f) {
        const __m128 zero_v = _mm_setzero_ps();
        const __m128 le_zero = _mm_cmple_ps(axis_sq, zero_v);
        const __m128 r = _mm_rsqrt_ps(axis_sq);
        const __m128 nr = _mm_andnot_ps(
            le_zero,
            _mm_mul_ps(_mm_mul_ps(r, _mm_set1_ps(0.5f)),
                       _mm_sub_ps(_mm_set1_ps(3.0f), _mm_mul_ps(axis_sq, _mm_mul_ps(r, r)))));
        const __m128 axis = _mm_mul_ps(dq_v, nr);
        const __m128 w_bcast = _mm_shuffle_ps(dq_v, dq_v, 0xff);
        const __m128i sign_mask = _mm_slli_epi32(
            _mm_srli_epi32(_mm_castps_si128(_mm_cmplt_ps(w_bcast, zero_v)), 31), 31);
        alignas(16) const __m128 signed_axis = _mm_xor_ps(axis, _mm_castsi128_ps(sign_mask));
        const float full_angle = ResolveFn<QuatAngleFn>(0x04497d0ULL)(&delta_quat);
        alignas(16) __m128 scaled_quat{};
        ResolveFn<QuatAxisAngleFn>(0x0448e80ULL)(&scaled_quat, &signed_axis, rot_frac * full_angle);
        ResolveFn<QuatToMatFn>(0x0429b00ULL)(&local_blend, &scaled_quat);
    }

    const float* old_m = static_cast<const float*>(old_xform_ptr);
    const float* new_m = static_cast<const float*>(new_xform_ptr);
    alignas(16) float lb_m[16]{};
    std::memcpy(lb_m, &local_blend, 64);

    double r_old[3][3]{};
    double r_lb[3][3]{};
    for (int c = 0; c < 3; ++c) {
        for (int r = 0; r < 3; ++r) {
            r_old[r][c] = static_cast<double>(old_m[c * 4 + r]);
            r_lb[r][c] = static_cast<double>(lb_m[c * 4 + r]);
        }
    }
    double r_tmp[3][3]{};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            r_tmp[r][c] =
                r_old[r][0] * r_lb[0][c] + r_old[r][1] * r_lb[1][c] + r_old[r][2] * r_lb[2][c];
        }
    }
    double r_wm[3][3]{};
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c) {
            r_wm[r][c] =
                r_tmp[r][0] * r_old[c][0] + r_tmp[r][1] * r_old[c][1] + r_tmp[r][2] * r_old[c][2];
        }
    }

    const double tf_d = static_cast<double>(trans_frac);
    const double t_blend_w[3] = {
        tf_d * (static_cast<double>(new_m[12]) - static_cast<double>(old_m[12])),
        tf_d * (static_cast<double>(new_m[13]) - static_cast<double>(old_m[13])),
        tf_d * (static_cast<double>(new_m[14]) - static_cast<double>(old_m[14])),
    };
    const double piv_loc[3] = {
        static_cast<double>(old_m[12]) - st.anchor_w[0],
        static_cast<double>(old_m[13]) - st.anchor_w[1],
        static_cast<double>(old_m[14]) - st.anchor_w[2],
    };

    for (std::int32_t i = 0; i < st.n_part; ++i) {
        if (st.pin_mask[std::size_t(i)] != 0u) {
            continue;
        }
        double* x = &st.x_loc[std::size_t(i) * 3u];
        double* v = &st.v_world[std::size_t(i) * 3u];

        const double rx = x[0] - piv_loc[0];
        const double ry = x[1] - piv_loc[1];
        const double rz = x[2] - piv_loc[2];

        x[0] = piv_loc[0] + (r_wm[0][0] * rx + r_wm[0][1] * ry + r_wm[0][2] * rz) + t_blend_w[0];
        x[1] = piv_loc[1] + (r_wm[1][0] * rx + r_wm[1][1] * ry + r_wm[1][2] * rz) + t_blend_w[1];
        x[2] = piv_loc[2] + (r_wm[2][0] * rx + r_wm[2][1] * ry + r_wm[2][2] * rz) + t_blend_w[2];

        const double vx = v[0], vy = v[1], vz = v[2];
        v[0] = r_wm[0][0] * vx + r_wm[0][1] * vy + r_wm[0][2] * vz;
        v[1] = r_wm[1][0] * vx + r_wm[1][1] * vy + r_wm[1][2] * vz;
        v[2] = r_wm[2][0] * vx + r_wm[2][1] * vy + r_wm[2][2] * vz;
    }
}

/// Solves 4-vertex `BendStiffness` (`0x07386e0` / `0x07675f0`) in single-pass Small-Steps FP64 XPBD
/// with exact dimensionless critical-ratio Rayleigh dihedral damping (`gamma = 2 * zeta * sqrt(alpha_tilde / w_quad_sum)`).
/// Preserves exact Havok rest-pose dihedral curvature without lagrange-buffer memory traffic.
void SolveXpbdBendQuadSinglePassFp64(const XpbdBendQuadConstraint& q, std::vector<double>& x_loc,
                                     const std::vector<double>& x_old_sub, double compliance_scale,
                                     double bend_zeta, double inv_sdt2) noexcept {
    double* p0 = &x_loc[std::size_t(q.p[0]) * 3u];
    double* p1 = &x_loc[std::size_t(q.p[1]) * 3u];
    double* p2 = &x_loc[std::size_t(q.p[2]) * 3u];
    double* p3 = &x_loc[std::size_t(q.p[3]) * 3u];

    double cx = q.w_cot[0] * p0[0] + q.w_cot[1] * p1[0] + q.w_cot[2] * p2[0] + q.w_cot[3] * p3[0];
    double cy = q.w_cot[0] * p0[1] + q.w_cot[1] * p1[1] + q.w_cot[2] * p2[1] + q.w_cot[3] * p3[1];
    double cz = q.w_cot[0] * p0[2] + q.w_cot[1] * p1[2] + q.w_cot[2] * p2[2] + q.w_cot[3] * p3[2];

    if (q.use_rest_pose && std::fabs(q.rest_curvature) > 1e-9) {
        // Exact eboot.bin `0x0767646..0x0767707` (`vpshufd 0xc9` SIMD cross-product order):
        //   e_ac = p0 - p2, e_bc = p1 - p2, e_dc = p3 - p2
        //   n1 = e_dc x e_ac, n2 = e_bc x e_dc (curves shoulder capelets inward onto body!)
        const double acx = p0[0] - p2[0], acy = p0[1] - p2[1], acz = p0[2] - p2[2];
        const double bcx = p1[0] - p2[0], bcy = p1[1] - p2[1], bcz = p1[2] - p2[2];
        const double dcx = p3[0] - p2[0], dcy = p3[1] - p2[1], dcz = p3[2] - p2[2];

        const double n1x = dcy * acz - dcz * acy;
        const double n1y = dcz * acx - dcx * acz;
        const double n1z = dcx * acy - dcy * acx;

        const double n2x = bcy * dcz - bcz * dcy;
        const double n2y = bcz * dcx - bcx * dcz;
        const double n2z = bcx * dcy - bcy * dcx;

        const double l1_sq = n1x * n1x + n1y * n1y + n1z * n1z;
        const double l2_sq = n2x * n2x + n2y * n2y + n2z * n2z;
        const double dc_sq = dcx * dcx + dcy * dcy + dcz * dcz;
        if (l1_sq > 1e-18 && l2_sq > 1e-18 && dc_sq > 1e-18) {
            const double l1 = std::sqrt(l1_sq);
            const double l2 = std::sqrt(l2_sq);
            const double inv_l1 = 1.0 / l1;
            const double inv_l2 = 1.0 / l2;
            const double bx = n1x * inv_l1 + n2x * inv_l2;
            const double by = n1y * inv_l1 + n2y * inv_l2;
            const double bz = n1z * inv_l1 + n2z * inv_l2;
            const double b_sq = bx * bx + by * by + bz * bz;
            if (b_sq > 1e-16) {
                const double scale = (q.rest_curvature * l1 * l2) / (dc_sq * std::sqrt(b_sq));
                cx += bx * scale;
                cy += by * scale;
                cz += bz * scale;
            }
        }
    }

    const double alpha = q.base_alpha * compliance_scale;
    const double alpha_tilde = alpha * inv_sdt2;
    const double gamma = (alpha_tilde > 0.0 && bend_zeta > 0.0)
                             ? (2.0 * bend_zeta * std::sqrt(alpha_tilde / q.w_quad_sum))
                             : 0.0;
    const double denom = (1.0 + gamma) * q.w_quad_sum + alpha_tilde;
    if (!(denom > 1e-18)) {
        return;
    }

    double vbx = 0.0, vby = 0.0, vbz = 0.0;
    if (gamma > 0.0) {
        const double* o0 = &x_old_sub[std::size_t(q.p[0]) * 3u];
        const double* o1 = &x_old_sub[std::size_t(q.p[1]) * 3u];
        const double* o2 = &x_old_sub[std::size_t(q.p[2]) * 3u];
        const double* o3 = &x_old_sub[std::size_t(q.p[3]) * 3u];
        vbx = q.w_cot[0] * (p0[0] - o0[0]) + q.w_cot[1] * (p1[0] - o1[0]) +
              q.w_cot[2] * (p2[0] - o2[0]) + q.w_cot[3] * (p3[0] - o3[0]);
        vby = q.w_cot[0] * (p0[1] - o0[1]) + q.w_cot[1] * (p1[1] - o1[1]) +
              q.w_cot[2] * (p2[1] - o2[1]) + q.w_cot[3] * (p3[1] - o3[1]);
        vbz = q.w_cot[0] * (p0[2] - o0[2]) + q.w_cot[1] * (p1[2] - o1[2]) +
              q.w_cot[2] * (p2[2] - o2[2]) + q.w_cot[3] * (p3[2] - o3[2]);
    }

    const double inv_denom = -1.0 / denom;
    const double dlx = (cx + gamma * vbx) * inv_denom;
    const double dly = (cy + gamma * vby) * inv_denom;
    const double dlz = (cz + gamma * vbz) * inv_denom;

    double* pts[4] = {p0, p1, p2, p3};
    for (int k = 0; k < 4; ++k) {
        if (q.inv_m[k] > 0.0) {
            const double s = q.inv_m[k] * q.w_cot[k];
            pts[k][0] += s * dlx;
            pts[k][1] += s * dly;
            pts[k][2] += s * dlz;
        }
    }
}

/// Pre-transforms all `LocalRange` reference vertices & unit normals into character-local FP64
/// ONCE per frame (instead of `2 * xpbd_substeps` times!), enabling exact substep interpolation
/// synchronized with pinned vertices and skeleton capsules on 30/60 FPS multi-substep frames!
void PrepareXpbdLocalRangesForFrame(XpbdInstanceState& st, u8* ctx, bool reinit) noexcept {
    if (st.local_ranges.empty()) {
        return;
    }
    u8* const* bufs = *reinterpret_cast<u8* const* const*>(ctx + 0x30);
    if (!bufs) {
        for (XpbdLocalRangeSet& lr : st.local_ranges) {
            lr.cur_valid = false;
        }
        return;
    }

    for (XpbdLocalRangeSet& lr : st.local_ranges) {
        lr.cur_valid = false;
        lr.has_normals_cur = false;
        const u8* raw_buf = bufs[lr.buffer_idx];
        if (!raw_buf) {
            continue;
        }
        const std::int32_t shadow_idx = *reinterpret_cast<const std::int32_t*>(raw_buf + 0x100);
        const u8* ref_buf = bufs[shadow_idx];
        if (!ref_buf) {
            continue;
        }
        const u8* vtx_base = *reinterpret_cast<const u8* const*>(ref_buf + 0x10);
        const std::size_t vtx_stride = *reinterpret_cast<const u8*>(ref_buf + 0x1c);
        const u8* nrm_base = *reinterpret_cast<const u8* const*>(ref_buf + 0x38);
        const std::size_t nrm_stride = *reinterpret_cast<const u8*>(ref_buf + 0x44);
        if (!vtx_base) {
            continue;
        }

        const bool has_normals = lr.use_normal_range && (nrm_base != nullptr);
        lr.has_normals_cur = has_normals;

        double ref_m[12]{};
        LoadTransformToFp64(reinterpret_cast<const float*>(ref_buf + 0x80), ref_m);
        ref_m[9] -= st.anchor_w[0];
        ref_m[10] -= st.anchor_w[1];
        ref_m[11] -= st.anchor_w[2];

        const std::size_t n_e = lr.entries.size();
        for (std::size_t i = 0; i < n_e; ++i) {
            const XpbdLocalRangeEntry& e = lr.entries[i];
            if (st.pin_mask[e.p_idx] != 0u) {
                continue;
            }
            const std::size_t i3 = i * 3u;
            float lv[3]{};
            std::memcpy(lv, vtx_base + std::size_t(e.ref_vtx_idx) * vtx_stride, 12);
            TransformLocalPointFp64(ref_m, lv, &lr.cur_ref_p[i3]);
            if (has_normals) {
                float ln[3]{};
                std::memcpy(ln, nrm_base + std::size_t(e.ref_vtx_idx) * nrm_stride, 12);
                double wn[3];
                RotateLocalDirFp64(ref_m, ln, wn);
                const double wn_len2 = wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2];
                if (wn_len2 > 1e-14) {
                    const double inv_wn = 1.0 / std::sqrt(wn_len2);
                    lr.cur_wn[i3 + 0u] = wn[0] * inv_wn;
                    lr.cur_wn[i3 + 1u] = wn[1] * inv_wn;
                    lr.cur_wn[i3 + 2u] = wn[2] * inv_wn;
                } else {
                    lr.cur_wn[i3 + 0u] = 0.0;
                    lr.cur_wn[i3 + 1u] = 0.0;
                    lr.cur_wn[i3 + 2u] = 0.0;
                }
            }
        }
        if (reinit || !lr.prev_valid) {
            lr.prev_ref_p = lr.cur_ref_p;
            if (has_normals) {
                lr.prev_wn = lr.cur_wn;
            }
            lr.prev_valid = true;
        }
        lr.cur_valid = true;
    }
}

/// Solves `LocalRange` (`0x2553210` NormalRange + `0x6fb350` SphereRange) from pre-transformed
/// character-local FP64 targets interpolated synchronously to `frac_cur`:
///   - When `include_outer_envelope == true` (pre-XPBD): applies continuous-time relaxation on soft
///     outer `maxDist` / `maxNormalDist` AND hard `1.0` on hard cages (`stiffness >= 0.999`) and
///     inner `minNormalDist`, with driver-velocity-aware inelastic clamping.
///   - When `include_outer_envelope == false` (post-collider anti-clip guard): enforces ONLY the
///     hard `minNormalDist` skin floor (and `stiffness >= 0.999` hard torso cages).
void SolveXpbdLocalRangesFp64(XpbdInstanceState& st, double frac_cur, int xpbd_substeps,
                              double sdt, bool include_outer_envelope,
                              double* io_max_skin_pen_m = nullptr,
                              std::uint64_t* io_pen_gt20_verts = nullptr) noexcept {
    if (st.local_ranges.empty()) {
        return;
    }

    const double step_ratio = std::clamp(sdt / std::max(1e-4, st.ps4_sdt), 1.0 / 300.0, 1.5);
    const bool single_sub = (xpbd_substeps <= 1);
    const double omt = 1.0 - frac_cur;
    const double inv_sub = 1.0 / static_cast<double>(std::max(1, xpbd_substeps));

    for (const XpbdLocalRangeSet& lr : st.local_ranges) {
        if (!lr.cur_valid) {
            continue;
        }
        if (lr.is_feedback_buf) {
            // Feedback `LocalRange` (Cleric Beast / Laurence GPU render-output vertex buffer):
            // 1. Never run in `4g` after `StretchLink` (`!include_outer_envelope`), otherwise
            //    `stiffness == 1.0` overrides `StretchLink` and creates an eternal ceiling lock.
            // 2. Skip the first 2 steady frames after spawn/wake (`steady_frames < 2`) until
            //    `hclOutputConvertOperator` has overwritten the stale unskinned FLVER bind pose.
            if (!include_outer_envelope || st.steady_frames < 2u) {
                continue;
            }
        }
        const bool has_normals = lr.has_normals_cur;
        const double s_clamped = std::clamp(double(lr.stiffness), 0.0, 1.0);
        const bool is_hard_cage = (s_clamped >= 0.999) && !lr.is_feedback_buf;
        const bool enforce_outer = include_outer_envelope || is_hard_cage;
        if (!enforce_outer && !has_normals) {
            continue;
        }

        const double outer_gain =
            lr.is_feedback_buf
                ? std::clamp(step_ratio * s_clamped, 0.05, 1.0)
                : (is_hard_cage ? 1.0 : (-std::expm1(step_ratio * std::log1p(-s_clamped))));

        const std::size_t n_e = lr.entries.size();
        for (std::size_t i = 0; i < n_e; ++i) {
            const XpbdLocalRangeEntry& e = lr.entries[i];
            if (st.pin_mask[e.p_idx] != 0u) {
                continue;
            }
            const std::size_t i3 = i * 3u;
            const double* cur_rp = &lr.cur_ref_p[i3];
            const double* prev_rp = &lr.prev_ref_p[i3];
            double ref_p[3];
            if (single_sub) {
                ref_p[0] = cur_rp[0];
                ref_p[1] = cur_rp[1];
                ref_p[2] = cur_rp[2];
            } else {
                ref_p[0] = omt * prev_rp[0] + frac_cur * cur_rp[0];
                ref_p[1] = omt * prev_rp[1] + frac_cur * cur_rp[1];
                ref_p[2] = omt * prev_rp[2] + frac_cur * cur_rp[2];
            }
            const double ref_step[3] = {
                (cur_rp[0] - prev_rp[0]) * inv_sub,
                (cur_rp[1] - prev_rp[1]) * inv_sub,
                (cur_rp[2] - prev_rp[2]) * inv_sub,
            };

            double* p = &st.x_loc[std::size_t(e.p_idx) * 3u];
            double* p_old = &st.x_old_sub[std::size_t(e.p_idx) * 3u];
            const double pre_p[3] = {p[0], p[1], p[2]};

            if (!has_normals) {
                const double dx = p[0] - ref_p[0];
                const double dy = p[1] - ref_p[1];
                const double dz = p[2] - ref_p[2];
                const double d2 = dx * dx + dy * dy + dz * dz;
                const double max_d = double(e.max_dist);
                if (d2 > max_d * max_d) {
                    if (d2 > 1e-16) {
                        const double d = std::sqrt(d2);
                        const double corr = (max_d - d) * outer_gain;
                        const double inv_d = 1.0 / d;
                        p[0] += corr * dx * inv_d;
                        p[1] += corr * dy * inv_d;
                        p[2] += corr * dz * inv_d;
                    } else if (max_d == 0.0) {
                        p[0] = ref_p[0];
                        p[1] = ref_p[1];
                        p[2] = ref_p[2];
                    }
                }
            } else {
                double wn[3];
                if (single_sub) {
                    wn[0] = lr.cur_wn[i3 + 0u];
                    wn[1] = lr.cur_wn[i3 + 1u];
                    wn[2] = lr.cur_wn[i3 + 2u];
                } else {
                    wn[0] = omt * lr.prev_wn[i3 + 0u] + frac_cur * lr.cur_wn[i3 + 0u];
                    wn[1] = omt * lr.prev_wn[i3 + 1u] + frac_cur * lr.cur_wn[i3 + 1u];
                    wn[2] = omt * lr.prev_wn[i3 + 2u] + frac_cur * lr.cur_wn[i3 + 2u];
                    const double wnl2 = wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2];
                    if (wnl2 > 1e-14) {
                        const double inv_wnl = 1.0 / std::sqrt(wnl2);
                        wn[0] *= inv_wnl;
                        wn[1] *= inv_wnl;
                        wn[2] *= inv_wnl;
                    }
                }
                if (wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2] <= 1e-14) {
                    continue;
                }

                if (enforce_outer && lr.shape_mode == 0u) {
                    const double dx = p[0] - ref_p[0];
                    const double dy = p[1] - ref_p[1];
                    const double dz = p[2] - ref_p[2];
                    const double d2 = dx * dx + dy * dy + dz * dz;
                    const double max_d = double(e.max_dist);
                    if (d2 > max_d * max_d) {
                        if (d2 > 1e-16) {
                            const double d = std::sqrt(d2);
                            const double corr = (max_d - d) * outer_gain;
                            const double inv_d = 1.0 / d;
                            p[0] += corr * dx * inv_d;
                            p[1] += corr * dy * inv_d;
                            p[2] += corr * dz * inv_d;
                        } else if (max_d == 0.0) {
                            p[0] = ref_p[0];
                            p[1] = ref_p[1];
                            p[2] = ref_p[2];
                        }
                    }
                } else if (enforce_outer && lr.shape_mode == 1u) {
                    // Exact `0x255339d` cylinder mode: clamp tangential offset perpendicular to `wn`:
                    const double dx = p[0] - ref_p[0];
                    const double dy = p[1] - ref_p[1];
                    const double dz = p[2] - ref_p[2];
                    const double proj = dx * wn[0] + dy * wn[1] + dz * wn[2];
                    const double tx = dx - proj * wn[0];
                    const double ty = dy - proj * wn[1];
                    const double tz = dz - proj * wn[2];
                    const double t2 = tx * tx + ty * ty + tz * tz;
                    const double max_d = double(e.max_dist);
                    if (t2 > max_d * max_d && t2 > 1e-16) {
                        const double t_len = std::sqrt(t2);
                        const double corr = (max_d - t_len) * outer_gain;
                        const double inv_t = 1.0 / t_len;
                        p[0] += corr * tx * inv_t;
                        p[1] += corr * ty * inv_t;
                        p[2] += corr * tz * inv_t;
                    }
                }

                // Exact normal-distance check (`dot(p - ref_p, wn)`):
                const double n_dist = (p[0] - ref_p[0]) * wn[0] + (p[1] - ref_p[1]) * wn[1] +
                                      (p[2] - ref_p[2]) * wn[2];
                const double min_nd = double(e.min_normal_dist);
                const double max_nd = double(e.max_normal_dist);

                if (n_dist < min_nd) {
                    // HARD anti-clip floor against character body mesh (`minNormalDist`):
                    const double push = min_nd - n_dist;
                    if (io_max_skin_pen_m != nullptr && push > *io_max_skin_pen_m) {
                        *io_max_skin_pen_m = push;
                    }
                    if (io_pen_gt20_verts != nullptr && push > 0.020) {
                        ++(*io_pen_gt20_verts);
                    }
                    p[0] += wn[0] * push;
                    p[1] += wn[1] * push;
                    p[2] += wn[2] * push;
                    const double drv =
                        std::max(0.0, ref_step[0] * wn[0] + ref_step[1] * wn[1] + ref_step[2] * wn[2]);
                    ClampXpbdInelasticPushFp64(pre_p, p, p_old, p_old, drv);
                    continue;
                }
                if (enforce_outer && lr.shape_mode <= 1u && n_dist > max_nd) {
                    const double pull = (max_nd - n_dist) * outer_gain;
                    p[0] += wn[0] * pull;
                    p[1] += wn[1] * pull;
                    p[2] += wn[2] * pull;
                }
            }

            const double cdx = p[0] - pre_p[0];
            const double cdy = p[1] - pre_p[1];
            const double cdz = p[2] - pre_p[2];
            const double cd2 = cdx * cdx + cdy * cdy + cdz * cdz;
            if (cd2 > 1e-16) {
                const double inv_cd = 1.0 / std::sqrt(cd2);
                const double drv = std::max(
                    0.0, (ref_step[0] * cdx + ref_step[1] * cdy + ref_step[2] * cdz) * inv_cd);
                ClampXpbdInelasticPushFp64(pre_p, p, p_old, p_old, drv);
            }
        }
    }
}

/// Computes physically-based thin-plate aerodynamic drag & perpendicular airfoil lift across the
/// cloth triangle mesh (`sim_data + 0x58`), normalized by true heavy wool/leather areal density
/// (`2.40 kg/m^2`) rather than Havok's arbitrary vertex masses:
///   - O(1) idle early-out when `max_free_speed2 < 0.04` (`< 0.20 m/s`: 0.00 ms CPU when standing!)
///   - Zero artificial `+Y` levitation (`a_scoop_y` removed) and zero gravity-ratio boost
///   - Implicit-safe velocity clamp so normal drag never overshoots or reverses `v_world`.
bool ApplyTriangleAerodynamicsFp64(const u8* sim_data, XpbdInstanceState& st, double aero_scale,
                                   double sdt) noexcept {
    if (!(aero_scale > 1e-4) || !(st.max_free_speed2 > XpbdConfig::kIdleAeroSpeed2)) {
        return false;
    }
    const std::int32_t n_indices = *reinterpret_cast<const std::int32_t*>(sim_data + 0x60);
    const std::uint16_t* tri_idx = *reinterpret_cast<const std::uint16_t* const*>(sim_data + 0x58);
    if (!tri_idx || n_indices < 3) {
        return false;
    }
    const std::int32_t n_tris = n_indices / 3;

    std::fill(st.aero_dv_accum.begin(), st.aero_dv_accum.end(), 0.0);

    for (std::int32_t t = 0; t < n_tris; ++t) {
        const std::uint16_t i0 = tri_idx[std::size_t(t) * 3u + 0u];
        const std::uint16_t i1 = tri_idx[std::size_t(t) * 3u + 1u];
        const std::uint16_t i2 = tri_idx[std::size_t(t) * 3u + 2u];
        if (i0 >= st.n_part || i1 >= st.n_part || i2 >= st.n_part) {
            continue;
        }

        const double* v0 = &st.v_world[std::size_t(i0) * 3u];
        const double* v1 = &st.v_world[std::size_t(i1) * 3u];
        const double* v2 = &st.v_world[std::size_t(i2) * 3u];

        const double rv[3] = {
            -(v0[0] + v1[0] + v2[0]) * (1.0 / 3.0),
            -(v0[1] + v1[1] + v2[1]) * (1.0 / 3.0),
            -(v0[2] + v1[2] + v2[2]) * (1.0 / 3.0),
        };
        if (rv[0] * rv[0] + rv[1] * rv[1] + rv[2] * rv[2] <= 0.04) {
            continue;
        }

        const double* p0 = &st.x_loc[std::size_t(i0) * 3u];
        const double* p1 = &st.x_loc[std::size_t(i1) * 3u];
        const double* p2 = &st.x_loc[std::size_t(i2) * 3u];

        const double e1x = p1[0] - p0[0], e1y = p1[1] - p0[1], e1z = p1[2] - p0[2];
        const double e2x = p2[0] - p0[0], e2y = p2[1] - p0[1], e2z = p2[2] - p0[2];

        const double cx = e1y * e2z - e1z * e2y;
        const double cy = e1z * e2x - e1x * e2z;
        const double cz = e1x * e2y - e1y * e2x;
        const double cross_len2 = cx * cx + cy * cy + cz * cz;
        if (!(cross_len2 > 1e-12)) {
            continue;
        }
        const double cross_len = std::sqrt(cross_len2);
        const double inv_cl = 1.0 / cross_len;
        const double area_third = (0.5 * cross_len) * (1.0 / 3.0);
        const double n[3] = {cx * inv_cl, cy * inv_cl, cz * inv_cl};

        double acc[3];
        ComputeXpbdThinPlateAeroAccelFp64(n, rv, aero_scale, acc);

        const double w_dvx = acc[0] * sdt * area_third;
        const double w_dvy = acc[1] * sdt * area_third;
        const double w_dvz = acc[2] * sdt * area_third;

        const std::uint16_t vids[3] = {i0, i1, i2};
        for (std::uint16_t vid : vids) {
            if (st.pin_mask[vid] == 0u) {
                const std::size_t idx3 = std::size_t(vid) * 3u;
                st.aero_dv_accum[idx3 + 0u] += w_dvx;
                st.aero_dv_accum[idx3 + 1u] += w_dvy;
                st.aero_dv_accum[idx3 + 2u] += w_dvz;
            }
        }
    }

    for (std::int32_t i = 0; i < st.n_part; ++i) {
        if (st.pin_mask[std::size_t(i)] != 0u || !(st.inv_mass[std::size_t(i)] > 0.0)) {
            continue;
        }
        const std::size_t i3 = std::size_t(i) * 3u;
        double dvx = st.aero_dv_accum[i3 + 0u];
        double dvy = st.aero_dv_accum[i3 + 1u];
        double dvz = st.aero_dv_accum[i3 + 2u];
        if (dvx == 0.0 && dvy == 0.0 && dvz == 0.0) {
            continue;
        }
        const double inv_va = 1.0 / std::max(st.vtx_area[std::size_t(i)], 1e-4);
        dvx *= inv_va;
        dvy *= inv_va;
        dvz *= inv_va;

        // Implicit-safe stability cap: aerodynamic delta-v can never overshoot >45% of current
        // particle speed in a single substep (eliminates explicit quadratic-drag reversals).
        const double vx = st.v_world[i3 + 0u];
        const double vy = st.v_world[i3 + 1u];
        const double vz = st.v_world[i3 + 2u];
        const double v_spd = std::sqrt(vx * vx + vy * vy + vz * vz);
        const double max_dv = std::min(0.45 * v_spd, std::max(0.25, 24.0 * sdt));
        const double dv2 = dvx * dvx + dvy * dvy + dvz * dvz;
        if (dv2 > max_dv * max_dv && dv2 > 1e-16) {
            const double s = max_dv / std::sqrt(dv2);
            dvx *= s;
            dvy *= s;
            dvz *= s;
        }
        st.v_world[i3 + 0u] = vx + dvx;
        st.v_world[i3 + 1u] = vy + dvy;
        st.v_world[i3 + 2u] = vz + dvz;
    }
    return true;
}

/// High-speed midpoint (`t = 0.5`) swept anti-tunneling guard in local FP64 coordinates:
/// Catches fast limb/cape pass-through (`d_end >= r_tot && d_mid < r_tot`) during quicksteps,
/// rolls, and sprints BEFORE local-space Havok `collideParticles` (`0x0774260`) resolves
/// multi-capsule pinch contact planes (`col[0x80] != 0`) and Coulomb friction.
/// Returns true if at least one collider crossed the motion threshold and was tested.
bool SweptAntiTunnelGuardXpbdFp64(XpbdInstanceState& st, const u8* sim_data, double frac_prev,
                                  double frac_cur, double max_free_step2) noexcept {
    if (st.col_snaps.empty()) {
        return false;
    }
    const std::uint32_t* per_part_masks = *reinterpret_cast<const std::uint32_t* const*>(sim_data + 0xf8);
    const std::int32_t static_col_count = *reinterpret_cast<const std::int32_t*>(sim_data + 0xb0);
    bool any_collider_tested = false;

    auto lerp_mat = [](const double a[12], const double b[12], double t, double out[12]) noexcept {
        const double omt = 1.0 - t;
        for (int k = 0; k < 12; ++k) {
            out[k] = omt * a[k] + t * b[k];
        }
    };

    for (std::size_t ci = 0; ci < st.col_snaps.size(); ++ci) {
        const XpbdColliderSnapshot& cs = st.col_snaps[ci];
        if (!cs.valid || !cs.analytic_supported || !cs.shape) {
            continue;
        }
        const double d_frac = frac_cur - frac_prev;
        const double col_tx = (cs.m_cur[9] - cs.m_prev[9]) * d_frac;
        const double col_ty = (cs.m_cur[10] - cs.m_prev[10]) * d_frac;
        const double col_tz = (cs.m_cur[11] - cs.m_prev[11]) * d_frac;
        const double col_step2 = col_tx * col_tx + col_ty * col_ty + col_tz * col_tz;
        // Check worst-case relative step (including rotation margin for fast limbs):
        if (max_free_step2 + col_step2 < XpbdConfig::kSweptCcdStep2 &&
            std::fabs(cs.m_cur[0] - cs.m_prev[0]) + std::fabs(cs.m_cur[4] - cs.m_prev[4]) +
                std::fabs(cs.m_cur[8] - cs.m_prev[8]) < 0.04) {
            continue;
        }
        any_collider_tested = true;

        const bool is_dyn = (static_cast<std::int32_t>(ci) >= static_col_count);
        const std::uint32_t col_bit =
            (ci < 30u) ? (1u << static_cast<std::uint32_t>(ci)) : 0x40000000u;

        double m0[12], m1[12];
        lerp_mat(cs.m_prev, cs.m_cur, frac_prev, m0);
        lerp_mat(cs.m_prev, cs.m_cur, frac_cur, m1);
        m0[9] -= st.anchor_w[0];
        m0[10] -= st.anchor_w[1];
        m0[11] -= st.anchor_w[2];
        m1[9] -= st.anchor_w[0];
        m1[10] -= st.anchor_w[1];
        m1[11] -= st.anchor_w[2];

        if (cs.shape_type == 0u) {
            const float* lc = reinterpret_cast<const float*>(cs.shape + 0x10);
            const double s_rad = static_cast<double>(*reinterpret_cast<const float*>(cs.shape + 0x1c));
            double c0[3], c1[3];
            TransformLocalPointFp64(m0, lc, c0);
            TransformLocalPointFp64(m1, lc, c1);
            const double c_step[3] = {c1[0] - c0[0], c1[1] - c0[1], c1[2] - c0[2]};
            const double mid_c[3] = {0.5 * (c0[0] + c1[0]), 0.5 * (c0[1] + c1[1]),
                                     0.5 * (c0[2] + c1[2])};

            for (std::int32_t pi = 0; pi < st.n_part; ++pi) {
                if (st.pin_mask[std::size_t(pi)] != 0u) {
                    continue;
                }
                if (!is_dyn && per_part_masks != nullptr && (per_part_masks[pi] & col_bit) == 0u) {
                    continue;
                }
                double* p = &st.x_loc[std::size_t(pi) * 3u];
                double* p_old = &st.x_old_sub[std::size_t(pi) * 3u];
                const double step2 = (p[0] - p_old[0]) * (p[0] - p_old[0]) +
                                     (p[1] - p_old[1]) * (p[1] - p_old[1]) +
                                     (p[2] - p_old[2]) * (p[2] - p_old[2]);
                if (step2 + col_step2 < 1.44e-4) {
                    continue;
                }
                const double r_tot = s_rad + st.radius[std::size_t(pi)];
                const double dx = p[0] - c1[0], dy = p[1] - c1[1], dz = p[2] - c1[2];
                const double d2 = dx * dx + dy * dy + dz * dz;
                if (d2 < r_tot * r_tot) {
                    continue; // Already inside at t=1 -> `0x0774260` handles exact contact & pinch!
                }
                const double mdx = 0.5 * (p_old[0] + p[0]) - mid_c[0];
                const double mdy = 0.5 * (p_old[1] + p[1]) - mid_c[1];
                const double mdz = 0.5 * (p_old[2] + p[2]) - mid_c[2];
                const double md2 = mdx * mdx + mdy * mdy + mdz * mdz;
                if (md2 < r_tot * r_tot && md2 > 1e-16) {
                    const double inv_md = 1.0 / std::sqrt(md2);
                    const double nx = mdx * inv_md, ny = mdy * inv_md, nz = mdz * inv_md;
                    const double n_proj = dx * nx + dy * ny + dz * nz;
                    if (n_proj < r_tot) {
                        const double pre_p[3] = {p[0], p[1], p[2]};
                        const double push = r_tot - n_proj;
                        p[0] += nx * push;
                        p[1] += ny * push;
                        p[2] += nz * push;
                        const double drv =
                            std::max(0.0, c_step[0] * nx + c_step[1] * ny + c_step[2] * nz);
                        ClampXpbdInelasticPushFp64(pre_p, p, p_old, p_old, drv);
                    }
                }
            }
        } else if (cs.shape_type == 2u || cs.shape_type == 3u) {
            const float* la = reinterpret_cast<const float*>(cs.shape + 0x10);
            const float* lb = reinterpret_cast<const float*>(cs.shape + 0x20);
            const double r_small =
                (cs.shape_type == 2u)
                    ? static_cast<double>(*reinterpret_cast<const float*>(cs.shape + 0x40))
                    : static_cast<double>(*reinterpret_cast<const float*>(cs.shape + 0x80));
            const double r_big =
                (cs.shape_type == 2u)
                    ? r_small
                    : static_cast<double>(*reinterpret_cast<const float*>(cs.shape + 0x84));

            double a0[3], b0[3], a1[3], b1[3];
            TransformLocalPointFp64(m0, la, a0);
            TransformLocalPointFp64(m0, lb, b0);
            TransformLocalPointFp64(m1, la, a1);
            TransformLocalPointFp64(m1, lb, b1);

            const double abx = b1[0] - a1[0], aby = b1[1] - a1[1], abz = b1[2] - a1[2];
            const double ab_len2 = abx * abx + aby * aby + abz * abz;
            const double inv_ab2 = (ab_len2 > 1e-14) ? (1.0 / ab_len2) : 0.0;

            const double mab_a[3] = {0.5 * (a0[0] + a1[0]), 0.5 * (a0[1] + a1[1]),
                                     0.5 * (a0[2] + a1[2])};
            const double mab_b[3] = {0.5 * (b0[0] + b1[0]), 0.5 * (b0[1] + b1[1]),
                                     0.5 * (b0[2] + b1[2])};
            const double m_dx = mab_b[0] - mab_a[0], m_dy = mab_b[1] - mab_a[1],
                         m_dz = mab_b[2] - mab_a[2];
            const double m_len2 = m_dx * m_dx + m_dy * m_dy + m_dz * m_dz;
            const double inv_m2 = (m_len2 > 1e-14) ? (1.0 / m_len2) : 0.0;

            const double end_step2 = std::max(
                (a1[0] - a0[0]) * (a1[0] - a0[0]) + (a1[1] - a0[1]) * (a1[1] - a0[1]) +
                    (a1[2] - a0[2]) * (a1[2] - a0[2]),
                (b1[0] - b0[0]) * (b1[0] - b0[0]) + (b1[1] - b0[1]) * (b1[1] - b0[1]) +
                    (b1[2] - b0[2]) * (b1[2] - b0[2]));
            if (max_free_step2 + end_step2 < 1.44e-4) {
                continue;
            }

            const double max_r_pad = std::max(r_small, r_big) + 0.06;
            const double bmin_x = std::min({a0[0], b0[0], a1[0], b1[0]}) - max_r_pad;
            const double bmin_y = std::min({a0[1], b0[1], a1[1], b1[1]}) - max_r_pad;
            const double bmin_z = std::min({a0[2], b0[2], a1[2], b1[2]}) - max_r_pad;
            const double bmax_x = std::max({a0[0], b0[0], a1[0], b1[0]}) + max_r_pad;
            const double bmax_y = std::max({a0[1], b0[1], a1[1], b1[1]}) + max_r_pad;
            const double bmax_z = std::max({a0[2], b0[2], a1[2], b1[2]}) + max_r_pad;

            for (std::int32_t pi = 0; pi < st.n_part; ++pi) {
                if (st.pin_mask[std::size_t(pi)] != 0u) {
                    continue;
                }
                if (!is_dyn && per_part_masks != nullptr && (per_part_masks[pi] & col_bit) == 0u) {
                    continue;
                }
                double* p = &st.x_loc[std::size_t(pi) * 3u];
                if (p[0] < bmin_x || p[0] > bmax_x || p[1] < bmin_y || p[1] > bmax_y ||
                    p[2] < bmin_z || p[2] > bmax_z) {
                    continue;
                }
                double* p_old = &st.x_old_sub[std::size_t(pi) * 3u];
                const double step2 = (p[0] - p_old[0]) * (p[0] - p_old[0]) +
                                     (p[1] - p_old[1]) * (p[1] - p_old[1]) +
                                     (p[2] - p_old[2]) * (p[2] - p_old[2]);
                if (step2 + end_step2 < 1.44e-4) {
                    continue;
                }
                const double p_rad = st.radius[std::size_t(pi)];

                double s_seg = std::clamp(
                    ((p[0] - a1[0]) * abx + (p[1] - a1[1]) * aby + (p[2] - a1[2]) * abz) * inv_ab2,
                    0.0, 1.0);
                if (cs.shape_type == 3u && ab_len2 > 1e-10) {
                    const double dr = r_big - r_small;
                    const double qx = p[0] - (a1[0] + s_seg * abx);
                    const double qy = p[1] - (a1[1] + s_seg * aby);
                    const double qz = p[2] - (a1[2] + s_seg * abz);
                    const double q_perp = std::sqrt(qx * qx + qy * qy + qz * qz);
                    const double cone_denom =
                        std::sqrt(std::max(1e-14, ab_len2 * std::max(1e-10, ab_len2 - dr * dr)));
                    s_seg = std::clamp(s_seg + (q_perp * dr) / cone_denom, 0.0, 1.0);
                }

                const double c_end[3] = {a1[0] + s_seg * abx, a1[1] + s_seg * aby,
                                         a1[2] + s_seg * abz};
                const double r_tot = (1.0 - s_seg) * r_small + s_seg * r_big + p_rad;
                const double dx = p[0] - c_end[0], dy = p[1] - c_end[1], dz = p[2] - c_end[2];
                const double d2 = dx * dx + dy * dy + dz * dz;
                if (d2 < r_tot * r_tot) {
                    continue; // Handled by `0x0774260` with full multi-capsule pinch plane blending!
                }

                const double mp[3] = {0.5 * (p_old[0] + p[0]), 0.5 * (p_old[1] + p[1]),
                                      0.5 * (p_old[2] + p[2])};
                const double ms = std::clamp(
                    ((mp[0] - mab_a[0]) * m_dx + (mp[1] - mab_a[1]) * m_dy +
                     (mp[2] - mab_a[2]) * m_dz) *
                        inv_m2,
                    0.0, 1.0);
                const double mc[3] = {mab_a[0] + ms * m_dx, mab_a[1] + ms * m_dy,
                                      mab_a[2] + ms * m_dz};
                const double mr = (1.0 - ms) * r_small + ms * r_big + p_rad;
                const double mdx = mp[0] - mc[0], mdy = mp[1] - mc[1], mdz = mp[2] - mc[2];
                const double md2 = mdx * mdx + mdy * mdy + mdz * mdz;
                if (md2 < mr * mr && md2 > 1e-16) {
                    const double inv_md = 1.0 / std::sqrt(md2);
                    const double nx = mdx * inv_md, ny = mdy * inv_md, nz = mdz * inv_md;
                    const double end_proj = dx * nx + dy * ny + dz * nz;
                    if (end_proj < r_tot) {
                        const double pre_p[3] = {p[0], p[1], p[2]};
                        const double push = r_tot - end_proj;
                        p[0] += nx * push;
                        p[1] += ny * push;
                        p[2] += nz * push;
                        const double c_start[3] = {
                            (1.0 - s_seg) * a0[0] + s_seg * b0[0],
                            (1.0 - s_seg) * a0[1] + s_seg * b0[1],
                            (1.0 - s_seg) * a0[2] + s_seg * b0[2],
                        };
                        const double drv = std::max(0.0, (c_end[0] - c_start[0]) * nx +
                                                             (c_end[1] - c_start[1]) * ny +
                                                             (c_end[2] - c_start[2]) * nz);
                        ClampXpbdInelasticPushFp64(pre_p, p, p_old, p_old, drv);
                    }
                }
            }
        }
    }
    return any_collider_tested;
}

/// Phase 1: Refresh non-MoveParticles pins, compute character-local FP64 anchor, handle
/// reinit/teleport/LOD-wake resets (snapping stale free particles onto live `LocalRange`
/// reference poses so culled/spawning NPCs never rip across meters on Frame 1!), shift local
/// state (`x_loc`, `LocalRange::prev_ref_p`), and pre-transform `LocalRange` targets once/frame.
void SyncXpbdAnchorAndStateLocked(XpbdInstanceState& st, u8* ctx, float* cur_pos_f,
                                  std::int32_t n_part, float dt, bool stale_gap,
                                  bool& out_teleported, bool& out_did_reinit) noexcept {
    for (std::int32_t i = 0; i < n_part; ++i) {
        if (st.pin_mask[std::size_t(i)] != 0u && (st.pin_mask[std::size_t(i)] & 4u) == 0u) {
            st.pin_world_cur[std::size_t(i) * 3u + 0u] = cur_pos_f[i * 4 + 0];
            st.pin_world_cur[std::size_t(i) * 3u + 1u] = cur_pos_f[i * 4 + 1];
            st.pin_world_cur[std::size_t(i) * 3u + 2u] = cur_pos_f[i * 4 + 2];
        }
    }

    double new_anchor_w[3]{};
    ComputeAnchorWorldFp64(st, cur_pos_f, new_anchor_w);

    const double adx = new_anchor_w[0] - st.anchor_w[0];
    const double ady = new_anchor_w[1] - st.anchor_w[1];
    const double adz = new_anchor_w[2] - st.anchor_w[2];
    const bool teleported = (adx * adx + ady * ady + adz * adz) > XpbdConfig::kTeleportDist2;

    const bool hard_reset = !st.initialized || teleported || stale_gap;
    const bool did_reinit = hard_reset || st.mode_resumed;
    if (did_reinit) {
        st.anchor_w[0] = new_anchor_w[0];
        st.anchor_w[1] = new_anchor_w[1];
        st.anchor_w[2] = new_anchor_w[2];
        for (std::int32_t i = 0; i < n_part; ++i) {
            const std::size_t i3 = std::size_t(i) * 3u;
            const double wx = (st.pin_mask[std::size_t(i)] != 0u)
                                  ? st.pin_world_cur[i3 + 0u]
                                  : static_cast<double>(cur_pos_f[i * 4 + 0]);
            const double wy = (st.pin_mask[std::size_t(i)] != 0u)
                                  ? st.pin_world_cur[i3 + 1u]
                                  : static_cast<double>(cur_pos_f[i * 4 + 1]);
            const double wz = (st.pin_mask[std::size_t(i)] != 0u)
                                  ? st.pin_world_cur[i3 + 2u]
                                  : static_cast<double>(cur_pos_f[i * 4 + 2]);
            st.x_loc[i3 + 0u] = wx - st.anchor_w[0];
            st.x_loc[i3 + 1u] = wy - st.anchor_w[1];
            st.x_loc[i3 + 2u] = wz - st.anchor_w[2];
            st.v_world[i3 + 0u] = 0.0;
            st.v_world[i3 + 1u] = 0.0;
            st.v_world[i3 + 2u] = 0.0;
        }
        st.pin_world_prev = st.pin_world_cur;
        st.smooth_dt = static_cast<double>(dt);
        st.active_substeps = 0;
        st.max_free_speed2 = 0.0;
        st.ref_xform_valid = false;
        for (XpbdLocalRangeSet& lr : st.local_ranges) {
            lr.prev_valid = false;
        }
        st.initialized = true;
        st.mode_resumed = false;
        st.steady_frames = 0;
    } else {
        if (st.steady_frames < 0xffffu) {
            ++st.steady_frames;
        }
        for (std::int32_t i = 0; i < n_part; ++i) {
            const std::size_t i3 = std::size_t(i) * 3u;
            st.x_loc[i3 + 0u] -= adx;
            st.x_loc[i3 + 1u] -= ady;
            st.x_loc[i3 + 2u] -= adz;
        }
        for (XpbdLocalRangeSet& lr : st.local_ranges) {
            if (!lr.prev_valid) {
                continue;
            }
            const std::size_t n_e = lr.entries.size();
            for (std::size_t i = 0; i < n_e; ++i) {
                const std::size_t i3 = i * 3u;
                lr.prev_ref_p[i3 + 0u] -= adx;
                lr.prev_ref_p[i3 + 1u] -= ady;
                lr.prev_ref_p[i3 + 2u] -= adz;
            }
        }
        st.anchor_w[0] = new_anchor_w[0];
        st.anchor_w[1] = new_anchor_w[1];
        st.anchor_w[2] = new_anchor_w[2];
    }

    PrepareXpbdLocalRangesForFrame(st, ctx, did_reinit);

    // When a cloth spawns, teleports, or wakes from >150 ms LOD culling (`hard_reset == true`),
    // Havok's free-particle `cur_pos_f` sits at the old culled spot (causing `wake = 522-677%`
    // transients when vertices lag 0.25-0.45 m behind). Reset all `LocalRange` free vertices
    // directly onto the live skinned reference pose (`lr.cur_ref_p`) matching Havok's own reset.
    // On live A/B `mode_resumed` (`!hard_reset`), keep the live pose with a `<= 0.45 m` sanity snap.
    if (did_reinit) {
        for (const XpbdLocalRangeSet& lr : st.local_ranges) {
            if (!lr.cur_valid || lr.is_feedback_buf) {
                continue;
            }
            const bool has_normals = lr.has_normals_cur;
            const std::size_t n_e = lr.entries.size();
            for (std::size_t i = 0; i < n_e; ++i) {
                const XpbdLocalRangeEntry& e = lr.entries[i];
                if (st.pin_mask[e.p_idx] != 0u) {
                    continue;
                }
                const std::size_t p3 = std::size_t(e.p_idx) * 3u;
                const std::size_t i3 = i * 3u;
                const double* rp = &lr.cur_ref_p[i3];
                bool need_snap = hard_reset;
                if (!need_snap) {
                    const double dx = st.x_loc[p3 + 0u] - rp[0];
                    const double dy = st.x_loc[p3 + 1u] - rp[1];
                    const double dz = st.x_loc[p3 + 2u] - rp[2];
                    const double snap_r = std::clamp(double(e.max_dist) + 0.10, 0.25, 0.45);
                    need_snap = (dx * dx + dy * dy + dz * dz > snap_r * snap_r);
                    if (!need_snap && has_normals) {
                        const double* wn = &lr.cur_wn[i3];
                        const double n_dist = dx * wn[0] + dy * wn[1] + dz * wn[2];
                        if (n_dist < double(e.min_normal_dist) - 0.15) {
                            need_snap = true;
                        }
                    }
                }
                if (need_snap) {
                    st.x_loc[p3 + 0u] = rp[0];
                    st.x_loc[p3 + 1u] = rp[1];
                    st.x_loc[p3 + 2u] = rp[2];
                }
            }
        }
    }

    out_teleported = teleported;
    out_did_reinit = did_reinit;
}

/// Phase 2: Update skeleton collidables, record FP64 `(m_prev, m_cur)` snapshots for swept CCD,
/// and populate local-space `sim->m_activeCollidables` (`+0x1b8/+0x1bc/+0x1c0`).
std::int32_t UpdateXpbdCollidersForFrameLocked(XpbdInstanceState& st, u8* sim, u8* sim_data,
                                               u8* ctx, float dt, bool reset_col_vel,
                                               std::int32_t& out_n_inst_col,
                                               bool& out_has_landscape) noexcept {
    const std::int32_t n_inst_col = *reinterpret_cast<const std::int32_t*>(sim + 0xd8);
    const std::int32_t n_world_col = *reinterpret_cast<const std::int32_t*>(sim + 0xe8);
    out_n_inst_col = n_inst_col;

    const u8* cfg2 = ResolveFn<GetActiveCfgFn>(0x0748c50ULL)(sim);
    bool has_landscape = false;
    if (cfg2[0x1d] != 0u) {
        const u8* tri_src = *reinterpret_cast<const u8* const*>(sim + 0xf8);
        const u8* cvx_src = *reinterpret_cast<const u8* const*>(sim + 0x100);
        const bool any_src =
            (tri_src && *reinterpret_cast<const std::int32_t*>(tri_src + 0x18) != 0) ||
            (cvx_src && *reinterpret_cast<const std::int32_t*>(cvx_src + 0x18) != 0);
        if (any_src && *reinterpret_cast<const std::int32_t*>(sim_data + 0x148) != 0 &&
            *reinterpret_cast<const u8* const*>(sim + 0xf0) != nullptr) {
            has_landscape = true;
        }
    }
    out_has_landscape = has_landscape;

    const std::int32_t base_col_count = n_inst_col + n_world_col;
    const std::int32_t total_col_count = base_col_count + (has_landscape ? 1 : 0);
    if (static_cast<std::int32_t>(st.col_snaps.size()) < total_col_count) {
        st.col_snaps.resize(static_cast<std::size_t>(total_col_count));
    }
    st.has_non_analytic_colliders = false;

    if (*reinterpret_cast<const std::int32_t*>(sim_data + 0x80) >= 0 && n_inst_col > 0) {
        MonitorPushTimer(0x47b31baULL);
        const std::int32_t col_tset_idx = *reinterpret_cast<const std::int32_t*>(sim_data + 0x80);
        const u8* col_tset = (*reinterpret_cast<const u8* const* const*>(ctx + 0x40))[col_tset_idx];
        using SetColTransformFn = void(PS4_SYSV_ABI*)(u8*, const float*, const float*, int, float);

        for (std::int32_t c = 0; c < n_inst_col; ++c) {
            u8* col = (*reinterpret_cast<u8* const* const*>(sim + 0xd0))[c];
            const std::int32_t b_idx =
                (*reinterpret_cast<const std::int32_t* const*>(sim_data + 0x88))[c];
            const float* off_f = reinterpret_cast<const float*>(
                *reinterpret_cast<const u8* const*>(sim_data + 0x98) + std::size_t(c) * 0x40u);
            const float* bone_f = reinterpret_cast<const float*>(
                *reinterpret_cast<const u8* const*>(col_tset + 0x10) + (std::size_t(b_idx) << 6));

            double o[12], b[12], wm[12];
            LoadTransformToFp64(off_f, o);
            LoadTransformToFp64(bone_f, b);
            for (int col_i = 0; col_i < 3; ++col_i) {
                const double ox = o[col_i * 3 + 0], oy = o[col_i * 3 + 1], oz = o[col_i * 3 + 2];
                wm[col_i * 3 + 0] = b[0] * ox + b[3] * oy + b[6] * oz;
                wm[col_i * 3 + 1] = b[1] * ox + b[4] * oy + b[7] * oz;
                wm[col_i * 3 + 2] = b[2] * ox + b[5] * oy + b[8] * oz;
            }
            wm[9] = b[9] + b[0] * o[9] + b[3] * o[10] + b[6] * o[11];
            wm[10] = b[10] + b[1] * o[9] + b[4] * o[10] + b[7] * o[11];
            wm[11] = b[11] + b[2] * o[9] + b[5] * o[10] + b[8] * o[11];

            XpbdColliderSnapshot& snap = st.col_snaps[std::size_t(c)];
            const bool first_or_jump = (!snap.valid || reset_col_vel);
            if (first_or_jump) {
                std::memcpy(snap.m_prev, wm, sizeof(wm));
            } else {
                std::memcpy(snap.m_prev, snap.m_cur, sizeof(wm));
            }
            std::memcpy(snap.m_cur, wm, sizeof(wm));
            snap.lin_vel[0] = (snap.m_cur[9] - snap.m_prev[9]) / double(dt);
            snap.lin_vel[1] = (snap.m_cur[10] - snap.m_prev[10]) / double(dt);
            snap.lin_vel[2] = (snap.m_cur[11] - snap.m_prev[11]) / double(dt);
            snap.shape = *reinterpret_cast<const u8* const*>(col + 0x88);
            snap.shape_type = snap.shape ? *reinterpret_cast<const std::uint32_t*>(snap.shape + 0x0c)
                                         : 0xffffffffu;
            snap.analytic_supported = (snap.shape_type <= 3u);
            if (!snap.analytic_supported && snap.shape != nullptr) {
                st.has_non_analytic_colliders = true;
            }
            snap.valid = true;

            alignas(16) float world_f32[16] = {
                float(wm[0]), float(wm[1]), float(wm[2]), 0.0f,
                float(wm[3]), float(wm[4]), float(wm[5]), 0.0f,
                float(wm[6]), float(wm[7]), float(wm[8]), 0.0f,
                float(wm[9]), float(wm[10]), float(wm[11]), 1.0f,
            };
            ResolveFn<SetColTransformFn>(0x0767cf0ULL)(
                col, world_f32, reinterpret_cast<const float*>(col + 0x20), 0, dt);
            if (first_or_jump) {
                _mm_store_ps(reinterpret_cast<float*>(col + 0x60), _mm_setzero_ps());
                _mm_store_ps(reinterpret_cast<float*>(col + 0x70), _mm_setzero_ps());
                _mm_store_ps(reinterpret_cast<float*>(col + 0x20), _mm_load_ps(world_f32 + 0));
                _mm_store_ps(reinterpret_cast<float*>(col + 0x30), _mm_load_ps(world_f32 + 4));
                _mm_store_ps(reinterpret_cast<float*>(col + 0x40), _mm_load_ps(world_f32 + 8));
                _mm_store_ps(reinterpret_cast<float*>(col + 0x50), _mm_load_ps(world_f32 + 12));
            } else {
                float* lin_vel_f = reinterpret_cast<float*>(col + 0x60);
                lin_vel_f[0] = static_cast<float>(snap.lin_vel[0]);
                lin_vel_f[1] = static_cast<float>(snap.lin_vel[1]);
                lin_vel_f[2] = static_cast<float>(snap.lin_vel[2]);
                lin_vel_f[3] = 0.0f;
            }
        }
        MonitorPushTimer(0x47b317fULL);
    }

    if (*reinterpret_cast<const std::int32_t*>(sim + 0x1bc) < total_col_count) {
        u8* old_buf = *reinterpret_cast<u8* const*>(sim + 0x1c0);
        u8* temp_alloc = GetHkTempAllocator();
        ResolveFn<void(PS4_SYSV_ABI*)(u8*, void*)>(0x0429a90ULL)(temp_alloc, old_buf);
        u8* new_buf = ResolveFn<u8*(PS4_SYSV_ABI*)(u8*, int)>(0x0429a40ULL)(
            GetHkTempAllocator(), total_col_count * 0x90);
        *reinterpret_cast<u8**>(sim + 0x1c0) = new_buf;
        *reinterpret_cast<std::int32_t*>(sim + 0x1bc) = total_col_count;
    }
    *reinterpret_cast<std::int32_t*>(sim + 0x1b8) = total_col_count;

    for (std::int32_t i = 0; i < total_col_count; ++i) {
        u8* dst = *reinterpret_cast<u8* const*>(sim + 0x1c0) + std::size_t(i) * 0x90u;
        const u8* src = nullptr;
        if (i < n_inst_col) {
            src = (*reinterpret_cast<const u8* const* const*>(sim + 0xd0))[i];
        } else if (i < base_col_count) {
            src = (*reinterpret_cast<const u8* const* const*>(sim + 0xe0))[i - n_inst_col];
        } else {
            src = *reinterpret_cast<const u8* const*>(sim + 0xf0);
        }
        std::memcpy(dst, src, 0x90);
        float* p_col = reinterpret_cast<float*>(dst + 0x50);
        if (i >= n_inst_col) {
            XpbdColliderSnapshot& snap = st.col_snaps[std::size_t(i)];
            LoadTransformToFp64(reinterpret_cast<const float*>(src + 0x20), snap.m_prev);
            const float* lv = reinterpret_cast<const float*>(src + 0x60);
            std::memcpy(snap.m_cur, snap.m_prev, sizeof(snap.m_prev));
            snap.m_cur[9] += double(lv[0]) * double(dt);
            snap.m_cur[10] += double(lv[1]) * double(dt);
            snap.m_cur[11] += double(lv[2]) * double(dt);
            snap.shape = *reinterpret_cast<const u8* const*>(src + 0x88);
            snap.shape_type = snap.shape ? *reinterpret_cast<const std::uint32_t*>(snap.shape + 0x0c)
                                         : 0xffffffffu;
            snap.analytic_supported = (snap.shape_type <= 3u);
            if (!snap.analytic_supported && snap.shape != nullptr) {
                st.has_non_analytic_colliders = true;
            }
            snap.valid = true;
        }
        p_col[0] = static_cast<float>(static_cast<double>(p_col[0]) - st.anchor_w[0]);
        p_col[1] = static_cast<float>(static_cast<double>(p_col[1]) - st.anchor_w[1]);
        p_col[2] = static_cast<float>(static_cast<double>(p_col[2]) - st.anchor_w[2]);
    }
    return total_col_count;
}

/// Substep Phase 4a: Advance local `m_activeCollidables` (`col + 0x20..0x5f` linear + quaternion).
void AdvanceXpbdCollidersSubstep(u8* sim, std::int32_t total_col_count, float substep_dt) noexcept {
    if (total_col_count <= 0) {
        return;
    }
    using MatToQuatFn = void(PS4_SYSV_ABI*)(__m128*, const void*);
    using QuatToMatFn = void(PS4_SYSV_ABI*)(void*, const __m128*);
    const __m128 sdt_vec = _mm_set1_ps(substep_dt);
    const __m128 half_sdt_vec = _mm_set1_ps(0.5f * substep_dt);
    u8* const cols_base = *reinterpret_cast<u8* const*>(sim + 0x1c0);

    for (std::int32_t k = 0; k < total_col_count; ++k) {
        u8* col = cols_base + std::size_t(k) * 0x90u;
        const __m128 lin_v = _mm_load_ps(reinterpret_cast<const float*>(col + 0x60));
        const __m128 old_t = _mm_load_ps(reinterpret_cast<const float*>(col + 0x50));
        _mm_store_ps(reinterpret_cast<float*>(col + 0x50),
                     _mm_add_ps(_mm_mul_ps(sdt_vec, lin_v), old_t));

        const __m128 half_w =
            _mm_mul_ps(half_sdt_vec, _mm_load_ps(reinterpret_cast<const float*>(col + 0x70)));
        const float x = _mm_cvtss_f32(_mm_dp_ps(half_w, half_w, 0x7f));
        if (x > 1e-12f) {
            alignas(16) __m128 q_cur{};
            ResolveFn<MatToQuatFn>(0x0449900ULL)(&q_cur, col + 0x20);
            constexpr float kC0 = std::bit_cast<float>(0x3ecf817au);
            constexpr float kC1 = std::bit_cast<float>(0xbeaac436u);
            constexpr float kC2 = std::bit_cast<float>(0xbe05a965u);
            constexpr float kC3 = std::bit_cast<float>(0xbc93704cu);
            const float t = x * kC0;
            const float t2 = t * t;
            const float w_comp = ((x * kC1 + 1.0f) + t2 * kC2) + (x * kC3) * t2;
            const __m128 dq = _mm_insert_ps(half_w, _mm_set_ss(w_comp), 0x30);

            const __m128 q1 = q_cur;
            const __m128 dq_w = _mm_shuffle_ps(dq, dq, 0xff);
            const __m128 q1_w = _mm_shuffle_ps(q1, q1, 0xff);
            __m128 cross = _mm_sub_ps(_mm_mul_ps(_mm_shuffle_ps(q1, q1, 0xc9), dq),
                                      _mm_mul_ps(q1, _mm_shuffle_ps(dq, dq, 0xc9)));
            cross = _mm_shuffle_ps(cross, cross, 0xc9);
            const __m128 xyz =
                _mm_add_ps(_mm_mul_ps(q1_w, dq), _mm_add_ps(_mm_mul_ps(q1, dq_w), cross));
            const __m128 prod = _mm_mul_ps(q1, dq);
            const __m128 w_new =
                _mm_sub_ps(_mm_shuffle_ps(prod, prod, 0xff), _mm_dp_ps(dq, q1, 0x7f));
            alignas(16) __m128 q_next = NormalizeQuatNR(_mm_blend_ps(xyz, w_new, 0x08));
            ResolveFn<QuatToMatFn>(0x0429b00ULL)(col + 0x20, &q_next);
        }
    }
}

/// Substep Phase 4e: Solve `LocalRange`, `StandardLink`/`BendLink`/`CompressibleLink`, `BendStiffness`,
/// and unilateral `StretchLink` tethers with unconditional inelastic recoil clamping.
void SolveXpbdConstraintsSubstep(XpbdInstanceState& st, double frac_cur, int xpbd_substeps,
                                 double sdt_d, double inv_sdt2, double bend_comp_scale,
                                 double weave_comp_scale, double zeta_scale, double bend_zeta) noexcept {
    SolveXpbdLocalRangesFp64(st, frac_cur, xpbd_substeps, sdt_d,
                             /*include_outer_envelope=*/true, nullptr);

    const std::size_t n_dc = st.dist_constraints.size();
    const std::size_t n_bq = st.bend_quads.size();
    const std::size_t n_tc = st.tether_constraints.size();
    const int constraint_passes =
        ComputeXpbdConstraintPassCount(st.is_strap_or_proxy, n_dc, n_bq, n_tc);

    for (int pass = 0; pass < constraint_passes; ++pass) {
        for (std::size_t j = 0; j < n_dc; ++j) {
            const XpbdDistConstraint& dc = st.dist_constraints[j];
            const bool uni_max = (dc.flags & 1u) != 0u;
            const bool uni_min = (dc.flags & 2u) != 0u;
            const double dc_scale = uni_min ? bend_comp_scale : weave_comp_scale;
            SolveXpbdDistanceLinkSinglePassFp64(
                &st.x_loc[std::size_t(dc.p_a) * 3u], &st.x_loc[std::size_t(dc.p_b) * 3u],
                &st.x_old_sub[std::size_t(dc.p_a) * 3u], &st.x_old_sub[std::size_t(dc.p_b) * 3u],
                dc.w_a, dc.w_b, dc.target_len, dc.base_alpha * dc_scale,
                std::min(1.0, dc.rayleigh_zeta * zeta_scale), inv_sdt2, uni_max, uni_min);
        }

        for (std::size_t j = 0; j < n_bq; ++j) {
            SolveXpbdBendQuadSinglePassFp64(st.bend_quads[j], st.x_loc, st.x_old_sub,
                                            bend_comp_scale, bend_zeta, inv_sdt2);
        }
    }

    // 1-hop LRA `StretchLink` tethers always resolve in a single pass with unconditional clamping:
    for (std::size_t j = 0; j < n_tc; ++j) {
        const XpbdDistConstraint& tc = st.tether_constraints[j];
        double* const xa = &st.x_loc[std::size_t(tc.p_a) * 3u];
        double* const xb = &st.x_loc[std::size_t(tc.p_b) * 3u];
        const double* const oa = &st.x_old_sub[std::size_t(tc.p_a) * 3u];
        double* const ob = &st.x_old_sub[std::size_t(tc.p_b) * 3u];
        const double pre_b[3] = {xb[0], xb[1], xb[2]};
        SolveXpbdDistanceLinkSinglePassFp64(
            xa, xb, oa, ob, tc.w_a, tc.w_b, tc.target_len, tc.base_alpha,
            std::min(1.0, tc.rayleigh_zeta * zeta_scale), inv_sdt2, true, false);
        const double cdx = xb[0] - pre_b[0];
        const double cdy = xb[1] - pre_b[1];
        const double cdz = xb[2] - pre_b[2];
        const double cd2 = cdx * cdx + cdy * cdy + cdz * cdz;
        if (cd2 > 1e-24) {
            const double inv_cd = 1.0 / std::sqrt(cd2);
            const double anchor_step = std::max(
                0.0, ((xa[0] - oa[0]) * cdx + (xa[1] - oa[1]) * cdy + (xa[2] - oa[2]) * cdz) *
                         inv_cd);
            ClampXpbdInelasticPushFp64(pre_b, xb, ob, ob, anchor_step);
        }
    }
}

/// Substep Phase 4f: Swept FP64 anti-tunneling guard + local-space Havok `collideParticles`
/// (`0x0774260`) + per-collider AABB/bitmask inelastic normal velocity clamp.
void ResolveXpbdCollisionsSubstep(XpbdInstanceState& st, u8* op, u8* ctx, u8* sim, u8* sim_data,
                                  float* cur_pos_f, float* prev_pos_f, u8* pinch_planes_buf,
                                  std::int32_t n_part, std::int32_t total_col_count,
                                  bool has_landscape, float substep_dt, double sdt_d,
                                  double frac_prev, double frac_cur, double max_free_step2,
                                  const std::uint32_t* per_part_masks,
                                  std::int32_t static_col_count, bool& out_ccd_ran) noexcept {
    using ConstraintApplyFn = void(PS4_SYSV_ABI*)(u8*, u8*, u8*, int, int, float);
    using CollideParticlesFn = void(PS4_SYSV_ABI*)(const u8*, u8*, u8*, float);
    using PinchReleaseFn = void(PS4_SYSV_ABI*)(const u8*, u8*, u8*);
    using UpdateTransitionFn = void(PS4_SYSV_ABI*)(u8*, float);

    out_ccd_ran = SweptAntiTunnelGuardXpbdFp64(st, sim_data, frac_prev, frac_cur, max_free_step2);

    if (!(total_col_count > 0 || !st.fallback_csets.empty() || has_landscape)) {
        return;
    }

    st.pre_col_loc = st.x_loc;
    for (std::int32_t i = 0; i < n_part; ++i) {
        const std::size_t i3 = std::size_t(i) * 3u;
        cur_pos_f[i * 4 + 0] = static_cast<float>(st.x_loc[i3 + 0u]);
        cur_pos_f[i * 4 + 1] = static_cast<float>(st.x_loc[i3 + 1u]);
        cur_pos_f[i * 4 + 2] = static_cast<float>(st.x_loc[i3 + 2u]);
        cur_pos_f[i * 4 + 3] = 0.0f;
        prev_pos_f[i * 4 + 0] = static_cast<float>(st.x_old_sub[i3 + 0u]);
        prev_pos_f[i * 4 + 1] = static_cast<float>(st.x_old_sub[i3 + 1u]);
        prev_pos_f[i * 4 + 2] = static_cast<float>(st.x_old_sub[i3 + 2u]);
        prev_pos_f[i * 4 + 3] = 0.0f;
    }
    if (has_landscape) {
        ResolveFn<PinchReleaseFn>(0x076dcc0ULL)(op, sim, pinch_planes_buf);
    }
    if (!st.fallback_csets.empty()) {
        const std::uintptr_t vma_volume_apply = ResolveVma(0x076c7e0ULL);
        const float vol_factor =
            static_cast<float>(std::clamp(sdt_d / std::max(1e-4, st.ps4_sdt), 1.0 / 300.0, 1.5));
        for (const XpbdFallbackCset& fb : st.fallback_csets) {
            void* const* vtbl = *reinterpret_cast<void* const* const*>(fb.cset);
            const float factor =
                (reinterpret_cast<std::uintptr_t>(vtbl[0x50 / 8]) == vma_volume_apply)
                    ? vol_factor
                    : 1.0f;
            reinterpret_cast<ConstraintApplyFn>(vtbl[0x50 / 8])(fb.cset, sim, ctx, fb.cset_idx, 0,
                                                                factor);
        }
        // Refresh `pre_col_loc` after fallback constraints (`hclVolumeConstraint`) so smooth
        // volume matching is never misclassified as a zero-velocity collider wall impact.
        for (std::int32_t i = 0; i < n_part; ++i) {
            if (st.pin_mask[std::size_t(i)] != 0u) {
                continue;
            }
            const double fx = static_cast<double>(cur_pos_f[i * 4 + 0]);
            const double fy = static_cast<double>(cur_pos_f[i * 4 + 1]);
            const double fz = static_cast<double>(cur_pos_f[i * 4 + 2]);
            if (std::isfinite(fx) && std::isfinite(fy) && std::isfinite(fz)) {
                const std::size_t i3 = std::size_t(i) * 3u;
                st.pre_col_loc[i3 + 0u] = fx;
                st.pre_col_loc[i3 + 1u] = fy;
                st.pre_col_loc[i3 + 2u] = fz;
            }
        }
    }
    if (total_col_count > 0) {
        ResolveFn<CollideParticlesFn>(0x0774260ULL)(op, ctx, sim, substep_dt);
    }
    const u8* cfg_tr = ResolveFn<GetActiveCfgFn>(0x0748c50ULL)(sim);
    if (cfg_tr[0x1c] != 0u && *reinterpret_cast<const std::int32_t*>(sim_data + 0xd0) > 0) {
        for (std::int32_t b = 0; b < *reinterpret_cast<const std::int32_t*>(sim_data + 0xd0); ++b) {
            const u8* ap_cset = (*reinterpret_cast<const u8* const* const*>(sim_data + 0xc8))[b];
            if (*reinterpret_cast<const std::uint32_t*>(ap_cset + 0x18) == 0x13u) {
                const std::int32_t n_map = *reinterpret_cast<const std::int32_t*>(sim + 0xc8);
                const u8* map_base = *reinterpret_cast<const u8* const*>(sim + 0xc0);
                u8* trans_inst = nullptr;
                for (std::int32_t m = 0; m < n_map; ++m) {
                    const u8* entry = map_base + std::size_t(m) * 0x10u;
                    if (*reinterpret_cast<const std::int32_t*>(entry) == b) {
                        trans_inst = *reinterpret_cast<u8* const*>(entry + 0x08);
                        break;
                    }
                }
                if (trans_inst) {
                    ResolveFn<UpdateTransitionFn>(0x0771c80ULL)(trans_inst, substep_dt);
                }
            }
        }
    }

    u8* const active_cols_base = *reinterpret_cast<u8* const*>(sim + 0x1c0);
    constexpr std::int32_t kStackColCap = 64;
    struct ColBoundVel {
        double bmin[3];
        double bmax[3];
        double lv[3];
        double rot_v;
        std::uint32_t col_bit;
        bool is_dyn;
        bool has_aabb;
    };
    ColBoundVel col_bounds[kStackColCap];
    const std::int32_t cached_col_n =
        (active_cols_base != nullptr) ? std::min(total_col_count, kStackColCap) : 0;
    for (std::int32_t k = 0; k < cached_col_n; ++k) {
        const u8* col_k = active_cols_base + std::size_t(k) * 0x90u;
        const float* lv = reinterpret_cast<const float*>(col_k + 0x60);
        const float* av = reinterpret_cast<const float*>(col_k + 0x70);
        ColBoundVel& cb = col_bounds[k];
        cb.lv[0] = double(lv[0]);
        cb.lv[1] = double(lv[1]);
        cb.lv[2] = double(lv[2]);
        cb.rot_v = XpbdConfig::kColliderRotArm *
                   std::sqrt(double(av[0]) * double(av[0]) + double(av[1]) * double(av[1]) +
                             double(av[2]) * double(av[2]));
        cb.is_dyn = (k >= static_col_count);
        cb.col_bit = (k < 30) ? (1u << static_cast<std::uint32_t>(k)) : 0x40000000u;
        cb.has_aabb = false;

        const XpbdColliderSnapshot& snap = st.col_snaps[std::size_t(k)];
        if (snap.valid && snap.shape != nullptr &&
            (snap.shape_type == 0u || snap.shape_type == 2u || snap.shape_type == 3u)) {
            double lm[12];
            LoadTransformToFp64(reinterpret_cast<const float*>(col_k + 0x20), lm);
            if (snap.shape_type == 0u) {
                const float* lc = reinterpret_cast<const float*>(snap.shape + 0x10);
                const double pad =
                    static_cast<double>(*reinterpret_cast<const float*>(snap.shape + 0x1c)) +
                    XpbdConfig::kColliderAabbPad;
                double c[3];
                TransformLocalPointFp64(lm, lc, c);
                cb.bmin[0] = c[0] - pad;
                cb.bmin[1] = c[1] - pad;
                cb.bmin[2] = c[2] - pad;
                cb.bmax[0] = c[0] + pad;
                cb.bmax[1] = c[1] + pad;
                cb.bmax[2] = c[2] + pad;
                cb.has_aabb = true;
            } else {
                const float* la = reinterpret_cast<const float*>(snap.shape + 0x10);
                const float* lb = reinterpret_cast<const float*>(snap.shape + 0x20);
                const double r0 =
                    (snap.shape_type == 2u)
                        ? static_cast<double>(*reinterpret_cast<const float*>(snap.shape + 0x40))
                        : static_cast<double>(*reinterpret_cast<const float*>(snap.shape + 0x80));
                const double r1 =
                    (snap.shape_type == 2u)
                        ? r0
                        : static_cast<double>(*reinterpret_cast<const float*>(snap.shape + 0x84));
                const double pad = std::max(r0, r1) + XpbdConfig::kColliderAabbPad;
                double a[3], b[3];
                TransformLocalPointFp64(lm, la, a);
                TransformLocalPointFp64(lm, lb, b);
                cb.bmin[0] = std::min(a[0], b[0]) - pad;
                cb.bmin[1] = std::min(a[1], b[1]) - pad;
                cb.bmin[2] = std::min(a[2], b[2]) - pad;
                cb.bmax[0] = std::max(a[0], b[0]) + pad;
                cb.bmax[1] = std::max(a[1], b[1]) + pad;
                cb.bmax[2] = std::max(a[2], b[2]) + pad;
                cb.has_aabb = true;
            }
        }
    }

    for (std::int32_t i = 0; i < n_part; ++i) {
        if (st.pin_mask[std::size_t(i)] != 0u) {
            continue;
        }
        const std::size_t i3 = std::size_t(i) * 3u;
        const double nx = static_cast<double>(cur_pos_f[i * 4 + 0]);
        const double ny = static_cast<double>(cur_pos_f[i * 4 + 1]);
        const double nz = static_cast<double>(cur_pos_f[i * 4 + 2]);
        double px = static_cast<double>(prev_pos_f[i * 4 + 0]);
        double py = static_cast<double>(prev_pos_f[i * 4 + 1]);
        double pz = static_cast<double>(prev_pos_f[i * 4 + 2]);
        if (!(std::isfinite(nx) && std::isfinite(ny) && std::isfinite(nz) && std::isfinite(px) &&
              std::isfinite(py) && std::isfinite(pz))) {
            continue;
        }
        const double* const pre_c = &st.pre_col_loc[i3];
        const double cdx = nx - pre_c[0];
        const double cdy = ny - pre_c[1];
        const double cdz = nz - pre_c[2];
        const double cd2 = cdx * cdx + cdy * cdy + cdz * cdz;
        // Clamp normal recoil on genuine capsule/collider contacts (`cd > 1e-6 m`, well above
        // local-space float32 round-trip noise <= 1.2e-7 m), filtered strictly to overlapping masks:
        if (cd2 > 1e-12) {
            const double inv_cd = 1.0 / std::sqrt(cd2);
            const double ux = cdx * inv_cd;
            const double uy = cdy * inv_cd;
            const double uz = cdz * inv_cd;
            double max_col_spd = 0.0;
            if (active_cols_base != nullptr) {
                const std::uint32_t p_mask =
                    (per_part_masks != nullptr) ? per_part_masks[i] : 0xffffffffu;
                for (std::int32_t k = 0; k < cached_col_n; ++k) {
                    const ColBoundVel& cb = col_bounds[k];
                    if (!cb.is_dyn && (p_mask & cb.col_bit) == 0u) {
                        continue;
                    }
                    if (cb.has_aabb &&
                        (nx < cb.bmin[0] || nx > cb.bmax[0] || ny < cb.bmin[1] ||
                         ny > cb.bmax[1] || nz < cb.bmin[2] || nz > cb.bmax[2])) {
                        continue;
                    }
                    const double dir_lv = cb.lv[0] * ux + cb.lv[1] * uy + cb.lv[2] * uz;
                    max_col_spd = std::max(max_col_spd, dir_lv + cb.rot_v);
                }
                for (std::int32_t k = cached_col_n; k < total_col_count; ++k) {
                    const u8* col_k = active_cols_base + std::size_t(k) * 0x90u;
                    const float* lv = reinterpret_cast<const float*>(col_k + 0x60);
                    const float* av = reinterpret_cast<const float*>(col_k + 0x70);
                    const double dir_lv =
                        double(lv[0]) * ux + double(lv[1]) * uy + double(lv[2]) * uz;
                    const double rot_v = XpbdConfig::kColliderRotArm *
                                         std::sqrt(double(av[0]) * double(av[0]) +
                                                   double(av[1]) * double(av[1]) +
                                                   double(av[2]) * double(av[2]));
                    max_col_spd = std::max(max_col_spd, dir_lv + rot_v);
                }
            }
            const double max_col_step = std::max(0.0, max_col_spd - 0.04) * sdt_d;
            const double post_c[3] = {nx, ny, nz};
            double io_prev[3] = {px, py, pz};
            ClampXpbdInelasticPushFp64(pre_c, post_c, &st.x_old_sub[i3], io_prev, max_col_step);
            px = io_prev[0];
            py = io_prev[1];
            pz = io_prev[2];
        }
        st.x_loc[i3 + 0u] = nx;
        st.x_loc[i3 + 1u] = ny;
        st.x_loc[i3 + 2u] = nz;
        st.x_old_sub[i3 + 0u] = px;
        st.x_old_sub[i3 + 1u] = py;
        st.x_old_sub[i3 + 2u] = pz;
    }
}

/// Phase 5: Swap `LocalRange` caches, update local-space normals, write back world-space
/// `cur_pos`/`prev_pos` and AABBs, and restore world-space collider transforms.
void FinalizeXpbdFrameWriteback(XpbdInstanceState& st, u8* op, u8* sim, u8* sim_data,
                                float* cur_pos_f, float* prev_pos_f, std::int32_t n_part,
                                std::int32_t total_col_count, std::int32_t n_inst_col,
                                float dt) noexcept {
    st.pin_world_prev = st.pin_world_cur;
    for (XpbdLocalRangeSet& lr : st.local_ranges) {
        if (lr.cur_valid) {
            lr.prev_ref_p.swap(lr.cur_ref_p);
            if (lr.has_normals_cur) {
                lr.prev_wn.swap(lr.cur_wn);
            }
            lr.prev_valid = true;
        }
    }

    if (sim_data[0x14c] != 0u) {
        for (std::int32_t i = 0; i < n_part; ++i) {
            const std::size_t i3 = std::size_t(i) * 3u;
            cur_pos_f[i * 4 + 0] = static_cast<float>(st.x_loc[i3 + 0u]);
            cur_pos_f[i * 4 + 1] = static_cast<float>(st.x_loc[i3 + 1u]);
            cur_pos_f[i * 4 + 2] = static_cast<float>(st.x_loc[i3 + 2u]);
            cur_pos_f[i * 4 + 3] = 0.0f;
        }
        ResolveFn<void(PS4_SYSV_ABI*)(const u8*, u8*)>(0x076f040ULL)(op, sim);
    }

    const double dt_d = static_cast<double>(dt);
    for (std::int32_t i = 0; i < n_part; ++i) {
        const std::size_t i3 = std::size_t(i) * 3u;
        const double wx = st.anchor_w[0] + st.x_loc[i3 + 0u];
        const double wy = st.anchor_w[1] + st.x_loc[i3 + 1u];
        const double wz = st.anchor_w[2] + st.x_loc[i3 + 2u];
        cur_pos_f[i * 4 + 0] = static_cast<float>(wx);
        cur_pos_f[i * 4 + 1] = static_cast<float>(wy);
        cur_pos_f[i * 4 + 2] = static_cast<float>(wz);
        cur_pos_f[i * 4 + 3] = 0.0f;

        if (st.pin_mask[std::size_t(i)] != 0u) {
            prev_pos_f[i * 4 + 0] = static_cast<float>(wx);
            prev_pos_f[i * 4 + 1] = static_cast<float>(wy);
            prev_pos_f[i * 4 + 2] = static_cast<float>(wz);
            prev_pos_f[i * 4 + 3] = 0.0f;
        } else {
            prev_pos_f[i * 4 + 0] = static_cast<float>(wx - st.v_world[i3 + 0u] * dt_d);
            prev_pos_f[i * 4 + 1] = static_cast<float>(wy - st.v_world[i3 + 1u] * dt_d);
            prev_pos_f[i * 4 + 2] = static_cast<float>(wz - st.v_world[i3 + 2u] * dt_d);
            prev_pos_f[i * 4 + 3] = 0.0f;
        }
    }

    for (std::int32_t k = 0; k < total_col_count; ++k) {
        u8* col = *reinterpret_cast<u8* const*>(sim + 0x1c0) + std::size_t(k) * 0x90u;
        float* p_col = reinterpret_cast<float*>(col + 0x50);
        p_col[0] = static_cast<float>(static_cast<double>(p_col[0]) + st.anchor_w[0]);
        p_col[1] = static_cast<float>(static_cast<double>(p_col[1]) + st.anchor_w[1]);
        p_col[2] = static_cast<float>(static_cast<double>(p_col[2]) + st.anchor_w[2]);
    }

    if (sim[0x1c8] != 0u) {
        ResolveFn<void(PS4_SYSV_ABI*)(u8*)>(0x0748ab0ULL)(sim);
    } else {
        ResolveFn<void(PS4_SYSV_ABI*)(u8*)>(0x0748a00ULL)(sim);
        const __m128 hi = _mm_set1_ps(std::bit_cast<float>(0x7f7fffeeu));
        const __m128 lo = _mm_set1_ps(std::bit_cast<float>(0xff7fffeeu));
        _mm_store_ps(reinterpret_cast<float*>(sim + 0x70), hi);
        _mm_store_ps(reinterpret_cast<float*>(sim + 0x80), lo);
        _mm_store_ps(reinterpret_cast<float*>(sim + 0x90), hi);
        _mm_store_ps(reinterpret_cast<float*>(sim + 0xa0), lo);
    }

    for (std::int32_t c = 0; c < n_inst_col; ++c) {
        const XpbdColliderSnapshot& snap = st.col_snaps[std::size_t(c)];
        if (!snap.valid) {
            continue;
        }
        u8* dst_col = (*reinterpret_cast<u8* const* const*>(sim + 0xd0))[c];
        _mm_store_ps(
            reinterpret_cast<float*>(dst_col + 0x20),
            _mm_setr_ps(float(snap.m_cur[0]), float(snap.m_cur[1]), float(snap.m_cur[2]), 0.0f));
        _mm_store_ps(
            reinterpret_cast<float*>(dst_col + 0x30),
            _mm_setr_ps(float(snap.m_cur[3]), float(snap.m_cur[4]), float(snap.m_cur[5]), 0.0f));
        _mm_store_ps(
            reinterpret_cast<float*>(dst_col + 0x40),
            _mm_setr_ps(float(snap.m_cur[6]), float(snap.m_cur[7]), float(snap.m_cur[8]), 0.0f));
        _mm_store_ps(
            reinterpret_cast<float*>(dst_col + 0x50),
            _mm_setr_ps(float(snap.m_cur[9]), float(snap.m_cur[10]), float(snap.m_cur[11]), 1.0f));
    }
}

struct XpbdStretchSample {
    std::uint64_t hist[6]{};
    std::uint64_t total_links = 0;
    std::uint64_t over15_links = 0;
    double max_pct = 0.0;
    double rest_m = 0.0;
    bool is_tether = false;
    bool has_pin = false;
};

inline std::uint64_t PackXpbdStretchSample(const XpbdStretchSample& s,
                                           std::int32_t n_part) noexcept {
    const auto st_x1000 = static_cast<std::uint64_t>(std::min(s.max_pct * 1000.0, 4.0e9));
    const auto tether_bit = s.is_tether ? (1ULL << 31u) : 0ULL;
    const auto pin_bit = s.has_pin ? (1ULL << 30u) : 0ULL;
    const auto np_clamped = static_cast<std::uint64_t>(std::clamp(n_part, 0, 16383));
    const auto rest_tenth_mm =
        static_cast<std::uint64_t>(std::clamp(s.rest_m * 10000.0, 0.0, 65535.0));
    return (st_x1000 << 32u) | tether_bit | pin_bit | (np_clamped << 16u) | rest_tenth_mm;
}

/// Evaluates free-cloth tensile stretch (`both-ends-hard` links tagged with `flags & 4u` and
/// micro-seams `< 10 mm` excluded) for both pre-collision (`after 4e`) and post-solve (`after 4g`).
void SampleXpbdFreeStretch(const XpbdInstanceState& st, XpbdStretchSample& out) noexcept {
    out = XpbdStretchSample{};
    double max_ratio = 0.0;
    auto check_list = [&](const std::vector<XpbdDistConstraint>& list, bool is_tether) {
        for (const XpbdDistConstraint& dc : list) {
            if ((dc.flags & 6u) != 0u || !(dc.target_len >= 0.010)) {
                continue; // skip uni_min (2) and both-ends-hard (4)
            }
            const double* pa = &st.x_loc[std::size_t(dc.p_a) * 3u];
            const double* pb = &st.x_loc[std::size_t(dc.p_b) * 3u];
            const double dx = pb[0] - pa[0];
            const double dy = pb[1] - pa[1];
            const double dz = pb[2] - pa[2];
            const double d2 = dx * dx + dy * dy + dz * dz;
            double pct = 0.0;
            if (d2 > dc.target_len * dc.target_len) {
                const double stretch = std::sqrt(d2) / dc.target_len - 1.0;
                pct = stretch * 100.0;
                if (stretch > max_ratio) {
                    max_ratio = stretch;
                    out.rest_m = dc.target_len;
                    out.is_tether = is_tether;
                    out.has_pin =
                        (st.pin_mask[dc.p_a] != 0u || st.pin_mask[dc.p_b] != 0u);
                }
            }
            ++out.total_links;
            if (pct <= 2.0) {
                ++out.hist[0];
            } else if (pct <= 5.0) {
                ++out.hist[1];
            } else if (pct <= 15.0) {
                ++out.hist[2];
            } else if (pct <= 50.0) {
                ++out.hist[3];
                ++out.over15_links;
            } else if (pct <= 100.0) {
                ++out.hist[4];
                ++out.over15_links;
            } else {
                ++out.hist[5];
                ++out.over15_links;
            }
        }
    };
    check_list(st.dist_constraints, false);
    check_list(st.tether_constraints, true);
    out.max_pct = max_ratio * 100.0;
}

/// Samples tensile elongation distribution & peak free-cloth stretch plus TRUE post-solve residual
/// skin penetration AFTER all constraint & `LocalRange` passes have completed.
void SampleXpbdPostSolveQuality(const XpbdInstanceState& st, std::int32_t n_part,
                                XpbdStretchSample& out_stretch, double& out_res_pen_m,
                                std::uint64_t& out_res_pen_gt20) noexcept {
    SampleXpbdFreeStretch(st, out_stretch);

    // Measure TRUE post-solve residual skin penetration across all `LocalRange` sets AFTER `4g`:
    double max_pen = 0.0;
    std::uint64_t gt20 = 0;
    for (const XpbdLocalRangeSet& lr : st.local_ranges) {
        if (!lr.cur_valid || !lr.has_normals_cur) {
            continue;
        }
        const std::size_t n_e = lr.entries.size();
        for (std::size_t i = 0; i < n_e; ++i) {
            const XpbdLocalRangeEntry& e = lr.entries[i];
            if (e.p_idx >= n_part || st.pin_mask[e.p_idx] != 0u) {
                continue;
            }
            const std::size_t i3 = i * 3u;
            const double* wn = &lr.cur_wn[i3];
            if (wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2] <= 1e-14) {
                continue;
            }
            const double* p = &st.x_loc[std::size_t(e.p_idx) * 3u];
            const double* rp = &lr.cur_ref_p[i3];
            const double n_dist = (p[0] - rp[0]) * wn[0] + (p[1] - rp[1]) * wn[1] +
                                  (p[2] - rp[2]) * wn[2];
            const double pen = double(e.min_normal_dist) - n_dist;
            if (pen > 0.0) {
                if (pen > max_pen) {
                    max_pen = pen;
                }
                if (pen > 0.020) {
                    ++gt20;
                }
            }
        }
    }
    out_res_pen_m = max_pen;
    out_res_pen_gt20 = gt20;
}

} // namespace

XpbdTelemetrySnapshot Xpbd_ConsumeTelemetrySnapshot() noexcept {
    XpbdTelemetrySnapshot snap{};
    snap.sim_calls = g_xpbd_telemetry.sim_calls.exchange(0, std::memory_order_relaxed);
    snap.reinit_calls = g_xpbd_telemetry.reinit_calls.exchange(0, std::memory_order_relaxed);
    snap.lod_throttled_calls =
        g_xpbd_telemetry.lod_throttled_calls.exchange(0, std::memory_order_relaxed);
    snap.substeps_total = g_xpbd_telemetry.substeps_total.exchange(0, std::memory_order_relaxed);
    snap.sim_ns_total = g_xpbd_telemetry.sim_ns_total.exchange(0, std::memory_order_relaxed);
    snap.aero_substeps = g_xpbd_telemetry.aero_substeps.exchange(0, std::memory_order_relaxed);
    snap.aero_skipped = g_xpbd_telemetry.aero_skipped.exchange(0, std::memory_order_relaxed);
    snap.ccd_substeps = g_xpbd_telemetry.ccd_substeps.exchange(0, std::memory_order_relaxed);
    snap.ccd_skipped = g_xpbd_telemetry.ccd_skipped.exchange(0, std::memory_order_relaxed);
    for (int b = 0; b < 6; ++b) {
        snap.stretch_hist[b] =
            g_xpbd_telemetry.stretch_hist[b].exchange(0, std::memory_order_relaxed);
    }
    snap.pre4f_links_total =
        g_xpbd_telemetry.pre4f_links_total.exchange(0, std::memory_order_relaxed);
    snap.pre4f_links_over15 =
        g_xpbd_telemetry.pre4f_links_over15.exchange(0, std::memory_order_relaxed);
    snap.pre4f_max_stretch_pct =
        static_cast<double>(
            g_xpbd_telemetry.pre4f_max_stretch_permille.exchange(0, std::memory_order_relaxed)) *
        0.001;
    const std::uint64_t sp =
        g_xpbd_telemetry.free_max_stretch_packed.exchange(0, std::memory_order_relaxed);
    snap.free_max_stretch_pct = static_cast<double>(sp >> 32u) * 0.001;
    snap.worst_stretch_is_tether = ((sp >> 31u) & 1u) != 0u;
    snap.worst_stretch_has_pin = ((sp >> 30u) & 1u) != 0u;
    snap.worst_stretch_npart = static_cast<std::uint32_t>((sp >> 16u) & 0x3fffu);
    snap.worst_stretch_rest_mm = static_cast<double>(sp & 0xffffu) * 0.1;
    const std::uint64_t wp =
        g_xpbd_telemetry.wake_max_stretch_packed.exchange(0, std::memory_order_relaxed);
    snap.wake_max_stretch_pct = static_cast<double>(wp >> 32u) * 0.001;
    snap.wake_stretch_npart = static_cast<std::uint32_t>((wp >> 16u) & 0x3fffu);
    snap.pre4g_pen_mm =
        static_cast<double>(
            g_xpbd_telemetry.pre4g_pen_um.exchange(0, std::memory_order_relaxed)) *
        0.001;
    snap.pre4g_pen_gt20_verts =
        g_xpbd_telemetry.pre4g_pen_gt20_verts.exchange(0, std::memory_order_relaxed);
    snap.post_res_pen_mm =
        static_cast<double>(
            g_xpbd_telemetry.post_res_pen_um.exchange(0, std::memory_order_relaxed)) *
        0.001;
    snap.post_res_pen_gt20_verts =
        g_xpbd_telemetry.post_res_pen_gt20_verts.exchange(0, std::memory_order_relaxed);
    return snap;
}

void Xpbd_SampleHavokBaselineStretch(const u8* op, const u8* sim,
                                     const float* cur_pos_f) noexcept {
    if (!op || !sim || !cur_pos_f || g_cloth_image_base == 0u) {
        return;
    }
    const u8* sim_data = *reinterpret_cast<const u8* const*>(sim + 0x10);
    const std::int32_t n_part = *reinterpret_cast<const std::int32_t*>(sim + 0x20);
    if (!sim_data || n_part <= 0 || n_part > 16384) {
        return;
    }

    // Stack-allocated pin & hard-pin masks for all normal meshes (<= 4096 particles -> 0 heap alloc,
    // 0 PT_TLS!). Identical `both-ends-hard` definition to `CompileXpbdTopologyLocked`.
    constexpr std::int32_t kStackCap = 4096;
    std::uint8_t stack_pin[kStackCap];
    std::uint8_t stack_hard[kStackCap];
    std::vector<std::uint8_t> heap_pin;
    std::vector<std::uint8_t> heap_hard;
    std::uint8_t* pin_mask = stack_pin;
    std::uint8_t* hard_pin = stack_hard;
    if (n_part > kStackCap) {
        heap_pin.assign(static_cast<std::size_t>(n_part), 0u);
        heap_hard.assign(static_cast<std::size_t>(n_part), 0u);
        pin_mask = heap_pin.data();
        hard_pin = heap_hard.data();
    } else {
        std::memset(stack_pin, 0, static_cast<std::size_t>(n_part));
        std::memset(stack_hard, 0, static_cast<std::size_t>(n_part));
    }

    const u8* pdata = *reinterpret_cast<const u8* const*>(sim_data + 0x38);
    if (pdata != nullptr) {
        for (std::int32_t i = 0; i < n_part; ++i) {
            const float inv_m = *reinterpret_cast<const float*>(pdata + (std::size_t(i) << 4) + 4u);
            if (!(inv_m > 1e-8f)) {
                pin_mask[i] = 1u;
                hard_pin[i] = 1u;
            }
        }
    }
    const std::int32_t n_fixed = *reinterpret_cast<const std::int32_t*>(sim_data + 0x50);
    const std::uint16_t* fixed_ids = *reinterpret_cast<const std::uint16_t* const*>(sim_data + 0x48);
    if (fixed_ids != nullptr && n_fixed > 0) {
        for (std::int32_t k = 0; k < n_fixed; ++k) {
            const std::uint16_t pid = fixed_ids[k];
            if (pid < n_part) {
                pin_mask[pid] = 1u;
                hard_pin[pid] = 1u;
            }
        }
    }

    const std::int32_t n_csets = *reinterpret_cast<const std::int32_t*>(sim_data + 0xc0);
    u8* const* csets = *reinterpret_cast<u8* const* const*>(sim_data + 0xb8);
    if (!csets || n_csets <= 0 || n_csets > 64) {
        return;
    }

    std::uint8_t exec_active[64]{};
    const std::int32_t n_execs = *reinterpret_cast<const std::int32_t*>(op + 0x30);
    const std::int32_t* exec_arr = *reinterpret_cast<const std::int32_t* const*>(op + 0x28);
    if (n_execs > 0 && exec_arr != nullptr) {
        for (std::int32_t k = 0; k < n_execs; ++k) {
            const std::int32_t eid = exec_arr[k];
            if (eid >= 0 && eid < n_csets) {
                exec_active[eid] = 1u;
            }
        }
    } else {
        std::memset(exec_active, 1, static_cast<std::size_t>(n_csets));
    }

    const std::uintptr_t vma_local_range = ResolveVma(0x06fb220ULL);
    const std::uintptr_t vma_stretch = ResolveVma(0x071ac50ULL);
    const std::uintptr_t vma_stretch_mx = ResolveVma(0x0720dc0ULL);
    const std::uintptr_t vma_std = ResolveVma(0x07422b0ULL);
    const std::uintptr_t vma_std_mx = ResolveVma(0x07420c0ULL);
    const std::uintptr_t vma_bend_link = ResolveVma(0x07464d0ULL);
    const std::uintptr_t vma_bend_link_mx = ResolveVma(0x072b2d0ULL);
    const std::uintptr_t vma_comp_link = ResolveVma(0x07308c0ULL);

    // Pass 1: mark `LocalRange` hard-pinned vertices (`stiffness >= 0.99 && max_dist < 5 mm`).
    for (std::int32_t ci = 0; ci < n_csets; ++ci) {
        if (exec_active[ci] == 0u || !csets[ci]) {
            continue;
        }
        const u8* cset = csets[ci];
        void* const* vtbl = *reinterpret_cast<void* const* const*>(cset);
        if (!vtbl || reinterpret_cast<std::uintptr_t>(vtbl[0x50 / 8]) != vma_local_range) {
            continue;
        }
        const float stiff = *reinterpret_cast<const float*>(cset + 0x34);
        if (!(stiff >= 0.99f)) {
            continue;
        }
        const std::int32_t cnt = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
        const u8* entries = *reinterpret_cast<const u8* const*>(cset + 0x20);
        if (!entries || cnt <= 0) {
            continue;
        }
        for (std::int32_t i = 0; i < cnt; ++i) {
            const u8* e = entries + std::size_t(i) * 0x10u;
            const std::uint16_t pid = *reinterpret_cast<const std::uint16_t*>(e + 0x00);
            const float max_d = *reinterpret_cast<const float*>(e + 0x04);
            if (pid < n_part && max_d < 0.005f) {
                hard_pin[pid] = 1u;
            }
        }
    }

    // Pass 2: evaluate all tensile free-cloth links identically to `SampleXpbdFreeStretch`.
    XpbdStretchSample sample{};
    double max_ratio = 0.0;
    auto eval_link = [&](std::uint16_t pa, std::uint16_t pb, float rest_f, bool is_tether) noexcept {
        if (pa >= n_part || pb >= n_part || !(rest_f >= 0.010f && rest_f < 20.0f)) {
            return;
        }
        if (is_tether ? (pin_mask[pb] != 0u) : (pin_mask[pa] != 0u && pin_mask[pb] != 0u)) {
            return;
        }
        if (hard_pin[pa] != 0u && hard_pin[pb] != 0u) {
            return;
        }
        const float* a = &cur_pos_f[std::size_t(pa) * 4u];
        const float* b = &cur_pos_f[std::size_t(pb) * 4u];
        const double dx = double(b[0]) - double(a[0]);
        const double dy = double(b[1]) - double(a[1]);
        const double dz = double(b[2]) - double(a[2]);
        const double d2 = dx * dx + dy * dy + dz * dz;
        const double target = double(rest_f);
        double pct = 0.0;
        if (d2 > target * target) {
            const double stretch = std::sqrt(d2) / target - 1.0;
            pct = stretch * 100.0;
            if (stretch > max_ratio) {
                max_ratio = stretch;
                sample.rest_m = target;
                sample.is_tether = is_tether;
                sample.has_pin = (pin_mask[pa] != 0u || pin_mask[pb] != 0u);
            }
        }
        ++sample.total_links;
        if (pct <= 2.0) {
            ++sample.hist[0];
        } else if (pct <= 5.0) {
            ++sample.hist[1];
        } else if (pct <= 15.0) {
            ++sample.hist[2];
        } else if (pct <= 50.0) {
            ++sample.hist[3];
        } else if (pct <= 100.0) {
            ++sample.hist[4];
        } else {
            ++sample.hist[5];
        }
    };

    for (std::int32_t ci = 0; ci < n_csets; ++ci) {
        if (exec_active[ci] == 0u || !csets[ci]) {
            continue;
        }
        const u8* cset = csets[ci];
        void* const* vtbl = *reinterpret_cast<void* const* const*>(cset);
        if (!vtbl) {
            continue;
        }
        const auto fn_addr = reinterpret_cast<std::uintptr_t>(vtbl[0x50 / 8]);
        if (fn_addr == vma_std) {
            const std::int32_t cnt = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* link = *reinterpret_cast<const u8* const*>(cset + 0x20);
            for (std::int32_t i = 0; i < cnt; ++i, link += 0x0cu) {
                eval_link(*reinterpret_cast<const std::uint16_t*>(link + 0x00),
                          *reinterpret_cast<const std::uint16_t*>(link + 0x02),
                          *reinterpret_cast<const float*>(link + 0x04), false);
            }
        } else if (fn_addr == vma_std_mx) {
            const std::int32_t n_b = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* b_ptr = *reinterpret_cast<const u8* const*>(cset + 0x20);
            for (std::int32_t b = 0; b < n_b; ++b, b_ptr += 0x100u) {
                const auto* rests = reinterpret_cast<const float*>(b_ptr + 0x00);
                const auto* s_a = reinterpret_cast<const float*>(b_ptr + 0x40);
                const auto* s_b = reinterpret_cast<const float*>(b_ptr + 0x80);
                const auto* p_a = reinterpret_cast<const std::uint16_t*>(b_ptr + 0xc0);
                const auto* p_b = reinterpret_cast<const std::uint16_t*>(b_ptr + 0xe0);
                for (int lane = 0; lane < 16; ++lane) {
                    if (double(s_a[lane]) - double(s_b[lane]) > 1e-6) {
                        eval_link(p_a[lane], p_b[lane], rests[lane], false);
                    }
                }
            }
            const std::int32_t n_s = *reinterpret_cast<const std::int32_t*>(cset + 0x38);
            const u8* s_ptr = *reinterpret_cast<const u8* const*>(cset + 0x30);
            for (std::int32_t i = 0; i < n_s; ++i, s_ptr += 0x10u) {
                if (double(*reinterpret_cast<const float*>(s_ptr + 0x04)) -
                        double(*reinterpret_cast<const float*>(s_ptr + 0x08)) >
                    1e-6) {
                    eval_link(*reinterpret_cast<const std::uint16_t*>(s_ptr + 0x0c),
                              *reinterpret_cast<const std::uint16_t*>(s_ptr + 0x0e),
                              *reinterpret_cast<const float*>(s_ptr + 0x00), false);
                }
            }
        } else if (fn_addr == vma_stretch) {
            const std::int32_t cnt = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* link = *reinterpret_cast<const u8* const*>(cset + 0x20);
            for (std::int32_t i = 0; i < cnt; ++i, link += 0x0cu) {
                if (*reinterpret_cast<const float*>(link + 0x08) > 1e-6f) {
                    eval_link(*reinterpret_cast<const std::uint16_t*>(link + 0x00),
                              *reinterpret_cast<const std::uint16_t*>(link + 0x02),
                              *reinterpret_cast<const float*>(link + 0x04), true);
                }
            }
        } else if (fn_addr == vma_stretch_mx) {
            const std::int32_t n_b = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* b_ptr = *reinterpret_cast<const u8* const*>(cset + 0x20);
            for (std::int32_t b = 0; b < n_b; ++b, b_ptr += 0xc0u) {
                const auto* rests = reinterpret_cast<const float*>(b_ptr + 0x00);
                const auto* stiffs = reinterpret_cast<const float*>(b_ptr + 0x40);
                const auto* p_a = reinterpret_cast<const std::uint16_t*>(b_ptr + 0x80);
                const auto* p_b = reinterpret_cast<const std::uint16_t*>(b_ptr + 0xa0);
                for (int lane = 0; lane < 16; ++lane) {
                    if (stiffs[lane] > 1e-6f) {
                        eval_link(p_a[lane], p_b[lane], rests[lane], true);
                    }
                }
            }
            const std::int32_t n_s = *reinterpret_cast<const std::int32_t*>(cset + 0x38);
            const u8* s_ptr = *reinterpret_cast<const u8* const*>(cset + 0x30);
            if (s_ptr != nullptr && n_s > 0) {
                for (std::int32_t i = 0; i < n_s; ++i) {
                    const u8* cur_s = s_ptr + std::size_t(i) * 0x10u;
                    const float rest = *reinterpret_cast<const float*>(cur_s + 0x00);
                    const float stiff = *reinterpret_cast<const float*>(cur_s + 0x04);
                    const std::uint32_t pa32 = *reinterpret_cast<const std::uint32_t*>(cur_s + 0x08);
                    const std::uint32_t pb32 = *reinterpret_cast<const std::uint32_t*>(cur_s + 0x0c);
                    if (pa32 >= static_cast<std::uint32_t>(n_part) ||
                        pb32 >= static_cast<std::uint32_t>(n_part) ||
                        !(stiff > 1e-6f && stiff <= 1.05f) || !(rest >= 0.0f && rest < 20.0f)) {
                        break;
                    }
                    eval_link(static_cast<std::uint16_t>(pa32), static_cast<std::uint16_t>(pb32),
                              rest, true);
                }
            }
        } else if (fn_addr == vma_bend_link) {
            const std::int32_t cnt = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* link = *reinterpret_cast<const u8* const*>(cset + 0x20);
            for (std::int32_t i = 0; i < cnt; ++i, link += 0x14u) {
                if (*reinterpret_cast<const float*>(link + 0x10) > 1e-6f) {
                    eval_link(*reinterpret_cast<const std::uint16_t*>(link + 0x00),
                              *reinterpret_cast<const std::uint16_t*>(link + 0x02),
                              *reinterpret_cast<const float*>(link + 0x08), false);
                }
            }
        } else if (fn_addr == vma_bend_link_mx) {
            const std::int32_t n_b = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* b_ptr = *reinterpret_cast<const u8* const*>(cset + 0x20);
            for (std::int32_t b = 0; b < n_b; ++b, b_ptr += 0x1c0u) {
                const auto* s_maxs = reinterpret_cast<const float*>(b_ptr + 0x40);
                const auto* s_stiffs = reinterpret_cast<const float*>(b_ptr + 0x80);
                const auto* p_a = reinterpret_cast<const std::uint16_t*>(b_ptr + 0x180);
                const auto* p_b = reinterpret_cast<const std::uint16_t*>(b_ptr + 0x1a0);
                for (int lane = 0; lane < 16; ++lane) {
                    if (s_stiffs[lane] > 1e-6f) {
                        eval_link(p_a[lane], p_b[lane], s_maxs[lane], false);
                    }
                }
            }
            const std::int32_t n_s = *reinterpret_cast<const std::int32_t*>(cset + 0x38);
            const u8* s_ptr = *reinterpret_cast<const u8* const*>(cset + 0x30);
            for (std::int32_t i = 0; i < n_s; ++i, s_ptr += 0x1cu) {
                if (*reinterpret_cast<const float*>(s_ptr + 0x08) > 1e-6f) {
                    eval_link(*reinterpret_cast<const std::uint16_t*>(s_ptr + 0x18),
                              *reinterpret_cast<const std::uint16_t*>(s_ptr + 0x1a),
                              *reinterpret_cast<const float*>(s_ptr + 0x04), false);
                }
            }
        } else if (fn_addr == vma_comp_link) {
            const std::int32_t cnt = *reinterpret_cast<const std::int32_t*>(cset + 0x28);
            const u8* link = *reinterpret_cast<const u8* const*>(cset + 0x20);
            for (std::int32_t i = 0; i < cnt; ++i, link += 0x10u) {
                if (*reinterpret_cast<const float*>(link + 0x0c) > 1e-6f) {
                    eval_link(*reinterpret_cast<const std::uint16_t*>(link + 0x00),
                              *reinterpret_cast<const std::uint16_t*>(link + 0x02),
                              *reinterpret_cast<const float*>(link + 0x04), false);
                }
            }
        }
    }

    sample.max_pct = max_ratio * 100.0;
    g_xpbd_telemetry.havok_sampled_steps.fetch_add(1u, std::memory_order_relaxed);
    for (int b = 0; b < 6; ++b) {
        if (sample.hist[b] > 0) {
            g_xpbd_telemetry.havok_stretch_hist[b].fetch_add(sample.hist[b],
                                                             std::memory_order_relaxed);
        }
    }
    if (sample.max_pct > 0.0) {
        AtomicFetchMax(g_xpbd_telemetry.havok_max_stretch_packed,
                       PackXpbdStretchSample(sample, n_part));
    }
}

HavokBaselineTelemetrySnapshot Xpbd_ConsumeHavokBaselineSnapshot() noexcept {
    HavokBaselineTelemetrySnapshot snap{};
    snap.sampled_steps =
        g_xpbd_telemetry.havok_sampled_steps.exchange(0, std::memory_order_relaxed);
    for (int b = 0; b < 6; ++b) {
        snap.stretch_hist[b] =
            g_xpbd_telemetry.havok_stretch_hist[b].exchange(0, std::memory_order_relaxed);
    }
    const std::uint64_t sp =
        g_xpbd_telemetry.havok_max_stretch_packed.exchange(0, std::memory_order_relaxed);
    snap.free_max_stretch_pct = static_cast<double>(sp >> 32u) * 0.001;
    snap.worst_stretch_is_tether = ((sp >> 31u) & 1u) != 0u;
    snap.worst_stretch_has_pin = ((sp >> 30u) & 1u) != 0u;
    snap.worst_stretch_npart = static_cast<std::uint32_t>((sp >> 16u) & 0x3fffu);
    snap.worst_stretch_rest_mm = static_cast<double>(sp & 0xffffu) * 0.1;
    return snap;
}

XpbdTuningParams Xpbd_GetTuning() noexcept {
    return XpbdTuningParams{
        .compliance_scale = g_xpbd_compliance_scale.load(std::memory_order_relaxed),
        .aero_lift_scale = g_xpbd_aero_lift_scale.load(std::memory_order_relaxed),
        .damping_scale = g_xpbd_damping_scale.load(std::memory_order_relaxed),
    };
}

void Xpbd_SetTuning(const XpbdTuningParams& params) noexcept {
    g_xpbd_compliance_scale.store(std::clamp(params.compliance_scale, 0.10f, 4.0f),
                                  std::memory_order_relaxed);
    g_xpbd_aero_lift_scale.store(std::clamp(params.aero_lift_scale, 0.0f, 3.0f),
                                 std::memory_order_relaxed);
    g_xpbd_damping_scale.store(std::clamp(params.damping_scale, 0.15f, 3.0f),
                               std::memory_order_relaxed);
}

void Xpbd_ResetTuningDefaults() noexcept {
    constexpr XpbdTuningParams defaults{};
    g_xpbd_compliance_scale.store(defaults.compliance_scale, std::memory_order_relaxed);
    g_xpbd_aero_lift_scale.store(defaults.aero_lift_scale, std::memory_order_relaxed);
    g_xpbd_damping_scale.store(defaults.damping_scale, std::memory_order_relaxed);
}

void Xpbd_RecordMoveParticles(const u8* move_op, u8* sim, const u8* ref_buf) noexcept {
    if (!move_op || !sim || !ref_buf) {
        return;
    }
    const u8* sim_data = *reinterpret_cast<const u8* const*>(sim + 0x10);
    const std::int32_t n_part = *reinterpret_cast<const std::int32_t*>(sim + 0x20);
    const float* cur_pos = *reinterpret_cast<const float* const*>(sim + 0x18);
    if (!sim_data || !cur_pos || n_part <= 0 || n_part > 16384) {
        return;
    }

    auto st = GetOrCreateXpbdState(sim);
    std::lock_guard<std::recursive_mutex> lk(st->instance_mtx);
    EnsureParticlesAllocatedLocked(*st, sim_data, n_part, cur_pos);

    const std::int32_t count = *reinterpret_cast<const std::int32_t*>(move_op + 0x28);
    if (count <= 0) {
        return;
    }

    double ref_m[12]{};
    LoadTransformToFp64(reinterpret_cast<const float*>(ref_buf + 0x80), ref_m);
    const std::uint16_t* pairs = *reinterpret_cast<const std::uint16_t* const*>(move_op + 0x20);
    const u8* vtx_base = *reinterpret_cast<const u8* const*>(ref_buf + 0x10);
    const std::size_t stride = *reinterpret_cast<const u8*>(ref_buf + 0x1c);

    for (std::int32_t i = 0; i < count; ++i) {
        const std::size_t vtx_idx = pairs[std::size_t(i) * 2u + 0u];
        const std::size_t p_idx = pairs[std::size_t(i) * 2u + 1u];
        if (static_cast<std::int32_t>(p_idx) >= n_part) {
            continue;
        }
        float v[4]{};
        std::memcpy(v, vtx_base + vtx_idx * stride, 16);
        TransformLocalPointFp64(ref_m, v, &st->pin_world_cur[p_idx * 3u]);
        st->pin_mask[p_idx] |= 4u;
        st->inv_mass[p_idx] = 0.0;
    }
    st->has_move_pins = true;
}

void Xpbd_OnWorldStepBegin(std::uint64_t world_seq) noexcept {
    g_xpbd_world_seq.store(world_seq, std::memory_order_relaxed);
    const std::int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                    std::chrono::steady_clock::now().time_since_epoch())
                                    .count();
    g_xpbd_frame_now_ns.store(now_ns, std::memory_order_relaxed);
    if ((world_seq & 63u) != 0u) {
        return;
    }
    std::unique_lock<std::shared_mutex> wlk(g_xpbd_map_mtx);
    for (auto it = g_xpbd_states.begin(); it != g_xpbd_states.end();) {
        if (world_seq - it->second->last_world_seq > XpbdConfig::kPruneStaleWorldFrames) {
            it = g_xpbd_states.erase(it);
        } else {
            ++it;
        }
    }
}

bool Xpbd_CopyParticleVelocities(const u8* sim, __m128* out_vel, std::int32_t max_n) noexcept {
    if (!sim || !out_vel || max_n <= 0) {
        return false;
    }
    std::shared_ptr<XpbdInstanceState> st;
    {
        std::shared_lock<std::shared_mutex> rlk(g_xpbd_map_mtx);
        auto it = g_xpbd_states.find(sim);
        if (it == g_xpbd_states.end() || !it->second) {
            return false;
        }
        st = it->second;
    }
    std::lock_guard<std::recursive_mutex> lk(st->instance_mtx);
    if (!st->initialized) {
        return false;
    }
    const std::int32_t n = std::min(max_n, st->n_part);
    for (std::int32_t i = 0; i < n; ++i) {
        const double* v = &st->v_world[std::size_t(i) * 3u];
        out_vel[i] = _mm_setr_ps(static_cast<float>(v[0]), static_cast<float>(v[1]),
                                 static_cast<float>(v[2]), 0.0f);
    }
    return true;
}

void Xpbd_PreStep(u8* op, u8* step_info) noexcept {
    u8* ctx0 = *reinterpret_cast<u8* const*>(step_info + 0x10);
    const std::int32_t sim_idx = *reinterpret_cast<const std::int32_t*>(op + 0x1c);
    u8* sim = (*reinterpret_cast<u8* const* const*>(ctx0 + 0x20))[sim_idx];

    const float slowmo = (*reinterpret_cast<const std::int32_t*>(sim + 0x1cc) == 1)
                             ? 1.0f
                             : *reinterpret_cast<const float*>(sim + 0x1d0);
    const u8* cfg = ResolveFn<GetActiveCfgFn>(0x0748c50ULL)(sim);
    std::int32_t substeps = *reinterpret_cast<const std::int32_t*>(cfg + 0x18);
    if (substeps == 0) {
        substeps = *reinterpret_cast<const std::int32_t*>(op + 0x20);
    }

    const float step_dt = *reinterpret_cast<const float*>(step_info + 0x00);
    const float prev_sdt = *reinterpret_cast<const float*>(sim + 0x108);

    if (prev_sdt == 0.0f && cfg[0x1e] != 0u) {
        const u8* sd = *reinterpret_cast<const u8* const*>(sim + 0x10);
        const std::int32_t tset_idx = *reinterpret_cast<const std::int32_t*>(sd + 0x150);
        const std::int32_t bone_idx = *reinterpret_cast<const std::int32_t*>(sd + 0x154);
        const u8* tset = (*reinterpret_cast<const u8* const* const*>(ctx0 + 0x40))[tset_idx];
        const __m128* src_m = reinterpret_cast<const __m128*>(
            *reinterpret_cast<const u8* const*>(tset + 0x10) + (std::size_t(bone_idx) << 6));
        HkTransform4x4 bone_mat{};
        bone_mat.col[0] = _mm_load_ps(reinterpret_cast<const float*>(src_m + 0));
        bone_mat.col[1] = _mm_load_ps(reinterpret_cast<const float*>(src_m + 1));
        bone_mat.col[2] = _mm_load_ps(reinterpret_cast<const float*>(src_m + 2));
        bone_mat.col[3] = _mm_load_ps(reinterpret_cast<const float*>(src_m + 3));
        using SetQTransformFn = void(PS4_SYSV_ABI*)(void*, const void*);
        ResolveFn<SetQTransformFn>(0x043b8c0ULL)(sim + 0x120, &bone_mat);
    }

    const float new_sdt = step_dt / std::max(slowmo * static_cast<float>(std::max(1, substeps)), 1e-4f);
    *reinterpret_cast<float*>(sim + 0x108) = new_sdt;
    const float damp = *reinterpret_cast<const float*>(cfg + 0x10);
    *reinterpret_cast<float*>(sim + 0x10c) =
        (damp >= 1.0f) ? 0.0f : ((damp <= 0.0f) ? 1.0f : std::pow(1.0f - damp, new_sdt));

    // Rebuild sim->m_activeActions (+0x168/+0x170/+0x174) from all 5 action scopes.
    *reinterpret_cast<std::int32_t*>(sim + 0x170) = 0;
    auto collect_actions = [](u8* sim_inst, u8* const* const* arr_slot,
                              const std::int32_t* cnt_slot) noexcept {
        if (*cnt_slot <= 0) {
            return;
        }
        using IsActiveFn = u8(PS4_SYSV_ABI*)(u8*);
        using ReserveMoreFn = void(PS4_SYSV_ABI*)(void*, void*, int);
        for (std::int32_t b = 0; b < *cnt_slot; ++b) {
            u8* action = (*arr_slot)[b];
            void* const* vtbl = *reinterpret_cast<void* const* const*>(action);
            if (reinterpret_cast<IsActiveFn>(vtbl[0x38 / 8])(action) != 0u) {
                u8* const* cur_src = *arr_slot;
                std::int32_t sz = *reinterpret_cast<const std::int32_t*>(sim_inst + 0x170);
                const std::int32_t cap =
                    *reinterpret_cast<const std::int32_t*>(sim_inst + 0x174) & 0x3fffffff;
                if (sz == cap) {
                    ResolveFn<ReserveMoreFn>(0x0419100ULL)(
                        reinterpret_cast<void*>(ResolveVma(0x54018b0ULL)), sim_inst + 0x168, 8);
                    sz = *reinterpret_cast<const std::int32_t*>(sim_inst + 0x170);
                }
                u8** dst = *reinterpret_cast<u8** const*>(sim_inst + 0x168);
                dst[sz] = cur_src[b];
                ++(*reinterpret_cast<std::int32_t*>(sim_inst + 0x170));
            }
        }
    };

    u8* world = *reinterpret_cast<u8* const*>(step_info + 0x08);
    collect_actions(sim, reinterpret_cast<u8* const* const*>(world + 0x30),
                    reinterpret_cast<const std::int32_t*>(world + 0x38));
    u8* cloth_data = *reinterpret_cast<u8* const*>(ctx0 + 0x10);
    collect_actions(sim, reinterpret_cast<u8* const* const*>(cloth_data + 0x68),
                    reinterpret_cast<const std::int32_t*>(cloth_data + 0x70));
    u8* sim_data = *reinterpret_cast<u8* const*>(sim + 0x10);
    collect_actions(sim, reinterpret_cast<u8* const* const*>(sim_data + 0xe8),
                    reinterpret_cast<const std::int32_t*>(sim_data + 0xf0));
    collect_actions(sim, reinterpret_cast<u8* const* const*>(ctx0 + 0x50),
                    reinterpret_cast<const std::int32_t*>(ctx0 + 0x58));
    collect_actions(sim, reinterpret_cast<u8* const* const*>(sim + 0x110),
                    reinterpret_cast<const std::int32_t*>(sim + 0x118));
}

int Xpbd_Simulate(u8* op, u8* ctx, float raw_dt) noexcept {
    const bool telemetry_on = BbStats::HudTelemetryActive();
    const auto sim_t0 = telemetry_on ? std::chrono::steady_clock::now()
                                     : std::chrono::steady_clock::time_point{};
    MonitorPushTimer(0x47b31afULL);

    const std::int32_t sim_idx = *reinterpret_cast<const std::int32_t*>(op + 0x1c);
    u8* sim = (*reinterpret_cast<u8* const* const*>(ctx + 0x20))[sim_idx];
    const float time_scale = *reinterpret_cast<const float*>(sim + 0x1d0);
    const float dt = std::clamp(raw_dt / (time_scale > 1e-6f ? time_scale : 1.0f), 0.00025f, 0.10f);

    u8* sim_data = *reinterpret_cast<u8* const*>(sim + 0x10);
    const std::int32_t n_part = *reinterpret_cast<const std::int32_t*>(sim + 0x20);
    float* cur_pos_f = *reinterpret_cast<float* const*>(sim + 0x18);
    float* prev_pos_f = *reinterpret_cast<float* const*>(sim + 0x28);
    if (!sim_data || !cur_pos_f || !prev_pos_f || n_part <= 0 || n_part > 16384) {
        MonitorPushTimer(0x47b317fULL);
        return 0;
    }

    auto st = GetOrCreateXpbdState(sim);
    std::lock_guard<std::recursive_mutex> lk(st->instance_mtx);
    EnsureParticlesAllocatedLocked(*st, sim_data, n_part, cur_pos_f);
    CompileXpbdTopologyLocked(*st, op, sim, ctx);

    std::int64_t now_ns = g_xpbd_frame_now_ns.load(std::memory_order_relaxed);
    if (now_ns == 0) [[unlikely]] {
        now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                     std::chrono::steady_clock::now().time_since_epoch())
                     .count();
    }
    const std::uint64_t wseq = g_xpbd_world_seq.load(std::memory_order_relaxed);
    if (BbCheats::IsWorldFreezeAbLive()) [[unlikely]] {
        // Dev A/B World Freeze: hold exact current vertex positions with zero integration and zero
        // velocity (`prev_pos == cur_pos`), keeping timestamps fresh for smooth resume on unfreeze.
        st->last_world_seq = wseq;
        st->last_sim_ns = now_ns;
        std::memcpy(prev_pos_f, cur_pos_f, static_cast<std::size_t>(n_part) * 4u * sizeof(float));
        std::fill(st->v_world.begin(), st->v_world.end(), 0.0);
        MonitorPushTimer(0x47b317fULL);
        return 0;
    }
    const std::uint64_t prev_wseq = st->last_world_seq;
    const std::int64_t elapsed_ns =
        (st->last_sim_ns > 0 && now_ns >= st->last_sim_ns) ? (now_ns - st->last_sim_ns) : 0;
    const bool stale_gap = IsXpbdGapStaleNs(st->last_sim_ns, now_ns);
    const bool lod_throttled =
        (st->initialized && !stale_gap && prev_wseq != 0u && wseq > prev_wseq + 1u);
    const float eff_dt =
        ComputeXpbdLodEffectiveDt(dt, st->initialized, stale_gap, prev_wseq, wseq, elapsed_ns);
    st->last_world_seq = wseq;
    st->last_sim_ns = now_ns;

    // Phase 1: Anchor tracking, teleport/reinit reset (w/ live `LocalRange` snap), and cache:
    bool teleported = false;
    bool did_reinit = false;
    SyncXpbdAnchorAndStateLocked(*st, ctx, cur_pos_f, n_part, eff_dt, stale_gap, teleported,
                                 did_reinit);

    // Phase 2a: Root-bone `transferMotion` (`cfg0[0x1e] != 0`) in local FP64:
    const u8* cfg0 = ResolveFn<GetActiveCfgFn>(0x0748c50ULL)(sim);
    if (cfg0[0x1e] != 0u) {
        const std::int32_t tset_idx = *reinterpret_cast<const std::int32_t*>(sim_data + 0x150);
        const std::int32_t bone_idx = *reinterpret_cast<const std::int32_t*>(sim_data + 0x154);
        const u8* tset = (*reinterpret_cast<const u8* const* const*>(ctx + 0x40))[tset_idx];
        const u8* bone_ptr =
            *reinterpret_cast<const u8* const*>(tset + 0x10) + (std::size_t(bone_idx) << 6);

        HkTransform4x4 new_ref{};
        using SetQTransformFn = void(PS4_SYSV_ABI*)(void*, const void*);
        ResolveFn<SetQTransformFn>(0x043b8c0ULL)(&new_ref, bone_ptr);

        if (!st->ref_xform_valid) {
            st->ref_xform_valid = true;
        } else {
            ApplyTransferMotionXpbdFp64(sim_data, *st, sim + 0x120, &new_ref, eff_dt);
        }

        _mm_store_ps(reinterpret_cast<float*>(sim + 0x120), new_ref.col[0]);
        _mm_store_ps(reinterpret_cast<float*>(sim + 0x130), new_ref.col[1]);
        _mm_store_ps(reinterpret_cast<float*>(sim + 0x140), new_ref.col[2]);
        _mm_store_ps(reinterpret_cast<float*>(sim + 0x150), new_ref.col[3]);
    }

    // Phase 2b: Update skeleton/world/landscape collidables & capture FP64 swept snapshots:
    std::int32_t n_inst_col = 0;
    bool has_landscape = false;
    const std::int32_t total_col_count = UpdateXpbdCollidersForFrameLocked(
        *st, sim, sim_data, ctx, eff_dt, teleported || stale_gap, n_inst_col, has_landscape);

    // Phase 3: Small-Steps XPBD substep selection (`120 Hz` `[1, 4]` for active player/nearby
    // cloths, `60 Hz` `[1, 4]` for distance-LOD throttled distant NPCs updated every 2-3 frames):
    const double ema_alpha = std::clamp(static_cast<double>(eff_dt) / (1.0 / 30.0), 0.05, 1.0);
    st->smooth_dt += (static_cast<double>(eff_dt) - st->smooth_dt) * ema_alpha;
    const double substep_target_sdt = lod_throttled ? (1.0 / 60.0) : (1.0 / 120.0);
    st->active_substeps = SelectXpbdSubstepsWithHysteresis(st->smooth_dt, st->active_substeps,
                                                           substep_target_sdt);
    const int xpbd_substeps = st->active_substeps;

    const double sdt_d = static_cast<double>(eff_dt) / static_cast<double>(xpbd_substeps);
    const double inv_sdt2 = 1.0 / (sdt_d * sdt_d);
    const float substep_dt = static_cast<float>(sdt_d);
    *reinterpret_cast<float*>(sim + 0x108) = substep_dt;

    const XpbdTuningParams tuning = Xpbd_GetTuning();
    const double compliance_scale = static_cast<double>(tuning.compliance_scale);
    const double aero_scale = static_cast<double>(tuning.aero_lift_scale);
    const double damp_scale = static_cast<double>(tuning.damping_scale);

    const u8* cfg1 = ResolveFn<GetActiveCfgFn>(0x0748c50ULL)(sim);
    const float damp_cfg = *reinterpret_cast<const float*>(cfg1 + 0x10);
    const double vel_damp = ComputeXpbdVelocityDampFactor(damp_cfg, damp_scale, sdt_d);
    const double zeta_scale = std::clamp(std::sqrt(damp_scale), 0.35, 1.80);
    const double bend_zeta = std::min(1.0, XpbdConfig::kBendRayleighZeta * zeta_scale);
    const double bend_comp_scale =
        ComputeXpbdEffectiveBendScale(compliance_scale, st->is_rigid_plate);
    const double weave_comp_scale =
        ComputeXpbdEffectiveWeaveScale(compliance_scale, st->is_strap_or_proxy, st->is_rigid_plate);
    const double eff_aero_scale = st->is_rigid_plate ? 0.0 : aero_scale;

    const float* grav_f = reinterpret_cast<const float*>(cfg1 + 0x00);
    const double grav_d[3] = {grav_f[0], grav_f[1], grav_f[2]};

    const std::int32_t force_bytes = ((n_part << 4) + 0x7f) & ~0x7f;
    u8* raw_forces = HkLifoAlloc(force_bytes);
    __m128* forces = reinterpret_cast<__m128*>(raw_forces);
    const std::int32_t bytes_planes = ((n_part << 4) + 0x7f) & ~0x7f;
    u8* pinch_planes_buf = HkLifoAlloc(bytes_planes);

    using ActionApplyFn = void(PS4_SYSV_ABI*)(u8*, u8*, __m128*, float);
    const std::uint32_t* per_part_masks =
        *reinterpret_cast<const std::uint32_t* const*>(sim_data + 0xf8);
    const std::int32_t static_col_count = *reinterpret_cast<const std::int32_t*>(sim_data + 0xb0);

    std::uint64_t aero_ran_cnt = 0;
    std::uint64_t ccd_ran_cnt = 0;
    const bool sample_steady =
        telemetry_on && (!did_reinit && st->steady_frames >= 16u && (wseq & 15u) == 0u);
    const bool sample_wake =
        telemetry_on && (!did_reinit && st->steady_frames >= 1u && st->steady_frames < 16u &&
                         (st->steady_frames == 1u || (wseq & 15u) == 0u));
    XpbdStretchSample pre4f_sample{};
    bool has_pre4f_sample = false;
    double pre4g_pen_m = 0.0;
    std::uint64_t pre4g_gt20 = 0;

    // Phase 4: Small-Steps XPBD simulation loop:
    for (int s = 0; s < xpbd_substeps; ++s) {
        const double frac_prev = static_cast<double>(s) / static_cast<double>(xpbd_substeps);
        const double frac_cur = static_cast<double>(s + 1) / static_cast<double>(xpbd_substeps);
        const double omt = 1.0 - frac_cur;
        const double omt_prev = 1.0 - frac_prev;

        // 4a. Advance local `m_activeCollidables`:
        AdvanceXpbdCollidersSubstep(sim, total_col_count, substep_dt);

        // 4b. Evaluate world-space `SprjWindAction` once on substep `s == 0`:
        if (s == 0) {
            std::memset(forces, 0, static_cast<std::size_t>(n_part) * 16u);
            if (*reinterpret_cast<const std::int32_t*>(sim + 0x170) > 0) {
                for (std::int32_t i = 0; i < n_part; ++i) {
                    const std::size_t i3 = std::size_t(i) * 3u;
                    const float wx = static_cast<float>(st->anchor_w[0] + st->x_loc[i3 + 0u]);
                    const float wy = static_cast<float>(st->anchor_w[1] + st->x_loc[i3 + 1u]);
                    const float wz = static_cast<float>(st->anchor_w[2] + st->x_loc[i3 + 2u]);
                    cur_pos_f[i * 4 + 0] = wx;
                    cur_pos_f[i * 4 + 1] = wy;
                    cur_pos_f[i * 4 + 2] = wz;
                    cur_pos_f[i * 4 + 3] = 0.0f;
                    prev_pos_f[i * 4 + 0] = wx - static_cast<float>(st->v_world[i3 + 0u] * sdt_d);
                    prev_pos_f[i * 4 + 1] = wy - static_cast<float>(st->v_world[i3 + 1u] * sdt_d);
                    prev_pos_f[i * 4 + 2] = wz - static_cast<float>(st->v_world[i3 + 2u] * sdt_d);
                    prev_pos_f[i * 4 + 3] = 0.0f;
                }
                for (std::int32_t a = 0; a < *reinterpret_cast<const std::int32_t*>(sim + 0x170);
                     ++a) {
                    u8* action = (*reinterpret_cast<u8* const* const*>(sim + 0x168))[a];
                    if (action != nullptr) {
                        void* const* vtbl = *reinterpret_cast<void* const* const*>(action);
                        reinterpret_cast<ActionApplyFn>(vtbl[0x28 / 8])(action, sim, forces,
                                                                        substep_dt);
                    }
                }
            }
        }

        // 4c. Passive thin-plate triangle aerodynamics (O(1) idle early-out; skipped for rigid plate armor):
        if (ApplyTriangleAerodynamicsFp64(sim_data, *st, eff_aero_scale, sdt_d)) {
            ++aero_ran_cnt;
        }

        // 4d. Save `x_old_sub`, interpolate pinned particles, and predict free positions:
        double max_free_step2 = 0.0;
        *reinterpret_cast<std::int32_t*>(sim + 0x1b0) = 0;
        for (std::int32_t i = 0; i < n_part; ++i) {
            const std::size_t i3 = std::size_t(i) * 3u;
            if (st->pin_mask[std::size_t(i)] != 0u) {
                const double wx_prev = omt_prev * st->pin_world_prev[i3 + 0u] +
                                       frac_prev * st->pin_world_cur[i3 + 0u];
                const double wy_prev = omt_prev * st->pin_world_prev[i3 + 1u] +
                                       frac_prev * st->pin_world_cur[i3 + 1u];
                const double wz_prev = omt_prev * st->pin_world_prev[i3 + 2u] +
                                       frac_prev * st->pin_world_cur[i3 + 2u];
                const double wx = omt * st->pin_world_prev[i3 + 0u] +
                                  frac_cur * st->pin_world_cur[i3 + 0u];
                const double wy = omt * st->pin_world_prev[i3 + 1u] +
                                  frac_cur * st->pin_world_cur[i3 + 1u];
                const double wz = omt * st->pin_world_prev[i3 + 2u] +
                                  frac_cur * st->pin_world_cur[i3 + 2u];
                st->x_old_sub[i3 + 0u] = wx_prev - st->anchor_w[0];
                st->x_old_sub[i3 + 1u] = wy_prev - st->anchor_w[1];
                st->x_old_sub[i3 + 2u] = wz_prev - st->anchor_w[2];
                st->x_loc[i3 + 0u] = wx - st->anchor_w[0];
                st->x_loc[i3 + 1u] = wy - st->anchor_w[1];
                st->x_loc[i3 + 2u] = wz - st->anchor_w[2];
                continue;
            }

            st->x_old_sub[i3 + 0u] = st->x_loc[i3 + 0u];
            st->x_old_sub[i3 + 1u] = st->x_loc[i3 + 1u];
            st->x_old_sub[i3 + 2u] = st->x_loc[i3 + 2u];

            const double inv_m = st->inv_mass[std::size_t(i)];
            const float* f_ext = reinterpret_cast<const float*>(&forces[i]);
            const double ax = grav_d[0] + static_cast<double>(f_ext[0]) * inv_m;
            const double ay = grav_d[1] + static_cast<double>(f_ext[1]) * inv_m;
            const double az = grav_d[2] + static_cast<double>(f_ext[2]) * inv_m;

            const double vx = st->v_world[i3 + 0u] * vel_damp + ax * sdt_d;
            const double vy = st->v_world[i3 + 1u] * vel_damp + ay * sdt_d;
            const double vz = st->v_world[i3 + 2u] * vel_damp + az * sdt_d;

            const double step_x = vx * sdt_d;
            const double step_y = vy * sdt_d;
            const double step_z = vz * sdt_d;
            const double step2 = step_x * step_x + step_y * step_y + step_z * step_z;
            if (step2 > max_free_step2) {
                max_free_step2 = step2;
            }

            st->x_loc[i3 + 0u] += step_x;
            st->x_loc[i3 + 1u] += step_y;
            st->x_loc[i3 + 2u] += step_z;
        }

        // 4e. Canonical constraint solve (`LocalRange`, weave/bend, unilateral `StretchLink` tethers):
        SolveXpbdConstraintsSubstep(*st, frac_cur, xpbd_substeps, sdt_d, inv_sdt2, bend_comp_scale,
                                    weave_comp_scale, zeta_scale, bend_zeta);

        if (sample_steady && s == xpbd_substeps - 1) {
            SampleXpbdFreeStretch(*st, pre4f_sample);
            has_pre4f_sample = true;
        }

        // 4f. Swept anti-tunneling + local-space Havok `collideParticles` + inelastic clamp:
        bool ccd_ran = false;
        ResolveXpbdCollisionsSubstep(*st, op, ctx, sim, sim_data, cur_pos_f, prev_pos_f,
                                     pinch_planes_buf, n_part, total_col_count, has_landscape,
                                     substep_dt, sdt_d, frac_prev, frac_cur, max_free_step2,
                                     per_part_masks, static_col_count, ccd_ran);
        if (ccd_ran) {
            ++ccd_ran_cnt;
        }

        // 4g. Hard `minNormalDist` skin anti-clip floor ONLY (never re-yank outer `maxDist`):
        const bool track_pre4g = (sample_steady && s == xpbd_substeps - 1);
        SolveXpbdLocalRangesFp64(*st, frac_cur, xpbd_substeps, sdt_d,
                                 /*include_outer_envelope=*/false,
                                 track_pre4g ? &pre4g_pen_m : nullptr,
                                 track_pre4g ? &pre4g_gt20 : nullptr);

        // 4i. Update explicit FP64 particle velocities & peak speed for idle aero early-out:
        const double inv_sdt = 1.0 / sdt_d;
        double max_v2 = 0.0;
        constexpr double kMaxSpeedSq =
            XpbdConfig::kMaxParticleSpeed * XpbdConfig::kMaxParticleSpeed;
        for (std::int32_t i = 0; i < n_part; ++i) {
            const std::size_t i3 = std::size_t(i) * 3u;
            if (st->pin_mask[std::size_t(i)] != 0u) {
                st->v_world[i3 + 0u] =
                    (st->pin_world_cur[i3 + 0u] - st->pin_world_prev[i3 + 0u]) / double(eff_dt);
                st->v_world[i3 + 1u] =
                    (st->pin_world_cur[i3 + 1u] - st->pin_world_prev[i3 + 1u]) / double(eff_dt);
                st->v_world[i3 + 2u] =
                    (st->pin_world_cur[i3 + 2u] - st->pin_world_prev[i3 + 2u]) / double(eff_dt);
            } else {
                double vx = (st->x_loc[i3 + 0u] - st->x_old_sub[i3 + 0u]) * inv_sdt;
                double vy = (st->x_loc[i3 + 1u] - st->x_old_sub[i3 + 1u]) * inv_sdt;
                double vz = (st->x_loc[i3 + 2u] - st->x_old_sub[i3 + 2u]) * inv_sdt;
                double v2 = vx * vx + vy * vy + vz * vz;
                if (v2 > kMaxSpeedSq) {
                    const double scale = XpbdConfig::kMaxParticleSpeed / std::sqrt(v2);
                    vx *= scale;
                    vy *= scale;
                    vz *= scale;
                    v2 = kMaxSpeedSq;
                }
                if (v2 > max_v2) {
                    max_v2 = v2;
                }
                st->v_world[i3 + 0u] = vx;
                st->v_world[i3 + 1u] = vy;
                st->v_world[i3 + 2u] = vz;
            }
        }
        st->max_free_speed2 = max_v2;
    }

    // Sample post-solve free-cloth stretch histogram (`steady` vs `wake`, `pre4f` vs `post`) +
    // pre-4g & post-4g skin penetration BEFORE `FinalizeXpbdFrameWriteback` swaps `LocalRange`:
    if (sample_steady) {
        if (has_pre4f_sample) {
            if (pre4f_sample.total_links > 0) {
                g_xpbd_telemetry.pre4f_links_total.fetch_add(pre4f_sample.total_links,
                                                             std::memory_order_relaxed);
            }
            if (pre4f_sample.over15_links > 0) {
                g_xpbd_telemetry.pre4f_links_over15.fetch_add(pre4f_sample.over15_links,
                                                              std::memory_order_relaxed);
            }
            if (pre4f_sample.max_pct > 0.0) {
                AtomicFetchMax(
                    g_xpbd_telemetry.pre4f_max_stretch_permille,
                    static_cast<std::uint64_t>(std::min(pre4f_sample.max_pct * 1000.0, 4.0e9)));
            }
        }
        XpbdStretchSample post_sample{};
        double res_pen_m = 0.0;
        std::uint64_t res_pen_gt20 = 0;
        SampleXpbdPostSolveQuality(*st, n_part, post_sample, res_pen_m, res_pen_gt20);
        for (int b = 0; b < 6; ++b) {
            if (post_sample.hist[b] > 0) {
                g_xpbd_telemetry.stretch_hist[b].fetch_add(post_sample.hist[b],
                                                           std::memory_order_relaxed);
            }
        }
        if (post_sample.max_pct > 0.0) {
            AtomicFetchMax(g_xpbd_telemetry.free_max_stretch_packed,
                           PackXpbdStretchSample(post_sample, n_part));
        }
        if (pre4g_pen_m > 0.0) {
            AtomicFetchMax(g_xpbd_telemetry.pre4g_pen_um,
                           static_cast<std::uint64_t>(std::min(pre4g_pen_m * 1e6, 4.0e9)));
        }
        if (pre4g_gt20 > 0) {
            g_xpbd_telemetry.pre4g_pen_gt20_verts.fetch_add(pre4g_gt20, std::memory_order_relaxed);
        }
        if (res_pen_m > 0.0) {
            AtomicFetchMax(g_xpbd_telemetry.post_res_pen_um,
                           static_cast<std::uint64_t>(std::min(res_pen_m * 1e6, 4.0e9)));
        }
        if (res_pen_gt20 > 0) {
            g_xpbd_telemetry.post_res_pen_gt20_verts.fetch_add(res_pen_gt20,
                                                               std::memory_order_relaxed);
        }
    } else if (sample_wake) {
        XpbdStretchSample wake_sample{};
        SampleXpbdFreeStretch(*st, wake_sample);
        if (wake_sample.max_pct > 0.0) {
            AtomicFetchMax(g_xpbd_telemetry.wake_max_stretch_packed,
                           PackXpbdStretchSample(wake_sample, n_part));
        }
    }

    // Phase 5: Write back world-space positions, local-space normals, AABBs, and colliders:
    FinalizeXpbdFrameWriteback(*st, op, sim, sim_data, cur_pos_f, prev_pos_f, n_part,
                               total_col_count, n_inst_col, eff_dt);

    // Lightweight lock-free telemetry (strictly gated on active HUD/X-Ray telemetry):
    if (telemetry_on) [[unlikely]] {
        const auto sim_ns = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() -
                                                                 sim_t0)
                .count());
        const auto sub_u64 = static_cast<std::uint64_t>(xpbd_substeps);
        g_xpbd_telemetry.sim_calls.fetch_add(1u, std::memory_order_relaxed);
        if (did_reinit) {
            g_xpbd_telemetry.reinit_calls.fetch_add(1u, std::memory_order_relaxed);
        }
        if (lod_throttled) {
            g_xpbd_telemetry.lod_throttled_calls.fetch_add(1u, std::memory_order_relaxed);
        }
        g_xpbd_telemetry.substeps_total.fetch_add(sub_u64, std::memory_order_relaxed);
        g_xpbd_telemetry.sim_ns_total.fetch_add(sim_ns, std::memory_order_relaxed);
        g_xpbd_telemetry.aero_substeps.fetch_add(sub_u64, std::memory_order_relaxed);
        g_xpbd_telemetry.aero_skipped.fetch_add(sub_u64 - aero_ran_cnt, std::memory_order_relaxed);
        g_xpbd_telemetry.ccd_substeps.fetch_add(sub_u64, std::memory_order_relaxed);
        g_xpbd_telemetry.ccd_skipped.fetch_add(sub_u64 - ccd_ran_cnt, std::memory_order_relaxed);
    }

    MonitorPushTimer(0x47b317fULL);
    // Strict LIFO pop order (`pinch_planes_buf` allocated after `raw_forces`!):
    HkLifoFree(pinch_planes_buf, bytes_planes);
    HkLifoFree(raw_forces, force_bytes);
    return 0;
}

} // namespace BbClothExp

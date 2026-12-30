// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// bb_vulkan: Upstream Sun / Moon Directional Light Alignment (Developer Test)
// File: gpu/shim/bbport_moon_align.h
//
// Bloodborne (CUSA03173 v1.09) decouples the visual 3D skybox Sun/Moon disc
// from GPARAM LightSet L0_dir by 10..66 degrees across most areas & phases.
// Aligning L0_dir upstream on CPU 1 inside `sub_22e0860` (LightSet vector
// update) and `0x229cf4d` (CSM shadow light vector merge) keeps vanilla
// GPARAM angles `[LightSet+0x70/+0x74]` untouched (instant live toggle ON/OFF)
// while simultaneously aligning:
//   - Vanilla CSM depth maps (`ps_f55643de_csm_pcf` + forward CSM)
//   - Deferred & forward Sun/Moon direct PBR (`ps_d92266b9`, `ps_c31bd920`)
//   - Hardware RT Shadows (Moon/Sun, Hybrid CSM classifier stays 100% synced)
//   - Hardware RT-GI 1-bounce sunlight/moonlight indirect bounces
//   - Hardware RT Reflections sky/sun glints and offscreen hit shading
//   - Native Volumetric Froxel Fog god rays (0.00 ms extra GPU cost)
// ============================================================================
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace BbMoonAlign {

namespace Vma {

/// `sub_22e0860` (LightSet::UpdateDirVectors) right after the 4-directional-light loop
/// (`0x22e0870..0x22e0afd`). At entry:
///   `r14` = `LightSet*`
///   `[r14 + 0x40]` = computed unit `L0_dir` (`vec4(x, y, z, 0)`, pointing TOWARD Sun/Moon)
///   `[r14 + 0x84..0x8c]` = `(x, z, y)` scalar copy
///   `[r14 + 0x70/+0x74]` = untouched GPARAM pitch/yaw radians (NOP writeback at `0x22e0ac5`).
/// Exact 9-byte prologue: `vmovaps xmm0, XMMWORD PTR [r14+0x1e0]`.
inline constexpr std::uint64_t kLightSetPostLoopVma = 0x22e0b03ull;
inline constexpr std::array<std::uint8_t, 9> kLightSetPostLoopCode = {
    0xc4, 0xc1, 0x78, 0x28, 0x86, 0xe0, 0x01, 0x00, 0x00,
};

/// CSM shadow camera light direction merge (`0x229cf45: vmovaps [rbp-0x960], xmm0`).
/// Immediately after the store (`0x229cf4d`), `[rbp - 0x960]` holds the unit `vec4`
/// directional light vector used by all 4 CSM shadow cascades (covers mid-blend LightSet
/// transitions where `0x229ccba` interpolates raw `[rax+0x70/+0x74]` angles).
/// Exact 7-byte prologue: `lea r15, [r13+0x1320]`.
inline constexpr std::uint64_t kCsmSunDirPostStoreVma = 0x229cf4dull;
inline constexpr std::array<std::uint8_t, 7> kCsmSunDirPostStoreCode = {
    0x4d, 0x8d, 0xbd, 0x20, 0x13, 0x00, 0x00,
};

inline constexpr std::uint64_t kLightSetDir0Off = 0x40ull;
inline constexpr std::uint64_t kLightSetDir0XOff = 0x84ull;
inline constexpr std::uint64_t kLightSetDir0ZOff = 0x88ull;
inline constexpr std::uint64_t kLightSetDir0YOff = 0x8cull;
inline constexpr std::uint64_t kCsmStackDirNegOff = 0x960ull;

} // namespace Vma

inline constexpr float kPi = 3.14159265358979323846f;
inline constexpr float kDegToRad = kPi / 180.0f;
inline constexpr float kRadToDeg = 180.0f / kPi;

/// Tolerance in degrees for matching Bloodborne's GPARAM `(game_az, game_el)` against our table
/// (slightly generous 6.0 deg so mid-blend outdoor sub-zone transitions stay continuously locked).
inline constexpr float kMatchToleranceDeg = 6.0f;
/// Minimum elevation (degrees) so CSM ortho cascades never degenerate at horizon grazing angles.
inline constexpr float kMinElevationDeg = 6.0f;
inline constexpr float kMaxElevationDeg = 88.0f;
/// Minimum distance (metres) to a finite 3D skybox disc position before falling back to fixed dir.
inline constexpr float kMinParallaxDistM = 25.0f;

struct SunMoonMark {
    std::uint32_t map_id;  ///< `area * 100 + block` (e.g. 2400 = m24_00, 2401 = m24_01; 0 = global)
    float game_az_deg;     ///< Vanilla GPARAM L0 azimuth (`atan2(z, x)` deg)
    float game_el_deg;     ///< Vanilla GPARAM L0 elevation (`asin(y)` deg)
    float target_az_deg;   ///< Visual skybox Sun/Moon azimuth (deg)
    float target_el_deg;   ///< Visual skybox Sun/Moon elevation (deg)
    bool has_position;     ///< True if skybox disc has real finite 3D parallax coordinates
    float pos_x;
    float pos_y;
    float pos_z;
};

/// Verified Sun & Moon visual disc marks across main-game + DLC maps and moon phases
/// (sourced from Bloodborne skybox triangulation across all story phases).
inline constexpr SunMoonMark kMarks[] = {
    // Hunter's Dream (m21_00)
    {2100u, -28.0f, 38.0f,  -16.6462f, 26.6042f, true,   555.0985f,  376.5471f, -213.5648f},
    {2100u, 111.0f, 24.0f,  107.0170f, 24.7932f, false,    0.0f,       0.0f,       0.0f},
    // Hemwick Charnel Lane (m22_00)
    {2200u, -45.0f, 41.0f,  -70.8755f, 14.8142f, false,    0.0f,       0.0f,       0.0f},
    {2200u,  26.0f, 34.0f,   35.2319f, 26.2851f, true,   981.2388f,  643.0428f, 1136.5236f},
    // Cathedral Ward (m24_00): Night id0 (-35,+41), Night/Phase2 id0/id30 (-45,+41),
    // Courtyard/Oedon exterior sub-zone id11/12/15/24 (-53,+26), Blood Moon (+26,+34).
    {2400u, -35.0f, 41.0f,  -70.2831f, 19.9803f, true,   346.7253f,  348.2856f, -592.7553f},
    {2400u, -45.0f, 41.0f,  -70.2831f, 19.9803f, true,   346.7253f,  348.2856f, -592.7553f},
    {2400u, -53.0f, 26.0f,  -70.2831f, 19.9803f, true,   346.7253f,  348.2856f, -592.7553f},
    {2400u,  26.0f, 34.0f,   35.3591f, 26.1237f, false,    0.0f,       0.0f,       0.0f},
    // Central Yharnam (m24_01): Sunset (+107,+32), Evening (-20,+40), Night (-28,+38), Blood Moon (-28,+40)
    {2401u, 107.0f, 32.0f,   73.1184f, 13.7420f, true,   -50.0750f,  115.7028f,  632.5108f},
    {2401u, -20.0f, 40.0f,  -32.0807f, 23.4398f, false,    0.0f,       0.0f,       0.0f},
    {2401u, -28.0f, 38.0f,  -28.9285f, 25.1227f, false,    0.0f,       0.0f,       0.0f},
    {2401u, -28.0f, 40.0f,  -28.9285f, 25.1227f, false,    0.0f,       0.0f,       0.0f},
    {2401u, -43.0f, 53.0f,  -12.0831f, 44.5185f, true,   -28.8410f,   97.4113f,  203.4763f},
    // Forsaken Cainhurst Castle (m25_00)
    {2500u, -43.0f, 24.0f,  -51.2283f, 35.2242f, true,   671.0679f,  680.7431f, -903.7133f},
    // Nightmare of Mensis (m26_00)
    {2600u,  34.0f, 33.0f,    5.5953f,  8.7951f, true,   685.4136f, 1149.9736f,   62.7678f},
    // Forbidden Woods (m27_00)
    {2700u, -43.0f, 53.0f,  -12.0831f, 44.5185f, true,   -28.8410f,   97.4113f,  203.4763f},
    // Yahar'gul, Unseen Village (m28_00)
    {2800u, -43.0f, 27.0f,  -50.2607f, 27.0770f, true,   613.0986f,  167.0265f, -439.6634f},
    // Byrgenwerth (m32_00)
    {3200u, -126.0f, 30.0f, -165.9669f, 11.3894f, true, -1239.3009f, -19.9702f,  165.3042f},
    // DLC: Hunter's Nightmare (m34_00), Research Hall / Clocktower (m35_00), Fishing Hamlet (m36_00)
    {3400u, -151.0f, 29.0f, -107.0718f, 22.1998f, false,    0.0f,       0.0f,       0.0f},
    {3500u, -132.0f, 34.0f, -132.0000f, 34.0000f, false,    0.0f,       0.0f,       0.0f},
    {3600u, -155.0f, 30.0f,  -88.5000f, 14.2464f, false,    0.0f,       0.0f,       0.0f},
};

[[nodiscard]] inline std::uint32_t PackedMapToAreaId(std::uint32_t packed_map) noexcept {
    const std::uint32_t area = (packed_map >> 24u) & 0xFFu;
    const std::uint32_t block = (packed_map >> 16u) & 0xFFu;
    return area * 100u + block;
}

[[nodiscard]] inline float AngleDiffDeg(float a, float b) noexcept {
    return std::remainder(a - b, 360.0f);
}

inline void VectorToAngles(const float d[3], float& out_az_deg, float& out_el_deg) noexcept {
    const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    if (!(len > 1e-6f) || !std::isfinite(len)) {
        out_az_deg = 0.0f;
        out_el_deg = 0.0f;
        return;
    }
    out_az_deg = std::atan2(d[2], d[0]) * kRadToDeg;
    out_el_deg = std::asin(std::clamp(d[1] / len, -1.0f, 1.0f)) * kRadToDeg;
}

inline void AnglesToVector(float az_deg, float el_deg, float out_d[3]) noexcept {
    const float a = az_deg * kDegToRad;
    const float e = std::clamp(el_deg, kMinElevationDeg, kMaxElevationDeg) * kDegToRad;
    const float ce = std::cos(e);
    out_d[0] = ce * std::cos(a);
    out_d[1] = std::sin(e);
    out_d[2] = ce * std::sin(a);
}

[[nodiscard]] inline bool SameGameVector(float az_a, float el_a, float az_b, float el_b) noexcept {
    return std::fabs(AngleDiffDeg(az_a, az_b)) <= kMatchToleranceDeg &&
           std::fabs(el_a - el_b) <= kMatchToleranceDeg;
}

struct ResolveResult {
    bool matched{false};
    bool used_parallax{false};
    float vanilla_az_deg{0.0f};
    float vanilla_el_deg{0.0f};
    float aligned_az_deg{0.0f};
    float aligned_el_deg{0.0f};
    float aligned_dir[3]{0.0f, 1.0f, 0.0f};
};

/// Resolves an aligned unit Sun/Moon direction pointing TOWARD the skybox disc.
/// Priority: exact `map_id` match -> global fallback (`map_id == 0`).
/// Optional developer test offsets (`az_offset_deg`, `el_offset_deg`) shift the aligned (or vanilla
/// when unmatched) vector live for interactive visual A/B verification.
inline ResolveResult ResolveAlignedDirection(std::uint32_t map_id, const float game_dir[3],
                                             bool has_eye, const float eye[3],
                                             float az_offset_deg = 0.0f,
                                             float el_offset_deg = 0.0f) noexcept {
    ResolveResult res{};
    if (!std::isfinite(game_dir[0]) || !std::isfinite(game_dir[1]) || !std::isfinite(game_dir[2])) {
        return res;
    }
    const float len2 =
        game_dir[0] * game_dir[0] + game_dir[1] * game_dir[1] + game_dir[2] * game_dir[2];
    if (!(len2 > 1e-6f)) {
        return res;
    }
    VectorToAngles(game_dir, res.vanilla_az_deg, res.vanilla_el_deg);

    const SunMoonMark* best = nullptr;
    int best_rank = 99;
    float best_err = 1e9f;
    for (const auto& m : kMarks) {
        if (!SameGameVector(m.game_az_deg, m.game_el_deg, res.vanilla_az_deg, res.vanilla_el_deg)) {
            continue;
        }
        int rank = 99;
        if (map_id != 0u && m.map_id == map_id) {
            rank = 0;
        } else if (m.map_id == 0u) {
            rank = 1;
        } else {
            continue;
        }
        const float err = std::fabs(AngleDiffDeg(m.game_az_deg, res.vanilla_az_deg)) +
                          std::fabs(m.game_el_deg - res.vanilla_el_deg);
        if (rank < best_rank || (rank == best_rank && err < best_err)) {
            best = &m;
            best_rank = rank;
            best_err = err;
        }
    }

    const bool has_manual_offset =
        (std::fabs(az_offset_deg) > 0.05f) || (std::fabs(el_offset_deg) > 0.05f);
    if (!best && !has_manual_offset) {
        return res;
    }

    res.matched = true;
    float target_az = best ? best->target_az_deg : res.vanilla_az_deg;
    float target_el = best ? best->target_el_deg : res.vanilla_el_deg;
    if (best && best->has_position && has_eye && std::isfinite(eye[0]) && std::isfinite(eye[1]) &&
        std::isfinite(eye[2])) {
        const float to[3] = {best->pos_x - eye[0], best->pos_y - eye[1], best->pos_z - eye[2]};
        const float dist = std::sqrt(to[0] * to[0] + to[1] * to[1] + to[2] * to[2]);
        if (dist >= kMinParallaxDistM && to[1] > 0.0f) {
            float paz = 0.0f;
            float pel = 0.0f;
            VectorToAngles(to, paz, pel);
            if (pel >= kMinElevationDeg && pel <= kMaxElevationDeg) {
                target_az = paz;
                target_el = pel;
                res.used_parallax = true;
            }
        }
    }

    target_az = AngleDiffDeg(target_az + az_offset_deg, 0.0f);
    target_el = std::clamp(target_el + el_offset_deg, kMinElevationDeg, kMaxElevationDeg);
    AnglesToVector(target_az, target_el, res.aligned_dir);
    VectorToAngles(res.aligned_dir, res.aligned_az_deg, res.aligned_el_deg);
    return res;
}

struct LiveTelemetry {
    bool hooks_installed{false};
    bool active{false};
    bool matched{false};
    bool used_parallax{false};
    std::uint32_t map_id{0u};
    float vanilla_az_deg{0.0f};
    float vanilla_el_deg{0.0f};
    float aligned_az_deg{0.0f};
    float aligned_el_deg{0.0f};
    std::uint64_t aligned_calls{0ull};
};

} // namespace BbMoonAlign

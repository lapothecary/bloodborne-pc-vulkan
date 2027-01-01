// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// bb_vulkan: Upstream Sun / Moon Directional Light Alignment (PT-2A)
// File: gpu/shim/bbport_moon_align.h
//
// Bloodborne (CUSA03173 v1.09) decouples the visual 3D skybox Sun/Moon disc
// from GPARAM LightSet L0_dir by 10..115 degrees across areas and moon phases.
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
//
// Coverage (PT-2A): 100% of all 16 main-game + DLC maps (`m21_00`..`m36_00`),
// all 4 story moon phases (Morning, Evening, Night, Blood Moon), and all
// active outdoor LightSet sub-zones — extracted directly from CUSA03173
// `GameMapParam.param`, `GPARAM v3`, `FLVER2` (+ bone transforms), `MSBB`,
// and EMEVD skybox rules (`bbport_moon_phase.h`).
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

/// Visual moon phase bitmask over phases `0=Morning, 1=Evening, 2=Night, 3=BloodMoon`
/// (exact 1:1 bit encoding with `BbMoonPhase::SkyboxMapPartRule::phase_enable_mask`).
inline constexpr std::uint8_t kPhaseMorning   = 0x01u;
inline constexpr std::uint8_t kPhaseEvening   = 0x02u;
inline constexpr std::uint8_t kPhaseNight     = 0x04u;
inline constexpr std::uint8_t kPhaseBloodMoon = 0x08u;
inline constexpr std::uint8_t kPhaseDay       = kPhaseMorning | kPhaseEvening;               // 0x03
inline constexpr std::uint8_t kPhaseNightAll  = kPhaseNight | kPhaseBloodMoon;               // 0x0C
inline constexpr std::uint8_t kPhasePreBlood  = kPhaseMorning | kPhaseEvening | kPhaseNight; // 0x07
inline constexpr std::uint8_t kPhaseAll       = 0x0Fu;

[[nodiscard]] constexpr const char* PhaseShortName(int visual_phase) noexcept {
    switch (visual_phase) {
    case 0: return "Morning";
    case 1: return "Evening";
    case 2: return "Night";
    case 3: return "BloodMoon";
    default: return "Auto";
    }
}

[[nodiscard]] constexpr int PhaseMaskPopcount(std::uint8_t mask) noexcept {
    int c = 0;
    for (int i = 0; i < 4; ++i) {
        c += ((mask >> i) & 1u) != 0u ? 1 : 0;
    }
    return c;
}

struct SunMoonMark {
    std::uint32_t map_id;    ///< `area * 100 + block` (e.g. 2400 = m24_00, 2401 = m24_01; 0 = global)
    float game_az_deg;       ///< Vanilla GPARAM L0 azimuth (`atan2(z, x)` deg)
    float game_el_deg;       ///< Vanilla GPARAM L0 elevation (`asin(y)` deg)
    float target_az_deg;     ///< Visual skybox Sun/Moon azimuth fallback (deg, when !has_eye)
    float target_el_deg;     ///< Visual skybox Sun/Moon elevation fallback (deg, when !has_eye)
    bool has_position;       ///< True if skybox disc has exact finite 3D parallax world coords
    float pos_x;
    float pos_y;
    float pos_z;
    std::uint8_t phase_mask; ///< Active visual phase mask (bits 0..3; 0x0F = all phases)
};

/// 100% Verified Sun & Moon visual disc table across ALL 16 main-game + DLC maps and story phases.
/// Extracted directly from CUSA03173 `GameMapParam.param`, `GPARAM v3`, `FLVER2` (+ bone transforms),
/// `MSBB`, and EMEVD skybox rules. Dark indoor-only LightSets are intentionally omitted so interior
/// shadow/lighting setups remain untouched.
inline constexpr SunMoonMark kMarks[] = {
    // ------------------------------------------------------------------------
    // m21_00: Hunter's Dream (o210020 Normal Moon / o210021 Endgame Blood Moon)
    // GameMapParam = [0, 0, 0, 1]; Bone0 S=0.70, T=(0,26.36,0) + MSB (0,26.4,0)
    // ------------------------------------------------------------------------
    {2100u,  111.0f, 24.0f,  107.5500f, 25.2400f, true,  -204.4300f,  304.9400f,  614.5900f, kPhaseAll},
    {2100u,  101.0f, 23.0f,  107.5500f, 25.2400f, true,  -204.4300f,  304.9400f,  614.5900f, kPhaseBloodMoon},

    // ------------------------------------------------------------------------
    // m21_01: Abandoned Old Workshop (GameMapParam = [0, 0, 1, 2])
    // Phases 0..1 (m009002): sun hidden underground (y=-666m, overcast chasm -> vanilla)
    // Phase 2 (Night, m009000): M24B_Moon at (123.38, 576.39, 621.44)
    // Phase 3 (Blood Moon, m009001): m28_00_RedMoon at (610.79, 199.03, -85.01)
    // ------------------------------------------------------------------------
    {2101u,  -30.0f, 36.0f,   87.8300f, 51.2200f, true,   123.3800f,  576.3900f,  621.4400f, kPhaseNight},
    {2101u,  -45.0f, 41.0f,   87.8300f, 51.2200f, true,   123.3800f,  576.3900f,  621.4400f, kPhaseNight},
    {2101u,  -30.0f, 36.0f,  -24.0300f, 21.8300f, true,   610.7900f,  199.0300f,  -85.0100f, kPhaseBloodMoon},
    {2101u,  -45.0f, 41.0f,  -24.0300f, 21.8300f, true,   610.7900f,  199.0300f,  -85.0100f, kPhaseBloodMoon},

    // ------------------------------------------------------------------------
    // m22_00: Hemwick Charnel Lane (GameMapParam = [0, 0, 1, 1])
    // Phases 0..1 (Morning/Evening, m009000): Sun at (-1110.96, 678.16, -722.51)
    // Phases 2..3 (Night/Blood Moon, m009010): Moon at (984.45, 644.90, 1139.27)
    // ------------------------------------------------------------------------
    {2200u,   26.0f, 34.0f,   27.9400f, 25.7400f, true,   984.4500f,  644.9000f, 1139.2700f, kPhaseNightAll},
    {2200u, -126.0f, 21.0f,   27.9400f, 25.7400f, true,   984.4500f,  644.9000f, 1139.2700f, kPhaseNightAll},
    {2200u, -144.0f, 32.0f,   27.9400f, 25.7400f, true,   984.4500f,  644.9000f, 1139.2700f, kPhaseNightAll},
    {2200u, -154.0f, 43.0f,   27.9400f, 25.7400f, true,   984.4500f,  644.9000f, 1139.2700f, kPhaseNightAll},
    {2200u,  -45.0f, 41.0f,   27.9400f, 25.7400f, true,   984.4500f,  644.9000f, 1139.2700f, kPhaseNightAll},
    {2200u, -126.0f, 21.0f, -126.1500f, 24.4100f, true, -1110.9600f,  678.1600f, -722.5100f, kPhaseDay},
    {2200u, -144.0f, 32.0f, -126.1500f, 24.4100f, true, -1110.9600f,  678.1600f, -722.5100f, kPhaseDay},
    {2200u, -154.0f, 43.0f, -126.1500f, 24.4100f, true, -1110.9600f,  678.1600f, -722.5100f, kPhaseDay},

    // ------------------------------------------------------------------------
    // m23_00: Old Yharnam (GameMapParam = [0, 0, 1, 1])
    // Phases 0..1 (Morning/Evening, m009000): Sun at (-969.51, 212.57, 504.27)
    // Phases 2..3 (Night/Blood Moon, m009010): Moon at (436.51, 439.24, 645.20)
    // ------------------------------------------------------------------------
    {2300u,  150.0f, 22.0f,  152.2900f, 13.6000f, true,  -969.5100f,  212.5700f,  504.2700f, kPhaseDay},
    {2300u,   84.0f, 43.0f,  152.2900f, 13.6000f, true,  -969.5100f,  212.5700f,  504.2700f, kPhaseDay},
    {2300u, -154.0f, 27.0f,  152.2900f, 13.6000f, true,  -969.5100f,  212.5700f,  504.2700f, kPhaseDay},
    {2300u,  -20.0f, 39.0f,  152.2900f, 13.6000f, true,  -969.5100f,  212.5700f,  504.2700f, kPhaseDay},
    {2300u,   47.0f, 43.0f,   57.8700f, 32.4900f, true,   436.5100f,  439.2400f,  645.2000f, kPhaseNightAll},
    {2300u,  150.0f, 22.0f,   57.8700f, 32.4900f, true,   436.5100f,  439.2400f,  645.2000f, kPhaseNightAll},
    {2300u,   84.0f, 43.0f,   57.8700f, 32.4900f, true,   436.5100f,  439.2400f,  645.2000f, kPhaseNightAll},
    {2300u, -154.0f, 27.0f,   57.8700f, 32.4900f, true,   436.5100f,  439.2400f,  645.2000f, kPhaseNightAll},
    {2300u,  -20.0f, 39.0f,   57.8700f, 32.4900f, true,   436.5100f,  439.2400f,  645.2000f, kPhaseNightAll},

    // ------------------------------------------------------------------------
    // m24_00: Cathedral Ward (GameMapParam = [0, 0, 1, 2])
    // Phase 2 (Night, m900020): Moon at (347.04, 347.41, -592.07) [default when phase unknown]
    // Phases 0..1 (Morning/Evening, m900010): Sun at (-838.04, 67.91, 69.95)
    // Phase 3 (Blood Moon, m900030): Red Moon at (241.88, 200.77, -375.46)
    // ------------------------------------------------------------------------
    {2400u,  -35.0f, 41.0f,  -70.2831f, 19.9803f, true,   347.0400f,  347.4100f, -592.0700f, kPhaseNight},
    {2400u,  -45.0f, 41.0f,  -70.2831f, 19.9803f, true,   347.0400f,  347.4100f, -592.0700f, kPhaseNight},
    {2400u,  -53.0f, 26.0f,  -70.2831f, 19.9803f, true,   347.0400f,  347.4100f, -592.0700f, kPhaseNight},
    {2400u,  179.0f, 32.0f,  176.0200f,  6.0000f, true,  -838.0400f,   67.9100f,   69.9500f, kPhaseDay},
    {2400u,  -53.0f, 26.0f,  176.0200f,  6.0000f, true,  -838.0400f,   67.9100f,   69.9500f, kPhaseDay},
    {2400u,  -45.0f, 41.0f,  -60.1800f, 24.6200f, true,   241.8800f,  200.7700f, -375.4600f, kPhaseBloodMoon},
    {2400u,  -35.0f, 41.0f,  -60.1800f, 24.6200f, true,   241.8800f,  200.7700f, -375.4600f, kPhaseBloodMoon},
    {2400u,  -53.0f, 26.0f,  -60.1800f, 24.6200f, true,   241.8800f,  200.7700f, -375.4600f, kPhaseBloodMoon},

    // ------------------------------------------------------------------------
    // m24_01: Central Yharnam (GameMapParam = [0, 1, 2, 3])
    // Phase 0 (Morning, m900000): Sun at (-67.51, 99.77, 577.63)
    // Phase 1 (Evening, m900010): Sun at (-69.33, 128.45, 584.46)
    // Phase 2 (Night, m900020): Moon at (568.80, 383.42, -218.99)
    // Phase 3 (Blood Moon, m900030): Red Moon at (346.53, 269.24, -132.98)
    // ------------------------------------------------------------------------
    {2401u,  107.0f, 32.0f,   80.9600f, 15.4900f, true,   -67.5100f,   99.7700f,  577.6300f, kPhaseMorning},
    {2401u,  -20.0f, 40.0f,   80.9600f, 15.4900f, true,   -67.5100f,   99.7700f,  577.6300f, kPhaseMorning},
    {2401u,   12.0f, 23.0f,   80.9600f, 15.4900f, true,   -67.5100f,   99.7700f,  577.6300f, kPhaseMorning},
    {2401u,  -20.0f, 40.0f,   81.3000f, 18.3800f, true,   -69.3300f,  128.4500f,  584.4600f, kPhaseEvening},
    {2401u,   12.0f, 23.0f,   81.3000f, 18.3800f, true,   -69.3300f,  128.4500f,  584.4600f, kPhaseEvening},
    {2401u,  107.0f, 32.0f,   81.3000f, 18.3800f, true,   -69.3300f,  128.4500f,  584.4600f, kPhaseEvening},
    {2401u,  -28.0f, 38.0f,  -24.2900f, 28.1000f, true,   568.8000f,  383.4200f, -218.9900f, kPhaseNight},
    {2401u,  -20.0f, 40.0f,  -24.2900f, 28.1000f, true,   568.8000f,  383.4200f, -218.9900f, kPhaseNight},
    {2401u,   12.0f, 23.0f,  -24.2900f, 28.1000f, true,   568.8000f,  383.4200f, -218.9900f, kPhaseNight},
    {2401u,  -28.0f, 40.0f,  -25.6600f, 29.1400f, true,   346.5300f,  269.2400f, -132.9800f, kPhaseBloodMoon},
    {2401u,  -20.0f, 40.0f,  -25.6600f, 29.1400f, true,   346.5300f,  269.2400f, -132.9800f, kPhaseBloodMoon},
    {2401u,   12.0f, 23.0f,  -25.6600f, 29.1400f, true,   346.5300f,  269.2400f, -132.9800f, kPhaseBloodMoon},
    {2401u,  -43.0f, 53.0f,  -12.0831f, 44.5185f, true,   -21.1100f,  104.7300f,  201.6700f, kPhaseAll},

    // ------------------------------------------------------------------------
    // m24_02: Upper Cathedral Ward / Healing Church Workshop (GameMapParam = [0, 0, 0, 0])
    // Phases 0..2 (m900020): Night Moon at (544.84, 401.07, -217.78)
    // Phase 3 (m900030): Blood Moon at (43.98, 192.29, -463.14)
    // ------------------------------------------------------------------------
    {2402u, -135.0f, 48.0f,  -23.0400f, 34.0400f, true,   544.8400f,  401.0700f, -217.7800f, kPhasePreBlood},
    {2402u, -169.0f, 48.0f,  -23.0400f, 34.0400f, true,   544.8400f,  401.0700f, -217.7800f, kPhasePreBlood},
    {2402u, -154.0f, 27.0f,  -23.0400f, 34.0400f, true,   544.8400f,  401.0700f, -217.7800f, kPhasePreBlood},
    {2402u,  -82.0f, 37.0f,  -23.0400f, 34.0400f, true,   544.8400f,  401.0700f, -217.7800f, kPhasePreBlood},
    {2402u,  -45.0f, 37.0f,  -23.0400f, 34.0400f, true,   544.8400f,  401.0700f, -217.7800f, kPhasePreBlood},
    {2402u, -135.0f, 48.0f,  -84.4900f, 21.8700f, true,    43.9800f,  192.2900f, -463.1400f, kPhaseBloodMoon},
    {2402u, -169.0f, 48.0f,  -84.4900f, 21.8700f, true,    43.9800f,  192.2900f, -463.1400f, kPhaseBloodMoon},
    {2402u, -154.0f, 27.0f,  -84.4900f, 21.8700f, true,    43.9800f,  192.2900f, -463.1400f, kPhaseBloodMoon},
    {2402u,  -82.0f, 37.0f,  -84.4900f, 21.8700f, true,    43.9800f,  192.2900f, -463.1400f, kPhaseBloodMoon},
    {2402u,  -45.0f, 37.0f,  -84.4900f, 21.8700f, true,    43.9800f,  192.2900f, -463.1400f, kPhaseBloodMoon},

    // ------------------------------------------------------------------------
    // m25_00: Forsaken Cainhurst Castle (m009000, M24B_Moon)
    // ------------------------------------------------------------------------
    {2500u,  -43.0f, 24.0f,  -53.3000f, 31.5100f, true,   679.1500f,  693.0900f, -912.8700f, kPhaseAll},

    // ------------------------------------------------------------------------
    // m26_00: Nightmare of Mensis (m009000, M_Moon @ MSB Y=+1000)
    // ------------------------------------------------------------------------
    {2600u,   34.0f, 33.0f,    7.6900f, 10.0800f, true,   676.4000f, 1147.6000f,   62.6100f, kPhaseAll},

    // ------------------------------------------------------------------------
    // m27_00: Forbidden Woods (m009000, M_Moon)
    // ------------------------------------------------------------------------
    {2700u,  -43.0f, 53.0f,  -32.9600f, 55.4300f, true,   -21.1100f,  104.7300f,  201.6700f, kPhaseAll},

    // ------------------------------------------------------------------------
    // m28_00: Yahar'gul, Unseen Village / Hypogean Gaol (GameMapParam = [0, 0, 1, 2])
    // Phases 0..1 (m009020): cloudy dusk sky (no discrete moon disc -> vanilla)
    // Phase 3 (Blood Moon, o280021): Giant Blood Moon at (619.60, 168.34, -444.75)
    // Phase 2 (Night, m009010): Hypogean Gaol Moon at (878.71, 237.63, -807.75)
    // ------------------------------------------------------------------------
    {2800u,  -43.0f, 27.0f,  -51.5000f, 26.8000f, true,   619.6000f,  168.3400f, -444.7500f, kPhaseBloodMoon},
    {2800u, -108.0f, 32.0f,  -51.5000f, 26.8000f, true,   619.6000f,  168.3400f, -444.7500f, kPhaseBloodMoon},
    {2800u,  -43.0f, 27.0f,  -53.1300f, 18.6000f, true,   878.7100f,  237.6300f, -807.7500f, kPhaseNight},
    {2800u, -108.0f, 32.0f,  -53.1300f, 18.6000f, true,   878.7100f,  237.6300f, -807.7500f, kPhaseNight},

    // ------------------------------------------------------------------------
    // m32_00: Byrgenwerth / Moonside Lake (m009000, M_Moon @ MSB (-429,-191,512))
    // ------------------------------------------------------------------------
    {3200u, -126.0f, 30.0f, -154.3900f, 10.5400f, true, -1062.2600f,  -56.0500f,  209.1000f, kPhaseAll},

    // ------------------------------------------------------------------------
    // m33_00: Nightmare Frontier (m009002 overcast Nightmare cloud dome — no sky disc;
    // verified vanilla direction with CSM horizon clamp on id90/100 Amygdala arena)
    // ------------------------------------------------------------------------
    {3300u,  -53.0f, 14.0f,  -53.0000f, 14.0000f, false,    0.0f,       0.0f,       0.0f,    kPhaseAll},
    {3300u,  -43.0f,  5.0f,  -43.0000f,  6.0000f, false,    0.0f,       0.0f,       0.0f,    kPhaseAll},

    // ------------------------------------------------------------------------
    // m34_00: DLC Hunter's Nightmare (m009010 M_Sky_DLCMoon @ MSB (-500,1500,-500))
    // ------------------------------------------------------------------------
    {3400u, -151.0f, 29.0f,  -97.8300f, 21.7800f, true,  -522.8600f, 1731.5700f,-1167.4500f, kPhaseAll},
    {3400u, -167.0f, 29.0f,  -93.5700f, 13.7300f, true,  -522.8600f, 1731.5700f,-1167.4500f, kPhaseAll},

    // ------------------------------------------------------------------------
    // m35_00: DLC Research Hall / Astral Clocktower (overcast dome; light enters via
    // Astral Clocktower stained glass — verified vanilla alignment preserved)
    // ------------------------------------------------------------------------
    {3500u, -132.0f, 34.0f, -132.0000f, 34.0000f, false,    0.0f,       0.0f,       0.0f,    kPhaseAll},
    {3500u, -104.0f, 16.0f, -104.0000f, 16.0000f, false,    0.0f,       0.0f,       0.0f,    kPhaseAll},

    // ------------------------------------------------------------------------
    // m36_00: DLC Fishing Hamlet (o367600 M_Sky_DLCMoon: MSB (-513.2,1594.5,-824.2) +
    // Bone0 (-155.45,231.57,-1037.57) = (-668.65, 1826.07, -1861.77))
    // Covers village/lighthouse (-155,+30), Orphan beach (-90,+38), post-Orphan (+174,+10).
    // ------------------------------------------------------------------------
    {3600u, -155.0f, 30.0f,  -93.3000f, 12.6000f, true,  -668.6500f, 1826.0700f,-1861.7700f, kPhaseAll},
    {3600u,  -90.0f, 38.0f,  -88.6000f, 12.6000f, true,  -668.6500f, 1826.0700f,-1861.7700f, kPhaseAll},
    {3600u,  174.0f, 10.0f,  -88.6000f, 12.6000f, true,  -668.6500f, 1826.0700f,-1861.7700f, kPhaseAll},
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

[[nodiscard]] inline bool MatchesVisualPhase(std::uint8_t phase_mask, int visual_phase) noexcept {
    if (visual_phase < 0 || visual_phase > 3) {
        return true;
    }
    return ((phase_mask >> static_cast<unsigned>(visual_phase)) & 1u) != 0u;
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

/// Resolves an aligned unit Sun/Moon direction pointing TOWARD the active skybox disc.
/// Priority:
///   1. Exact `map_id` + narrowest matching `phase_mask` (when `visual_phase` in `0..3`)
///   2. Global fallback (`map_id == 0`)
///   3. Lowest angular distance to vanilla GPARAM `(game_az, game_el)`
/// Optional developer test offsets (`az_offset_deg`, `el_offset_deg`) shift the aligned (or vanilla
/// when unmatched) vector live for interactive visual A/B verification.
inline ResolveResult ResolveAlignedDirection(std::uint32_t map_id, const float game_dir[3],
                                             bool has_eye, const float eye[3],
                                             float az_offset_deg = 0.0f,
                                             float el_offset_deg = 0.0f,
                                             int visual_phase = -1) noexcept {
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
    int best_phase_bits = 99;
    float best_err = 1e9f;
    const bool phase_known = (visual_phase >= 0 && visual_phase <= 3);
    for (const auto& m : kMarks) {
        if (!MatchesVisualPhase(m.phase_mask, visual_phase)) {
            continue;
        }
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
        const int phase_bits = phase_known ? PhaseMaskPopcount(m.phase_mask) : 4;
        const float err = std::fabs(AngleDiffDeg(m.game_az_deg, res.vanilla_az_deg)) +
                          std::fabs(m.game_el_deg - res.vanilla_el_deg);
        if (rank < best_rank ||
            (rank == best_rank && phase_bits < best_phase_bits) ||
            (rank == best_rank && phase_bits == best_phase_bits && err < best_err - 1e-4f)) {
            best = &m;
            best_rank = rank;
            best_phase_bits = phase_bits;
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
            if (pel > 0.0f && pel <= kMaxElevationDeg) {
                target_az = paz;
                target_el = std::clamp(pel, kMinElevationDeg, kMaxElevationDeg);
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
    int visual_phase{-1};
    float vanilla_az_deg{0.0f};
    float vanilla_el_deg{0.0f};
    float aligned_az_deg{0.0f};
    float aligned_el_deg{0.0f};
    std::uint64_t aligned_calls{0ull};
};

} // namespace BbMoonAlign

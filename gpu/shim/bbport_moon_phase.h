// SPDX-License-Identifier: GPL-2.0-or-later
// Visual-Only Moon Phase / Time-of-Day & Hunter's Dream Fire Override schema (refs #62).
//
// Every VMA, 3-bit flag encoding, skybox MapPiece, sky Object, sky SFX, and Hunter's Dream
// fire SFX entity ID below was extracted statically from Bloodborne v1.09 (CUSA03173)
// eboot.bin / out/boot.bin, GameMapParam.param, and dvdroot_ps4/event + mapstudio
// (.emevd.dcx / .msb.dcx).
//
// Strict safety guarantee:
//   NEVER mutates EventFlagMan story flags (9800..9802, 9462, 9900, 12101852) or save data.
//   Only intercepts the 8 verified visual-only callers of GetEventFlagRange(efm, 0x2648, 3)
//   (MapBlockLoader GParam/BTL/BTAB/BTPB, WorldMapPieceBlock, WorldObjBlock, RapidReentry)
//   and toggles strictly verified visual skybox MapPieces (0x013CA580 = EMEVD 2012[1]),
//   visual sky Objects (0x013CABD0 + 0x013CA580 = EMEVD 2005[3]), and visual sky / Workshop
//   fire MapSFX emitters (0x01315E50 / 0x01315FA0 = EMEVD 2006[1]/[2]).
//   All EMEVD quest scripts, NPCs, Amygdalas, bosses, Gehrman/endings, and saves read real flags.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace BbMoonPhase {

namespace Vma {

inline constexpr std::uint64_t EventFlagManPtr     = 0x0553B100ull; // CSFD4EventFlag*
inline constexpr std::uint64_t CurrentMapListPtr   = 0x0553B148ull; // FieldArea*: +0x10 list, +0x20 idx, +0x80 tz_busy, +0x81 tz_request
inline constexpr std::uint64_t WorldMapPieceManPtr = 0x0553B158ull; // WorldMapPieceMan*
inline constexpr std::uint64_t WorldObjManPtr      = 0x0553B168ull; // WorldObjMan*
inline constexpr std::uint64_t WorldSfxManPtr      = 0x0553B178ull; // WorldSfxMan*
inline constexpr std::uint64_t WorldChrManPtr      = 0x0553E878ull; // +0x60 -> LocalPlayer
inline constexpr std::uint64_t NowLoadingOpenFlag  = 0x0556286Bull; // u8: 1 while loading screen open
inline constexpr std::uint64_t MenuManPtr          = 0x05562878ull; // +0x804 loading state (1=open, 2=shown, 3=closed)

// Verified native v1.09 EMEVD runtime functions (out/boot.bin 0x17b950e, 0x17c485f..69, 0x17c659c..609):
inline constexpr std::uint64_t GetEventFlagRange = 0x013CFD80ull; // u32(void* efm, s32 base_flag, s32 bit_count)
inline constexpr std::uint64_t SetEntityDisp     = 0x013CA580ull; // bool(s32 entity_id, s32 enable) — EMEVD 2012[1] & 2005[3] disp
inline constexpr std::uint64_t SetObjEnable      = 0x013CABD0ull; // bool(s32 entity_id, s32 enable) — EMEVD 2005[3] obj draw/enable
inline constexpr std::uint64_t DeleteMapSfx      = 0x01315E50ull; // bool(void* unused, s32 entity_id, s32 only_delete_root) — EMEVD 2006[1]
inline constexpr std::uint64_t CreateMapSfx      = 0x01315FA0ull; // bool(void* unused, s32 entity_id) — EMEVD 2006[2]

inline constexpr std::uint64_t MapListTzBusyOff    = 0x80ull; // u8: 1 while MapBlockLoader::UpdateTimeZone async swap runs
inline constexpr std::uint64_t MapListTzRequestOff = 0x81ull; // u8: set to 1 on main thread -> 0x1549290 -> 0x155f790 live reload
inline constexpr std::uint64_t MenuManLoadingOff   = 0x804ull;

// Read-only story flag IDs (NEVER mutated; read only from host code to restore Default (Story)):
inline constexpr std::uint32_t MoonPhaseFlagBase        = 0x2648u;    // Flags 9800..9802 (3-bit range)
inline constexpr std::uint32_t MoonPhaseBitCount        = 3u;
inline constexpr std::uint32_t DreamFireStoryFlag       = 9462u;      // Mergo's Wet Nurse defeated (m21_00 EV 12100300)
inline constexpr std::uint32_t DreamEndgameSkyStoryFlag = 12101852u;  // Moon Presence endgame sky (m21_00 EV 12100300)

inline constexpr std::uint32_t PackedMapHuntersDream = 0x15000000u;   // m21_00_00_00

// Verified 9-byte prologue of GetEventFlagRange (0x013CFD80):
//   push rbp; push r15; push r14; push rbx; mov r8d, edx (zero relative addressing).
inline constexpr std::array<std::uint8_t, 9> kGetEventFlagRangePrologue = {
    0x55, 0x41, 0x57, 0x41, 0x56, 0x53, 0x41, 0x89, 0xD0,
};

// Exact return VMAs (call_site + 5) of the 8 visual-only callers of GetEventFlagRange(efm, 0x2648, 3).
// Excludes EMEVD, TalkESD (0x2042db6), debug menus (0x14ebbdc/0x14ebeed), and all gameplay/save queries.
inline constexpr std::array<std::uint64_t, 8> kVisualReturnVmas = {{
    0x0155B1CFull, // MapBlockLoader::Load (0x155b1ca): cache initial phase in [block + 0x400]
    0x0155B33Eull, // MapBlockLoader::Load (0x155b339): load initial .gparam/.btab/.btl/.btpb/.bhdrinfo
    0x0155F7F8ull, // MapBlockLoader::UpdateTimeZone (0x155f7f3): live swap GParam + BTAB/BTL/BTPB + CSGparamBank
    0x01592F87ull, // WorldMapPieceBlock::ApplyTimeZone (0x1592f82): MapPiece lightmap/btab variant index
    0x015B20C7ull, // WorldObjBlock::ApplyTimeZone (0x15b20c2): WorldObj lightmap/btab variant index
    0x01938CCEull, // SprjRapidReentryHelper (0x1938cc9): entryfilelist variant preload
    0x0193901Cull, // SprjRapidReentryHelper (0x1939017): entryfilelist variant preload
    0x019CEF31ull, // SprjRapidReentryHelper::OnTimeZoneChange (0x19cef2c): visual map-block refresh
}};

inline constexpr std::uint64_t MapBlockLoadRet0 = 0x0155B1CFull;
inline constexpr std::uint64_t MapBlockLoadRet1 = 0x0155B33Eull;

} // namespace Vma

// Returns true iff `ret_vma` (return_address - ImageBase) is one of the 8 verified visual-only
// call sites of GetEventFlagRange(efm, 0x2648, 3).
constexpr bool IsVisualMoonPhaseReturnVma(std::uint64_t ret_vma) noexcept {
    for (const std::uint64_t allowed : Vma::kVisualReturnVmas) {
        if (ret_vma == allowed) {
            return true;
        }
    }
    return false;
}

// Verified 3-bit flag encoding at eboot.bin 0x04925010:
//   Phase 0 (Morning / Afternoon) -> 0x0 (9800=0, 9801=0, 9802=0)
//   Phase 1 (Evening / Sunset)    -> 0x4 (9800=1, 9801=0, 9802=0)
//   Phase 2 (Night)               -> 0x6 (9800=1, 9801=1, 9802=0)
//   Phase 3 (Blood Moon)          -> 0x7 (9800=1, 9801=1, 9802=1)
constexpr std::uint32_t VisualPhaseToFlagBits(int visual_phase) noexcept {
    switch (visual_phase) {
    case 0: return 0x0u; // Morning
    case 1: return 0x4u; // Evening
    case 2: return 0x6u; // Night
    case 3: return 0x7u; // Blood Moon
    default: return 0x0u;
    }
}

constexpr std::uint32_t OverrideToFlagBits(int override_mode) noexcept {
    return (override_mode >= 1 && override_mode <= 4)
               ? VisualPhaseToFlagBits(override_mode - 1)
               : 0x0u;
}

// Decodes Bloodborne's 3-bit GetEventFlagRange(0x2648, 3) result to visual phase 0..3
// (exact match of 0x155f7f8..0x155f827 and 0x1592f87..0x1592fab).
constexpr int FlagBitsToVisualPhase(std::uint32_t bits) noexcept {
    if (bits == 0x7u) return 3; // Blood Moon
    if (bits == 0x6u) return 2; // Night
    if (bits == 0x4u) return 1; // Evening
    return 0;                   // Morning
}

// Matches bbport_lamp_bonfire.cpp:350-361 & bbport_fast_load.cpp:657 1:1:
// MenuMan +0x804 (`load_state`) transitions 1 (opening) -> 2 (shown) -> 3 (closed) and stays 3
// for the entire gameplay session until the next loading screen.
constexpr bool IsLoadingScreenActive(bool have_now_loading, std::uint8_t now_loading,
                                     bool have_load_state, std::uint32_t load_state) noexcept {
    if (have_load_state) {
        return (load_state == 1u || load_state == 2u) ||
               (have_now_loading && now_loading != 0u && load_state != 3u);
    }
    return have_now_loading && (now_loading != 0u);
}

// Computes the visual hook override phase (-1 = pass through to untouched story flags, 0..3 = force).
// Outside Hunter's Dream (m21_00), only `moon_override` (1..4 -> 0..3) applies.
// Inside Hunter's Dream (m21_00, GameMapParam = [0,0,0,1]), if `moon_override == 0` (Default/Story),
// `dream_fire_override` selects calm m21_00_0000 (Off -> phase 0) or burning m21_00_0001 (On -> phase 3).
constexpr int ComputeDesiredGparamHookPhase(int moon_override, int dream_fire_override,
                                            std::uint32_t packed_map) noexcept {
    if (moon_override >= 1 && moon_override <= 4) {
        return moon_override - 1;
    }
    if (packed_map == Vma::PackedMapHuntersDream) {
        if (dream_fire_override == 1) {
            return 0; // Calm m21_00_0000.gparam/.btab/.btl/.btpb
        }
        if (dream_fire_override == 2) {
            return 3; // Burning m21_00_0001.gparam/.btab/.btl/.btpb
        }
    }
    return -1;
}

// Pure visual skybox / distant-sky-vista MapPiece rule (EMEVD 2012[1] -> SetEntityDisp 0x013CA580).
// Strictly excludes all enemies, Amygdalas, doors, collisions, and quest triggers.
// `phase_enable_mask` bit p (0=Morning, 1=Evening, 2=Night, 3=Blood Moon) = 1 => visible.
struct SkyboxMapPartRule {
    std::uint32_t packed_map;        // (area << 24) | (block << 16)
    std::int32_t  entity_id;         // Globally unique MSB entity_id
    std::uint8_t  phase_enable_mask; // Bitmask over visual phases 0..3
};

inline constexpr std::array<SkyboxMapPartRule, 28> kVisualSkyboxRules = {{
    // m24_01_00_00 (Central Yharnam — EV 12410310, 4 skyboxes + day/night distant vista)
    {0x18010000u, 2414010, 0x1u}, // m900000: Morning skybox
    {0x18010000u, 2414011, 0x2u}, // m900010: Evening skybox
    {0x18010000u, 2414012, 0x4u}, // m900020: Night skybox
    {0x18010000u, 2414013, 0x8u}, // m900030: Blood Moon skybox
    {0x18010000u, 2414050, 0x3u}, // m075000: Morning/Evening distant vista
    {0x18010000u, 2414051, 0x3u}, // m076000: Morning/Evening distant vista
    {0x18010000u, 2414070, 0xCu}, // m075001: Night/Blood Moon distant vista
    {0x18010000u, 2414071, 0xCu}, // m076001: Night/Blood Moon distant vista

    // m24_00_00_00 (Cathedral Ward — EV 12400300, 3 skyboxes + day/night distant vista)
    // Strictly omits EV 12400300's Amygdala/enemy 2004[*] commands!
    {0x18000000u, 2404000, 0x3u}, // m900010: Morning/Evening skybox
    {0x18000000u, 2404001, 0x4u}, // m900020: Night skybox
    {0x18000000u, 2404002, 0x8u}, // m900030: Blood Moon skybox
    {0x18000000u, 2404700, 0x3u}, // m075000: Morning/Evening distant vista
    {0x18000000u, 2404701, 0x3u}, // m076000: Morning/Evening distant vista
    {0x18000000u, 2404750, 0xCu}, // m075001: Night/Blood Moon distant vista
    {0x18000000u, 2404751, 0xCu}, // m076001: Night/Blood Moon distant vista

    // m22_00_00_00 (Hemwick Charnel Lane — EV 12200300, 2 skyboxes)
    {0x16000000u, 2206000, 0x3u}, // m009000: Morning/Evening skybox
    {0x16000000u, 2206001, 0xCu}, // m009010: Night/Blood Moon skybox

    // m23_00_00_00 (Old Yharnam — EV 12300300, 2 skyboxes + night sky piece)
    {0x17000000u, 2306010, 0x3u}, // m009000: Morning/Evening skybox
    {0x17000000u, 2306011, 0xCu}, // m009010: Night/Blood Moon skybox
    {0x17000000u, 2304000, 0xCu}, // m003451: Night/Blood Moon sky moon layer

    // m21_01_00_00 (Abandoned Old Workshop — EV 12110400, 3 skyboxes)
    {0x15010000u, 2114002, 0x3u}, // m009002: Morning/Evening skybox
    {0x15010000u, 2114000, 0x4u}, // m009000: Night skybox
    {0x15010000u, 2114001, 0x8u}, // m009001: Blood Moon skybox

    // m24_02_00_00 (Upper Cathedral Ward — EV 12420400, 2 skyboxes)
    {0x18020000u, 2424000, 0x7u}, // m900020: Morning/Evening/Night skybox
    {0x18020000u, 2424010, 0x8u}, // m900030: Blood Moon skybox

    // m28_00_00_00 (Yahar'gul, Unseen Village — EV 12800400, 3 skyboxes ONLY)
    // Strictly omits EV 12800400's 100+ enemy/Bell Maiden/flag commands!
    {0x1C000000u, 2804000, 0x3u}, // m009020: Morning/Evening (Hypogean Gaol) skybox
    {0x1C000000u, 2804001, 0x4u}, // m009010: Night skybox
    {0x1C000000u, 2804002, 0x8u}, // m009000: Blood Moon skybox
}};

// Pure visual sky / moon Object rules (EMEVD 2005[3] -> SetObjEnable 0x013CABD0 + SetEntityDisp 0x013CA580).
inline constexpr std::array<SkyboxMapPartRule, 5> kVisualSkyObjectRules = {{
    // m28_00_00_00 (Yahar'gul — EV 12800400): Giant Blood Moon object o280021
    {0x1C000000u, 2801000, 0x8u}, // Blood Moon only

    // m21_00_00_00 (Hunter's Dream — EV 12100300): Normal vs Endgame Moon & Sky objects
    {0x15000000u, 2101300, 0x7u}, // o210020: Normal Moon (Morning/Evening/Night)
    {0x15000000u, 2101310, 0x7u}, // o210030: Normal Sky  (Morning/Evening/Night)
    {0x15000000u, 2101301, 0x8u}, // o210021: Endgame Giant Blood Moon (Blood Moon)
    {0x15000000u, 2101311, 0x8u}, // o210031: Endgame Blood Sky        (Blood Moon)
}};

// Pure visual sky lightshaft MapSFX rules (EMEVD 2006[1] DeleteMapSfx / 2006[2] CreateMapSfx).
inline constexpr std::array<SkyboxMapPartRule, 23> kVisualSkySfxRules = {{
    // m24_01_00_00 (Central Yharnam — EV 12410310):
    {0x18010000u, 2413300, 0x3u}, // SFX_差し込む光: Morning/Evening sunbeams
    {0x18010000u, 2413301, 0x3u},
    {0x18010000u, 2413302, 0x3u},
    {0x18010000u, 2413303, 0x3u},
    {0x18010000u, 2413304, 0x3u},
    {0x18010000u, 2413305, 0x3u},
    {0x18010000u, 2413350, 0x4u}, // SFX_月のライトシャフト_夜: Night moon lightshaft
    {0x18010000u, 2413380, 0x8u}, // SFX_月のライトシャフト_赤い月: Blood Moon lightshaft

    // m24_00_00_00 (Cathedral Ward — EV 12400300): Morning/Evening window lightshafts
    {0x18000000u, 2403400, 0x3u},
    {0x18000000u, 2403401, 0x3u},
    {0x18000000u, 2403402, 0x3u},
    {0x18000000u, 2403403, 0x3u},
    {0x18000000u, 2403404, 0x3u},
    {0x18000000u, 2403405, 0x3u},
    {0x18000000u, 2403406, 0x3u},
    {0x18000000u, 2403407, 0x3u},
    {0x18000000u, 2403408, 0x3u},
    {0x18000000u, 2403409, 0x3u},
    {0x18000000u, 2403410, 0x3u},
    {0x18000000u, 2403411, 0x3u},
    {0x18000000u, 2403412, 0x3u},

    // m28_00_00_00 (Yahar'gul — EV 12800400): Night vs Blood Moon lightshafts
    {0x1C000000u, 2803910, 0x4u}, // SFX_月のライトシャフト_夜: Night moon lightshaft
    {0x1C000000u, 2803911, 0x8u}, // SFX_月のライトシャフト_赤い月: Blood Moon lightshaft
}};

// Hunter's Dream (m21_00) Workshop fire & wind/ash MapSFX emitters from EV 12100300.
// Strictly preserves permanent ground mist (2103510..2103520, fxr 921002) untouched in Calm mode.
inline constexpr std::array<std::int32_t, 9> kDreamFireSfxIds = {
    2103300, // Ash/ember wind (fxr 921210)
    2103500, // Workshop fire A00 (fxr 921216)
    2103501, // Workshop fire B00 (fxr 921217)
    2103502,
    2103503,
    2103504,
    2103505, // Workshop fire C01 (fxr 921218)
    2103506,
    2103507, // Workshop fire C03 (fxr 921218)
};

constexpr bool ShouldEnableSkyboxRule(const SkyboxMapPartRule& rule, int visual_phase) noexcept {
    if (visual_phase < 0 || visual_phase > 3) {
        return false;
    }
    return ((rule.phase_enable_mask >> static_cast<unsigned>(visual_phase)) & 1u) != 0u;
}

template <std::size_t N>
constexpr bool VerifyPhaseRulesUnique(const std::array<SkyboxMapPartRule, N>& rules) noexcept {
    for (std::size_t i = 0; i < rules.size(); ++i) {
        if (rules[i].entity_id <= 0 || rules[i].phase_enable_mask == 0u ||
            (rules[i].phase_enable_mask & ~0x0Fu) != 0u) {
            return false;
        }
        for (std::size_t j = i + 1; j < rules.size(); ++j) {
            if (rules[i].entity_id == rules[j].entity_id) {
                return false;
            }
        }
    }
    return true;
}

constexpr bool VerifySkyboxRulesUnique() noexcept {
    return VerifyPhaseRulesUnique(kVisualSkyboxRules);
}

constexpr bool VerifyDreamFireSfxUnique() noexcept {
    for (std::size_t i = 0; i < kDreamFireSfxIds.size(); ++i) {
        if (kDreamFireSfxIds[i] <= 0) {
            return false;
        }
        for (std::size_t j = i + 1; j < kDreamFireSfxIds.size(); ++j) {
            if (kDreamFireSfxIds[i] == kDreamFireSfxIds[j]) {
                return false;
            }
        }
    }
    return true;
}

static_assert(VerifyPhaseRulesUnique(kVisualSkyboxRules),
              "kVisualSkyboxRules must have unique valid entity IDs and masks");
static_assert(VerifyPhaseRulesUnique(kVisualSkyObjectRules),
              "kVisualSkyObjectRules must have unique valid entity IDs and masks");
static_assert(VerifyPhaseRulesUnique(kVisualSkySfxRules),
              "kVisualSkySfxRules must have unique valid entity IDs and masks");
static_assert(VerifyDreamFireSfxUnique(), "kDreamFireSfxIds must be unique positive entity IDs");

} // namespace BbMoonPhase

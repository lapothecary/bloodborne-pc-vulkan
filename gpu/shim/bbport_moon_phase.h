// SPDX-License-Identifier: GPL-2.0-or-later
// Visual-Only Moon Phase / Time-of-Day Override schema (refs #62).
//
// Every VMA, 3-bit flag encoding, and visual skybox MapPiece entity ID below was extracted
// statically from Bloodborne v1.09 (CUSA03173) eboot.bin (file_offset = vma + 0x4000),
// GameMapParam.param, and dvdroot_ps4/event + mapstudio (.emevd.dcx / .msb.dcx).
//
// Strict safety guarantee:
//   NEVER mutates EventFlagMan story flags 9800..9802 (0x2648..0x264A) or save data.
//   Only intercepts the 8 verified visual-only callers of GetEventFlagRange(efm, 0x2648, 3)
//   (MapBlockLoader GParam/BTL/BTAB/BTPB, WorldMapPieceBlock, WorldObjBlock, RapidReentry)
//   and toggles strictly verified visual skybox/distant-vista MapPieces via SetMapPartDisp
//   (0x013CA850 / EMEVD 2012[1]). All EMEVD quest scripts, NPC windows, Amygdalas, bosses,
//   and enemy spawns continue to read the untouched real story flags.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace BbMoonPhase {

namespace Vma {

inline constexpr std::uint64_t EventFlagManPtr    = 0x0553B100ull; // CSFD4EventFlag*
inline constexpr std::uint64_t CurrentMapListPtr  = 0x0553B148ull; // +0x10 list, +0x20 idx, +0x80 tz_busy, +0x81 tz_request
inline constexpr std::uint64_t WorldChrManPtr     = 0x0553E878ull; // +0x60 -> LocalPlayer
inline constexpr std::uint64_t NowLoadingOpenFlag = 0x0556286Bull; // u8: 1 while loading screen open
inline constexpr std::uint64_t MenuManPtr         = 0x05562878ull; // +0x804 loading state (0=off)

inline constexpr std::uint64_t GetEventFlagRange  = 0x013CFD80ull; // u32(void* efm, s32 base_flag, s32 bit_count)
inline constexpr std::uint64_t SetMapPartDisp     = 0x013CA850ull; // void(s32 entity_id, s32 enable) — EMEVD 2012[1]

inline constexpr std::uint64_t MapListTzBusyOff    = 0x80ull; // u8: 1 while MapBlockLoader::UpdateTimeZone async swap runs
inline constexpr std::uint64_t MapListTzRequestOff = 0x81ull; // u8: set to 1 on main thread -> native live GParam/BTAB/BTL/BTPB reload
inline constexpr std::uint64_t MenuManLoadingOff   = 0x804ull;

inline constexpr std::uint32_t MoonPhaseFlagBase   = 0x2648u; // Flags 9800..9802 (3-bit range)
inline constexpr std::uint32_t MoonPhaseBitCount   = 3u;

// Verified 9-byte prologue of GetEventFlagRange (0x013CFD80):
//   push rbp; push r15; push r14; push rbx; mov r8d, edx (zero relative addressing).
inline constexpr std::array<std::uint8_t, 9> kGetEventFlagRangePrologue = {
    0x55, 0x41, 0x57, 0x41, 0x56, 0x53, 0x41, 0x89, 0xD0,
};

// Exact return VMAs (call_site + 5) of the 8 visual-only callers of GetEventFlagRange(efm, 0x2648, 3).
// Excludes EMEVD, TalkESD, debug menus, and all gameplay/quest/save flag queries.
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
constexpr std::uint32_t OverrideToFlagBits(int override_mode) noexcept {
    switch (override_mode) {
    case 1: return 0x0u; // Morning
    case 2: return 0x4u; // Evening
    case 3: return 0x6u; // Night
    case 4: return 0x7u; // Blood Moon
    default: return 0x0u;
    }
}

// Decodes Bloodborne's 3-bit GetEventFlagRange(0x2648, 3) result to visual phase 0..3
// (exact match of 0x155f7f8..0x155f827 and 0x1592f87..0x1592fab).
constexpr int FlagBitsToVisualPhase(std::uint32_t bits) noexcept {
    if (bits == 0x7u) return 3; // Blood Moon
    if (bits == 0x6u) return 2; // Night
    if (bits == 0x4u) return 1; // Evening
    return 0;                   // Morning
}

// Pure visual skybox / distant-sky-vista MapPiece rule (EMEVD 2012[1] SetMapPartDisp).
// Strictly excludes all enemies, Amygdalas, doors, objects, collisions, and quest triggers.
// `phase_enable_mask` bit p (0=Morning, 1=Evening, 2=Night, 3=Blood Moon) = 1 => visible.
struct SkyboxMapPartRule {
    std::uint32_t packed_map;        // (area << 24) | (block << 16)
    std::int32_t  entity_id;         // Globally unique MSB MapPiece entity_id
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

constexpr bool ShouldEnableSkyboxRule(const SkyboxMapPartRule& rule, int visual_phase) noexcept {
    if (visual_phase < 0 || visual_phase > 3) {
        return false;
    }
    return ((rule.phase_enable_mask >> static_cast<unsigned>(visual_phase)) & 1u) != 0u;
}

constexpr bool VerifySkyboxRulesUnique() noexcept {
    for (std::size_t i = 0; i < kVisualSkyboxRules.size(); ++i) {
        if (kVisualSkyboxRules[i].entity_id <= 0 ||
            kVisualSkyboxRules[i].phase_enable_mask == 0u ||
            (kVisualSkyboxRules[i].phase_enable_mask & ~0x0Fu) != 0u) {
            return false;
        }
        for (std::size_t j = i + 1; j < kVisualSkyboxRules.size(); ++j) {
            if (kVisualSkyboxRules[i].entity_id == kVisualSkyboxRules[j].entity_id) {
                return false;
            }
        }
    }
    return true;
}
static_assert(VerifySkyboxRulesUnique(), "kVisualSkyboxRules must have unique valid entity IDs and masks");

} // namespace BbMoonPhase

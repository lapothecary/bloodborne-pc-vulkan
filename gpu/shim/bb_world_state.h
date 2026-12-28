// SPDX-License-Identifier: GPL-2.0-or-later
// Single source of truth for Bloodborne (CUSA03173 v1.09) world/menu singleton VMAs
// and fault-safe loading-screen / active-world state queries.
//
// All VMAs below are statically verified against eboot.bin (CUSA03173 v1.09).
#pragma once

#include "bb_guest_mem.h"

#include <cstdint>

namespace BbWorldState {

namespace Vma {

inline constexpr std::uint64_t kDefaultImageBase       = 0x800000000ull;
inline constexpr std::uint64_t kEventFlagManPtrVma     = 0x0553B100ull; // CSFD4EventFlag*
inline constexpr std::uint64_t kGameDataManVma         = 0x0553B130ull; // GameDataMan* (+0x08 -> PlayerGameData*, +0x70 -> FullRecover)
inline constexpr std::uint64_t kFieldAreaVma           = 0x0553B148ull; // FieldArea* / CurrentMapList* (+0x10 list, +0x20 idx, +0x80 tz_busy)
inline constexpr std::uint64_t kWorldMapPieceManVma    = 0x0553B158ull; // WorldMapPieceMan*
inline constexpr std::uint64_t kWorldObjManVma         = 0x0553B168ull; // WorldObjMan*
inline constexpr std::uint64_t kWorldSfxManVma         = 0x0553B178ull; // WorldSfxMan*
inline constexpr std::uint64_t kWorldChrManVma         = 0x0553E878ull; // WorldChrMan* (+0x60 -> LocalPlayer)
inline constexpr std::uint64_t kWorldChrManDbgVma      = 0x0553E880ull; // WorldChrManDbg*
inline constexpr std::uint64_t kSprjRemoPtrVma         = 0x05540058ull; // SprjRemo* cutscene singleton
inline constexpr std::uint64_t kSoloParamRepoVma       = 0x05540340ull; // SoloParamRepository*
inline constexpr std::uint64_t kGlobalStateVma         = 0x05556678ull; // GlobalState* (+0x08 != 0 while loading/warp)
inline constexpr std::uint64_t kNowLoadingOpenFlagVma  = 0x0556286Bull; // u8: 1 while NowLoading screen open
inline constexpr std::uint64_t kMenuManPtrVma          = 0x05562878ull; // SprjMenuMan* (+0x804 loading state)

inline constexpr std::uint64_t kMenuManLoadStateOff    = 0x804ull;      // u32: 0=off, 1=opening, 2=shown, 3=closed (stays 3 during gameplay!)
inline constexpr std::uint64_t kWorldChrLocalPlayerOff = 0x60ull;       // WorldChrMan + 0x60 -> local PlayerIns*

} // namespace Vma

/// Pure load_state classification for MenuMan + 0x804.
/// CRITICAL INVARIANT: MenuMan + 0x804 transitions 1 (opening) -> 2 (shown) -> 3 (closed) and
/// remains 3 for the entire gameplay session until the next loading screen. NEVER check `!= 0u`!
constexpr bool IsLoadingScreenActive(std::uint32_t load_state) noexcept {
    return load_state == 1u || load_state == 2u;
}

/// Combined loading-screen check pairing eboot.bin NowLoadingOpenFlag (+0x0556286B) with
/// MenuMan + 0x804 (`load_state`), matching bbport_fast_load / bbport_lamp_bonfire / Moon Phase 1:1.
constexpr bool IsLoadingScreenActive(bool have_now_loading, std::uint8_t now_loading,
                                     bool have_load_state, std::uint32_t load_state) noexcept {
    if (have_load_state) {
        return IsLoadingScreenActive(load_state) ||
               (have_now_loading && now_loading != 0u && load_state != 3u);
    }
    return have_now_loading && (now_loading != 0u);
}

/// Fault-safely reads `MenuMan -> +0x804` (`load_state`).
inline bool ReadMenuManLoadState(std::uint32_t& out_state,
                                 std::uintptr_t image_base = BbGuestMem::FastImageBaseOrDefault(),
                                 std::size_t image_size = 0u) noexcept {
    std::uintptr_t menu_man = 0u;
    if (!BbGuestMem::SafeReadPtr(image_base + Vma::kMenuManPtrVma, menu_man, image_base,
                                 image_size)) {
        return false;
    }
    return BbGuestMem::SafeReadAt(menu_man, Vma::kMenuManLoadStateOff, out_state, image_base,
                                  image_size);
}

/// Live fault-safe query combining NowLoadingOpenFlag and MenuMan + 0x804.
inline bool IsLoadingScreenActiveNow(
    std::uintptr_t image_base = BbGuestMem::FastImageBaseOrDefault(),
    std::size_t image_size = 0u) noexcept {
    std::uint8_t open_flag = 0u;
    const bool have_flag =
        BbGuestMem::SafeRead(image_base + Vma::kNowLoadingOpenFlagVma, open_flag, image_base,
                             image_size);
    std::uint32_t load_state = 0u;
    const bool have_state = ReadMenuManLoadState(load_state, image_base, image_size);
    return IsLoadingScreenActive(have_flag, open_flag, have_state, load_state);
}

/// Returns true iff the game is NOT on a loading screen AND both `WorldChrMan -> LocalPlayer`
/// and `FieldArea` pointers are live canonical pointers.
inline bool IsInActiveWorld(std::uintptr_t image_base = BbGuestMem::FastImageBaseOrDefault(),
                            std::size_t image_size = 0u) noexcept {
    if (IsLoadingScreenActiveNow(image_base, image_size)) {
        return false;
    }
    std::uintptr_t world_chr_man = 0u;
    std::uintptr_t local_player = 0u;
    std::uintptr_t field_area = 0u;
    return BbGuestMem::SafeReadPtr(image_base + Vma::kWorldChrManVma, world_chr_man, image_base,
                                   image_size) &&
           BbGuestMem::SafeReadPtr(world_chr_man + Vma::kWorldChrLocalPlayerOff, local_player,
                                   image_base, image_size) &&
           BbGuestMem::SafeReadPtr(image_base + Vma::kFieldAreaVma, field_area, image_base,
                                   image_size);
}

} // namespace BbWorldState

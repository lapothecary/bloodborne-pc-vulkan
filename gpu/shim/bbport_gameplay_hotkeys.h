// SPDX-License-Identifier: GPL-2.0-or-later
// Native gameplay hotkeys for Bloodborne 1.09 (CUSA03173):
//  - Dedicated Jump Key (refs #27): triggers native ActionRequest bit 18 (Jump) from sprint, walk,
//    or idle without conflicting with L3 inventory Sort or NPC dialogue options, and suppresses
//    accidental Circle-tap sprint jump when a dedicated Jump binding is configured.
//  - Quick Item Hotkeys 1..6 & Personal Effects Hotkeys 1..6 (refs #24): directly selects any
//    Quick Item slot (PlayerGameData +0x3d0) with optional Select & Use mode, and directly triggers
//    any Personal Effect slot (PlayerGameData +0x420 -> +0x458 / MenuMan +0x1e8) during gameplay.
#pragma once

#include <cstdint>

namespace BbGameplayHotkeys {

inline constexpr std::uint32_t kEdgeJump            = 1u << 0;
inline constexpr std::uint32_t kEdgeRollOutOfSprint = 1u << 1;
inline constexpr std::uint32_t kEdgeQuickSlotBase   = 2u;  // bits 2..7  -> Quick Item slots 0..5
inline constexpr std::uint32_t kEdgePersonalBase    = 8u;  // bits 8..13 -> Personal Effect slots 0..5
inline constexpr std::uint32_t kEdgeQuickMask       = 0x3fu << kEdgeQuickSlotBase;
inline constexpr std::uint32_t kEdgePersonalMask    = 0x3fu << kEdgePersonalBase;

inline constexpr std::uint32_t kFlagDedicatedJumpBound = 1u << 0;
inline constexpr std::uint32_t kFlagKbSprintHeld       = 1u << 1;

/// Installs the PadManipulator::Update (0x01527b52) gameplay hotkey hook on the loaded guest image.
void PatchImage(std::uint8_t* image, std::uint64_t size) noexcept;

/// Submits rising-edge hotkey presses and active-binding flags from runtime_pad.
void Submit(std::uint32_t edge_mask, std::uint32_t flags) noexcept;

} // namespace BbGameplayHotkeys

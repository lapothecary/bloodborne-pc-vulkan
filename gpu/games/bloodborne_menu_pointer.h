// SPDX-License-Identifier: GPL-2.0-or-later
// Bloodborne (1.09): the mouse as a pointer in the game's own menus (Scaleform lists: the title
// menu, the inventory, the shops, the options). The item under the pointer gets the game's cursor,
// a click presses the confirm button on it (or the slider's arrow it is on), the right button goes
// back, the wheel moves up and down. bloodborne_menu_pointer.cpp has the reverse engineering.
#pragma once

namespace BbMenuPointer {

/// Hooks the game's list update and registers the window and pad parts (bbgpu_add_*). Nothing
/// happens when the game's bytes differ (another build).
void Install();

/// Returns the cursor index of `list` immediately after mouse-hover processing in OnListUpdate
/// (or `fallback` if `list` was not the last updated list).
int PostHoverCursor(const void* list, int fallback);

/// Current pointer X/Y position in 1920x1080 stage coordinates.
float PointerX();
float PointerY();
bool PointerActive();
bool LeftMouseHeld();
bool ConsumePendingClick();
int TakeWheelSteps();
void NoteMenuActive();
void LockHoverAtCurrentPointer();
bool MoveListCursor(void* list_component, int target_index);

/// Handles 1:1 LMB click & sticky smooth drag + `<`/`>` arrow click/hold on a custom
/// `optionsetting.gfx` `Widgets/Slider` (used by custom SelectRow sliders in Controls & Display).
/// Returns the new target integer value in [min_val..max_val] if mouse interaction changed it, or -1.
int StepCustomOptionSlider(void* slider_key, const void* root_mc, const void* bar_mc,
                           const void* left_mc, const void* right_mc, int cur_val, int min_val,
                           int max_val, bool is_focused, int step = 1);

/// While a native `SelectRow` pop-up dropdown (`row[0x3c0] != 0`) is open, dismisses it like
/// pressing Cancel / Return (`BackButton()`) if the user left-clicks outside the pop-up frame.
void HandleSelectPopupOutsideClick(const void* row_key, void* list_component);

} // namespace BbMenuPointer

// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the port's settings as pages of the game's own System menu ("Display", "Game effects",
// "Game patches" after "Screen/Sound"), built and drawn by the game's menu code: rows are the
// game's list, toggle and slider rows, texts come from a hook on its message lookup, the values live
// in the port and are applied as the player changes them. BB_GAME_MENU=0 leaves the menu as it is.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace BbGameMenu {
/// Localized explanation when signing into the Yharnam Together co-op server fails.
struct SignInWords {
    std::string what;
    std::string check;
};
bool SignInNotice(SignInWords& words, bool game_language);

/// Host helpers used by co-op trade & duel dialogs (bbport_trade_menu.cpp) on the game's thread.
std::uint64_t ImageBase();
std::uint32_t AddGameText(const char* english, const char* russian);
std::uint32_t SetDynamicText(int slot, const char* utf8);
void DestroyGameText(unsigned char* text);
void DestroyGameFunction(unsigned char* function);
/// Installs the hooks (the loader calls it once, before any game code runs, while the image is
/// still writable). Each hooked function is checked byte for byte against the 1.09 eboot.
void PatchImage(unsigned char* image, std::uint64_t size);

/// Applies what the player changed on the port's pages (each presented frame).
void Poll();

/// Immediately flushes debounced Display settings, bbport.ini, and userdata0010 (window close / exit).
void FlushPendingSaves();

/// True while a keybind row in the native System menu is waiting for key/mouse input.
bool CapturesInput();

/// True during the brief post-capture cooldown window so stale latched keys are zeroed in OnPad.
bool InCaptureCooldown();

/// Window thread: notifies the Controls capture loop of a mouse wheel scroll (+1 Up, -1 Down).
void NotifyWheelCapture(int dir);

/// True while a scrollable custom options page (Controls/Display/Effects) is active with no popup open.
bool DirectWheelScrollActive();

/// Live in-game System -> Environment -> Sound Effects slider value (0..10), read directly from
/// CSOptionsData in guest RAM with fallback to BbSettings::Get().se_volume.
int LiveSeVolume();

/// True when the player chose "Play Offline" on Bloodborne's startup prompt (guest byte
/// image_base + 0x558037e == 1, verified at 0x1b38875 & 0x1b4a9c5).
bool IsOfflineMode();

/// Summary of one occupied Bloodborne save slot (0..9) read live from GameDataMan (+0x58) in RAM.
struct SaveSlotInfo {
    int slot = -1;
    std::string name;
    std::uint32_t level = 0;
    std::uint32_t playtime_sec = 0;
};

/// Reads all occupied Bloodborne character slots (0..9) from guest RAM (GameDataMan->+0x58,
/// verified from eboot.bin 0x168c0fe..0x168c225 & 0x1b48200..0x1b4822a) plus Bloodborne's
/// last played slot (GameDataMan->+0x50->+0x7d0). Returns true when at least one slot exists.
bool ReadSaveSlots(std::vector<SaveSlotInfo>& out_slots, int& out_last_slot);

/// Updates Bloodborne's last played slot (GameDataMan->+0x50->+0x7d0) so Continue loads `slot`.
bool SetSelectedSaveSlot(int slot);

/// True when the Title Screen's native Multiplayer MenuStep is active and can directly invoke
/// Bloodborne's native Continue loader (0x1b481d0) for any chosen character slot (0..9).
bool IsDirectTitleLaunchReady();

/// Arms the active NativeMultiplayerStep to seamlessly transition into Bloodborne's native
/// Continue save loader for `slot` (0..9) as soon as the Grimoire closes.
bool RequestDirectTitleLaunch(int slot);

/// True when Bloodborne's Title Screen can launch native Character Creation (ChrMakeTop) and
/// return straight to the Multiplayer menu (title_ctx captured and < 10 occupied save slots).
bool CanCreateTitleCharacter();

/// Arms the Title Screen to open Bloodborne's native Character Creator (ChrMakeTop), skip the
/// opening Blood Minister cutscene, save the new Hunter to userdata000X + userdata0010, and
/// return directly to the Multiplayer Grimoire without loading Iosefka's Clinic.
bool RequestTitleCreateCharacter();

/// True while standalone Title-Screen Character Creation from Multiplayer is active.
bool IsTitleCharCreateActive();
} // namespace BbGameMenu

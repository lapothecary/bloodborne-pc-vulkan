// SPDX-License-Identifier: GPL-2.0-or-later
// Native Bloodborne Open Grimoire 5-tab Multiplayer Menu (Lobby, Friends, World, Duels & PvP,
// Team Rules) replacing upstream's cold-grey card overlay with 100% native common.tpf.dcx assets.
#pragma once

#include "../../bbcoop_api.h"

struct ImDrawList;
struct ImFont;
struct ImVec2;

namespace BbGrimoireLobby {

using DrawHpBarFn = bool (*)(ImDrawList* draw, ImVec2 b0, float width, float height, float fill, float alpha);
using DrawLogoFn = bool (*)(ImDrawList* draw, ImVec2 p0, ImVec2 p1, float alpha);
using DrawRuneFn = bool (*)(ImDrawList* draw, int index, ImVec2 p0, ImVec2 p1, float alpha);

/// Called when the Multiplayer / Team screen opens (starts smooth slide-up + fade-in animation).
void OnOpen();

/// Called when the Multiplayer / Team screen closes (starts non-interactive slide-up + fade-out).
void OnClose();

/// Called when the pre-hunt synchronized loading screen ("The Hunt Begins") opens.
void OnHuntSyncOpen();

/// Thread-safe request to close the Multiplayer screen: arms the closing animation state *before*
/// notifying libbbcoop so NativeMultiplayerStep waits for the fade-out to complete before sliding
/// Bloodborne's parent Title/System menu back in (zero 50%/50% overlap or 1-frame flicker).
void RequestClose();

/// Thread-safe request to cancel the pre-hunt Continue/Load Game screen (lobby.menu == 0) and
/// return Bloodborne's TitleStep back to the Root Title Menu with a smooth fade-out.
void RequestCancelPreHunt();

/// Suppresses the next MenuOpen SFX when the caller already played MenuOpen (e.g. immediately on
/// clicking Title/System -> Multiplayer so audio fires with 0 ms latency and zero double-click).
void SuppressNextOpenSfx();

/// Consumes and returns true if the next MenuOpen SFX should be skipped.
bool ConsumeSuppressOpenSfx();

/// Thread-safe: true while the closing fade/slide-out animation is still finishing.
bool IsAnimatingOut();

/// Returns the last character save slot chosen in the Grimoire (0..9), or -1 if none yet.
int SelectedSaveSlot();

/// Thread-safe notification from the game menu thread after native standalone ChrMakeTop saves a
/// new Hunter slot (`new_slot` 0..9) and re-opens the Multiplayer Grimoire.
void OnCharacterCreated(int new_slot);

/// Draws the interactive full-screen Open Grimoire Multiplayer screen for the current frame.
void Draw(const bbcoop_lobby& lobby, ImFont* menu_font, float base_scale, bool in_world);

/// Draws the non-interactive fading/gliding Open Grimoire while closing (returns when done).
void DrawClosing(ImFont* menu_font, float base_scale);

/// Draws the synchronized pre-hunt loading screen ("The Hunt Begins") in the native Open Grimoire
/// style (same common.tpf.dcx Open Grimoire Book spread, Gothic cards, Caryll runes, Bath
/// Messengers, curled silver rule, and Bloodborne's native HP gauge progress bars).
void DrawHuntSyncScreen(const bbcoop_team_load& load, const bbcoop_lobby& lobby, ImFont* menu_font,
                        DrawHpBarFn draw_hp_bar, DrawLogoFn draw_logo, DrawRuneFn draw_rune);

} // namespace BbGrimoireLobby

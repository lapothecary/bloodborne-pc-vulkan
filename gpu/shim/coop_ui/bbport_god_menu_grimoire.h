// SPDX-License-Identifier: GPL-2.0-or-later
// Native Bloodborne Open Grimoire Book theme for the God Menu overlay.
// Uses 100% genuine decoded textures from dvdroot_ps4/menu/common.tpf.dcx (BbGrimoireArt),
// Bloodborne's serif font (BbCoopHud::GrimoireFont), and native UI SFX (BbUiSfx).
#pragma once

namespace BbGodMenuGrimoire {

struct Callbacks {
    float fps = 0.0f;
    float frame_ms = 0.0f;
    bool coop_active = false;
    bool select_chalice_once = false;
    void (*close_menu)() = nullptr;
    void (*show_toast)(const char* text, float duration_sec) = nullptr;
    // Standard tab content callbacks rendered inside Bloodborne Grimoire-styled journal containers:
    void (*draw_settings_tab)() = nullptr;
    void (*draw_chalices_tab)() = nullptr;
    void (*draw_coop_tab)() = nullptr;
};

/// Draws the full-screen Open Grimoire Book God Menu when god_menu_theme == GodMenuThemeNative.
void Draw(const Callbacks& cb);

/// Resets fade/slide transition timers when the God Menu opens or closes.
void OnOpenChanged(bool open);

/// Syncs active tab index when switching live between Classic and Native themes.
void SetActiveTab(int tab_index);
int GetActiveTab();

} // namespace BbGodMenuGrimoire

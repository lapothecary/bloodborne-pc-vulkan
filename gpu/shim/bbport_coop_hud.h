// SPDX-License-Identifier: GPL-2.0-or-later
// Yharnam Together Seamless Co-op in-game ImGui HUD & screens (Team Lobby, World List, Party
// Panel, Going Down / Revive / Spectate, Teammate Compass, 2D & 3D World Map, Team Pings,
// Cutscene Skip Vote, Invasion Banner, Duel Setup, Team Travel, Free Camera).
// Every entry point early-outs immediately when !bbcoop_active(), adding zero overhead in
// Offline and Offline Chalice Glyphs modes.
#pragma once

#include <SDL3/SDL.h>
#include "common/types.h"
#include "vulkan/vk_common.h"

struct ImFont;

namespace Vulkan {
class Instance;
}

namespace BbCoopHud {

/// Initializes co-op HUD resources & registers pointer query (called once from BbOverlay::Init).
void Init(const Vulkan::Instance& instance, ImFont* sans_font, const unsigned char* fallback_ttf,
          int fallback_ttf_size);

/// Keeps UI scale and menu state synchronized with BbOverlay::Render().
void SyncFrame(float base_scale, bool menu_open);

/// Polls all co-op HUD state for the current frame; returns true if any co-op HUD is visible.
/// Immediately returns false when !bbcoop_active().
bool UpdateVisible();

/// True while a modal co-op screen (Team Lobby, Joining, World Map, or Team Travel) takes input.
bool TakesEvents();

/// True while the Team Joining loading cover is up (keeps Insert menu closed during team load).
bool LoadingCover();

/// Handles co-op hotkeys (Ping key, F7 Free Camera, F2 Team Lobby, M World Map).
/// Returns true if the event was consumed by co-op HUD.
bool HandleKeyDown(SDL_Keycode key, bool repeat, bool overlay_takes_events, bool prompt_active,
                   bool (*close_insert_menu)());

/// Pre-NewFrame hook: lazily uploads Bloodborne menu art, gauges, map charts, and party portraits.
void PrepareTextures(bool menu_open, bool quit_open);

/// Lazily decodes Bloodborne's Open Grimoire UI textures & menu font (works in both Offline & Online).
void EnsureGrimoireArt();

/// Starts a low-priority background decode of common.tpf.dcx + menu art + font once startup
/// finishes (2.5 s after init), adding 0 ms to boot or area loading.
void KickAsyncPreload();

/// Fast lock-free check: true once the background art decode is ready to commit on the Present thread.
bool HasReadyAsyncPreload();

/// Commits the pre-decoded menu/Grimoire art into ImGui textures (call under imgui_mutex).
/// Returns true if new textures were registered and should be flushed to Vulkan.
bool CommitAsyncPreloadIfReady();

/// Returns Bloodborne's authentic serif menu font (or fallback sans font before EnsureGrimoireArt()).
ImFont* GrimoireFont();

/// Inside ImGui::NewFrame(): draws all active co-op HUD layers and modal screens.
void Draw(vk::Rect2D game, bool menu_open, bool quit_open);

/// After ImGui::Render(), before BeginRendering: renders the optional live 3D map offscreen view.
void Draw3dMap(vk::CommandBuffer cmdbuf);

/// Draws Yharnam Together HUD preferences inside the Insert overlay when bbcoop_active().
void DrawSettingsSection(bool& dirty);

} // namespace BbCoopHud

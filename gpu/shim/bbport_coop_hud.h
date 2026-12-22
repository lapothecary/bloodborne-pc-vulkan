// SPDX-License-Identifier: GPL-2.0-or-later
// Yharnam Together Seamless Co-op in-game ImGui HUD & screens (Team Lobby, World List, Party
// Panel, Going Down / Revive / Spectate, Teammate Compass, 2D & 3D World Map, Team Pings,
// Cutscene Skip Vote, Invasion Banner, Duel Setup, Team Travel, Free Camera).
// Every entry point early-outs immediately when !bbcoop_active(), adding zero overhead in
// Offline and Offline Chalice Glyphs modes.
#pragma once

#include <string_view>
#include <SDL3/SDL.h>
#include "common/types.h"
#include "imgui.h"
#include "vulkan/vk_common.h"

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

/// Handles co-op hotkeys (Ping key, Free Camera, Team Lobby, M World Map).
/// Returns true if the event was consumed by co-op HUD.
bool HandleKeyDown(SDL_Keycode key, bool repeat, bool overlay_takes_events, bool prompt_active,
                   bool match_coop_menu, bool match_free_cam, bool (*close_insert_menu)());

/// Pre-NewFrame hook: lazily uploads Bloodborne menu art, gauges, map charts, and party portraits.
void PrepareTextures(bool menu_open, bool quit_open);

/// Lazily decodes Bloodborne's Open Grimoire UI textures & menu font (works in both Offline & Online).
void EnsureGrimoireArt();

/// Lightweight boot-splash decode (~25 ms, called only on cold boot-bake): decodes only
/// Bloodborne's official serif font (`font.gfx`) and forged crimson gauge (`MENU_Common_00091`).
void EnsureBootArt();

/// Draws Bloodborne's authentic 3-slice forged gauge track (`MENU_Common_00091`) + crimson HP fill
/// with caller-supplied SDR/HDR10-aware tints. Returns false when gauge art is not loaded.
bool DrawGameGaugeBar(ImDrawList* draw, ImVec2 b0, float width, float height, float fill,
                      ImU32 frame_tint, ImU32 fill_tint);

/// Draws a decoded native PS4 key-guide icon (`KG_Cancel`, `KG_OK`, `KG_L3`, etc.) into
/// `[p0, p0 + {size, size}]`. Returns false if MenuArt has not decoded it yet.
bool DrawKeyGuideIcon(ImDrawList* draw, std::string_view kg_name, ImVec2 p0, float size,
                      ImU32 tint = IM_COL32_WHITE);

/// Starts a low-priority background decode of common.tpf.dcx + menu art + font once startup
/// finishes (0.8 s after init and after shader prewarm settles, or immediately when bypass_delay
/// is true), adding 0 ms to boot, gameplay, or menu open.
void KickAsyncPreload(bool bypass_delay = false);

/// Fast lock-free check: true while the background art decode worker is actively decoding.
bool IsArtPreloadInFlight();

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

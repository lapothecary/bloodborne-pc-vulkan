// SPDX-License-Identifier: GPL-2.0-or-later
// Private internal declarations shared strictly between the modular BbOverlay TUs:
//   - bbport_overlay.cpp               (ImGui host, lifecycle, fonts, tab bar dispatch, TextPrompt, Render)
//   - bb_overlay_god_menu_tabs.cpp     (ToyPad, Chalice Glyphs, Item Spawner, Blood Gems, Respec, Travel, Cheats)
//   - bb_overlay_settings.cpp          (Settings tab, cleanly sectioned for v1.3.9 Volumetric Fog & RT)
//   - bb_overlay_telemetry_hud.cpp     (HudBreakdown, hardware sensors, A/B telemetry snapshots, FpsCounter)
#pragma once

#include "bbport_overlay.h"
#include "bbport_settings.h"
#include "bbport_ui_sfx.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

#include "imgui.h"

extern "C" void runtime_restart(void);
extern "C" int runtime_pad_prompt_device(void);

namespace Vulkan {
class Instance;
void StartSfxFireDump(u32 duration_ms = 5000u) noexcept;
[[nodiscard]] bool IsSfxFireDumpActive() noexcept;
[[nodiscard]] u32 GetSfxFireDumpLastCount() noexcept;
} // namespace Vulkan

namespace BbOverlay::Detail {

// ---- Shared host state (defined in bbport_overlay.cpp) ----
extern std::atomic<bool> menu_open;
extern std::atomic<bool> reset_hud_avg;
extern bool dirty;
extern float base_scale;

extern std::atomic<int> rebinding_action;
extern bool rebinding_is_pad;
extern long long rebind_started_ns;
extern bool rebind_wait_initial_release;
extern int rebind_wheel_dir;
extern std::vector<std::string> rebind_tokens;
extern std::atomic<bool> prompt_active;

extern std::uint64_t last_present_ts_ns;
extern float last_present_ms;
extern float frame_ms_avg;
extern double present_ms_sum_accum;
extern double present_ms_sq_sum_accum;
extern std::uint64_t present_ms_count_accum;
extern std::array<float, 8192> log_frame_ms_buf;
extern std::uint32_t log_frame_ms_cnt;
extern float log_max_frame_ms;

// ---- Shared host helpers (defined in bbport_overlay.cpp) ----
long long SteadyNowNs();
void MarkDirty();
void PlayOverlaySfx(BbUiSfx::Sound sound);
void SetOpen(bool value);

template <typename T>
inline void Store(std::atomic<T>& target, T value, bool changed) {
    if (changed) {
        target = value;
        MarkDirty();
    }
}

bool Checkbox(const char* label, std::atomic<bool>& value);
bool Slider(const char* label, std::atomic<float>& value, float lo, float hi);
void Hint(const char* text);

// ---- God Menu tabs module (bb_overlay_god_menu_tabs.cpp) ----
void ToyPadSection();
void DrawChaliceGlyphsTab();
void DrawItemSpawnerTab();
void DrawBloodGemsTab();
void DrawRespecTab();
void DrawTravelTab();
void DrawCheatsTab();

// ---- Settings tab module (bb_overlay_settings.cpp) ----
void DrawSettingsTabBody(bool& keep_open);

// ---- Telemetry, hardware sensors & FPS HUD module (bb_overlay_telemetry_hud.cpp) ----
extern std::atomic<const Vulkan::Instance*> g_vk_instance;

void StartAbTelemetrySnapshot() noexcept;
bool IsAbTelemetrySnapshotActive() noexcept;
void GetAbTelemetrySnapshotUiState(int& out_state, std::uint32_t& out_progress,
                                   std::uint32_t& out_target, std::uint32_t& out_count,
                                   bool& out_has_result) noexcept;
std::string GetLastAbTelemetrySnapshotPath();
std::string CopyLastAbTelemetrySnapshot();
void AbSnapshotNotePresent(float ms) noexcept;
void WakeTelemetrySensors() noexcept;
void TickTelemetryAndHud();
void RequestCleanWindowQuit() noexcept;
void FpsCounter();
ImU32 SwapchainCol32(u8 r, u8 g, u8 b, float alpha);

} // namespace BbOverlay::Detail

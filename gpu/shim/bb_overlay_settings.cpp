// SPDX-License-Identifier: GPL-2.0-or-later
// Insert -> Settings tab body, cleanly partitioned into self-contained sections
// (Display, Anti-Aliasing/Upscaler, Graphics/Quality, Effects/Lighting [v1.3.9 RT/Volumetrics home],
// Audio/Controls, World/Atmosphere, HUD/Telemetry, and Developer/A/B Debug).
#include "bb_overlay_internal.h"

#include "../bbcoop_api.h"
#include "bb_golden_engine.h"
#include "bbport_camera_follow.h"
#include "bbport_cheats.h"
#include "bbport_fast_load.h"
#include "bbport_frame_rate.h"
#include "bbport_frame_trace.h"
#include "bbport_game_menu.h"
#include "bbport_guest_hooks.h"
#include "bbport_lamp_bonfire.h"
#include "bbport_moon_align.h"
#include "bbport_sections.h"
#include "bbport_settings.h"
#include "bbport_system_info.h"
#include "bbport_toggles.h"
#include "bbport_ui_sfx.h"
#include "cloth_exp/cloth_exp_registry.h"
#include "cloth_exp/cloth_exp_xpbd.h"
#include "game_engine/game_engine_adhoc_gx.h"
#include "game_engine/game_engine_gfx_loc.h"
#include "game_engine/game_engine_havok.h"
#include "game_engine/game_engine_menu.h"
#include "game_engine/game_engine_movemap.h"
#include "game_engine/game_engine_registry.h"
#include "render/bb_draw_bisect.h"
#include "render/cpu2_opt.h"
#include "render/direct_shaders.h"
#include "render/native_cmd_stream.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_bindless_registry.h"
#include "render/vk_clustered_lights.h"
#include "render/vk_gbuf_mdi.h"
#include "render/vk_gpu_profiler.h"
#include "render/vk_gpu_skinning.h"
#include "render/vk_rt_accel.h"
#include "render/vk_rt_emissive_pool.h"
#include "render/vk_rt_hash_grid.h"
#include "render/vk_rt_path_tracer.h"
#include "render/vk_rt_restir_di.h"
#include "render/vk_rt_gi.h"
#include "render/vk_rt_reflections.h"
#include "render/vk_rt_shadows.h"
#include "render/vk_shadow_mdi.h"
#include "render/vk_static_mesh_registry.h"
#include "shader/backend/spirv/native_shaders.h"
#include "vulkan/low_latency.h"
#include "../../dantelion_gx/include/gx_adhoc_opt.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "imgui.h"
#include "imgui_internal.h"

namespace BbOverlay::Detail {
namespace {

void DrawDisplayAndFrameRateSection(BbSettings::Values& s) {
            ImGui::SeparatorText(
                BbSettings::MenuText("Display & Frame Rate", "Экран и частота кадров"));
    // The aspect ratio first; its resolutions follow (another one keeps the height).
    const auto aspect_label = [](int a) {
        if (a != BbSettings::AspectAuto) return std::string(BbSettings::AspectKey(a));
        return std::string(BbSettings::MenuText("Auto", "Авто")) + " (" +
               BbSettings::AspectKey(BbSettings::ResolvedAspect(a)) + ")";
    };
    const int aspect = s.aspect;
    if (ImGui::BeginCombo(BbSettings::MenuText("Aspect ratio", "Соотношение сторон"),
                          aspect_label(aspect).c_str())) {
        for (int a = 0; a < BbSettings::AspectCount; ++a) {
            if (ImGui::Selectable(aspect_label(a).c_str(), a == aspect)) {
                Store(s.output_res,
                      BbSettings::PackSize(BbSettings::NearestOutput(a, BbSettings::CurrentOutput())),
                      true);
                Store(s.aspect, a, true);
            }
        }
        ImGui::EndCombo();
    }
    const auto size_label = [](BbSettings::OutputSize o) {
        return std::to_string(o.width) + " x " + std::to_string(o.height);
    };
    const auto current = BbSettings::CurrentOutput();
    if (ImGui::BeginCombo(BbSettings::MenuText("Resolution", "Разрешение"),
                          size_label(current).c_str())) {
        for (const auto& o : BbSettings::Outputs(s.aspect)) {
            if (ImGui::Selectable(size_label(o).c_str(), o == current)) {
                if (o != current) {
                    s.output_res_auto = false;
                }
                Store(s.output_res, BbSettings::PackSize(o), true);
            }
        }
        ImGui::EndCombo();
    }
    {
        const char* wm_labels[] = {
            BbSettings::MenuText("Fullscreen", "Полный экран"),
            BbSettings::MenuText("Borderless Windowed", "Окно без рамки"),
            BbSettings::MenuText("Windowed", "В окне")};
        int wm = std::clamp(s.window_mode.load(), 0, BbSettings::WindowModeCount - 1);
        if (ImGui::Combo(BbSettings::MenuText("Window mode", "Режим экрана"), &wm, wm_labels, 3)) {
            s.window_mode_chosen = true;
            Store(s.window_mode, wm, true);
        }
    }
    {
        static const int base_steps[] = {-1, 0, 15, 30, 60, 72, 75, 90, 100, 120, 144, 165, 170,
                                         180, 200, 240, 280, 300, 360, 480};
        std::vector<int> steps(std::begin(base_steps), std::end(base_steps));
        const int mon_hz = BbSettings::MonitorRefreshHz();
        if (mon_hz >= 30 && std::find(steps.begin(), steps.end(), mon_hz) == steps.end()) {
            steps.push_back(mon_hz);
            std::sort(steps.begin() + 2, steps.end());
        }
        const bool is_auto = s.fps_limit_auto.load(std::memory_order_relaxed);
        const int cur_limit = BbFrameRate::Limit();
        int index = -1;
        if (is_auto) {
            index = 0;
        } else {
            for (int i = 1; i < int(steps.size()); ++i) {
                if (steps[i] == cur_limit) {
                    index = i;
                    break;
                }
            }
        }
        const int fg_mult = BbSettings::FrameGenMultiplier(BbSettings::EffectiveFrameGen());
        const bool fg_ui = fg_mult > 1;
        auto format_fps_step = [&](int val) -> std::string {
            if (val < 0) {
                if (mon_hz >= 30) {
                    char buf[64];
                    if (fg_ui && mon_hz >= 60) {
                        const int base_hz = std::max(30, mon_hz / fg_mult);
                        std::snprintf(buf, sizeof(buf),
                                      BbSettings::MenuText("Auto (%d -> %d Hz FG)",
                                                           "Авто (%d -> %d Гц FG)"),
                                      base_hz, base_hz * fg_mult);
                    } else {
                        std::snprintf(buf, sizeof(buf),
                                      BbSettings::MenuText("Auto (%d Hz)", "Авто (%d Гц)"), mon_hz);
                    }
                    return buf;
                }
                return BbSettings::MenuText("Auto", "Авто");
            }
            if (val == 0) {
                return BbSettings::MenuText("Uncapped (Unlimited)", "Без лимита (Анлимит)");
            }
            if (fg_ui) {
                char buf[64];
                if (mon_hz >= 60 && val >= mon_hz) {
                    const int base_hz = std::max(30, val / fg_mult);
                    std::snprintf(buf, sizeof(buf), "%d -> %d FPS (FG)", base_hz, base_hz * fg_mult);
                } else {
                    std::snprintf(buf, sizeof(buf), "%d -> %d FPS (FG)", val, val * fg_mult);
                }
                return buf;
            }
            return std::to_string(val);
        };
        std::string combo_preview;
        if (index >= 0) {
            combo_preview = format_fps_step(steps[index]);
        } else {
            char buf[48];
            std::snprintf(buf, sizeof(buf),
                          BbSettings::MenuText("%d FPS (Custom)", "%d FPS (Свой)"), cur_limit);
            combo_preview = buf;
        }
        if (ImGui::BeginCombo(
                BbSettings::MenuText("Frame rate limit (F3: 30 FPS toggle)",
                                     "Лимит кадров (F3: 30 FPS вкл/выкл)"),
                combo_preview.c_str())) {
            for (int i = 0; i < int(steps.size()); ++i) {
                const std::string lbl = format_fps_step(steps[i]);
                if (ImGui::Selectable(lbl.c_str(), i == index)) {
                    if (steps[i] < 0) {
                        const int target = (mon_hz >= 30) ? mon_hz : 0;
                        s.fps_limit_auto = true;
                        Store(s.fps_limit, target, true);
                        BbFrameRate::SetLimit(target);
                    } else {
                        s.fps_limit_auto = false;
                        Store(s.fps_limit, steps[i], true);
                        BbFrameRate::SetLimit(steps[i]);
                    }
                }
            }
            ImGui::EndCombo();
        }
        int custom_fps = cur_limit;
        if (ImGui::SliderInt(BbSettings::MenuText("Custom FPS (Ctrl+click to type)",
                                                  "Точный FPS (Ctrl+клик — ввести число)"),
                             &custom_fps, 0, 5000,
                             custom_fps == 0
                                 ? BbSettings::MenuText("%d (Uncapped)", "%d (Без лимита)")
                                 : "%d FPS")) {
            if (custom_fps > 0 && custom_fps < 5) custom_fps = 5;
            s.fps_limit_auto = false;
            Store(s.fps_limit, custom_fps, true);
            BbFrameRate::SetLimit(custom_fps);
        }
        if (!fg_ui && mon_hz >= 90) {
            // Surface clean integer divisors of the active display refresh rate (e.g. 60 / 120 on
            // 120 Hz, 72 / 144 on 144 Hz) so non-VRR players avoid 3:2 / 4:3 scanout judder.
            std::string divs;
            for (int d = 4; d >= 1; --d) {
                if ((mon_hz % d) == 0) {
                    const int hz_div = mon_hz / d;
                    if (hz_div >= 60) {
                        if (!divs.empty()) divs += " / ";
                        divs += std::to_string(hz_div);
                    }
                }
            }
            if (!divs.empty()) {
                ImGui::TextDisabled(
                    BbSettings::MenuText("Smooth non-VRR caps for %d Hz: %s FPS",
                                         "Плавные лимиты без VRR для %d Гц: %s FPS"),
                    mon_hz, divs.c_str());
            }
        }
        {
            static const int bg_steps[] = {0, 15, 30, 60, 72, 75, 90, 100, 120, 144, 165, 170,
                                           180, 200, 240, 280, 300, 360, 480};
            const int cur_bg = std::max(0, s.background_fps_limit.load(std::memory_order_relaxed));
            auto fmt_bg = [&](int v) -> std::string {
                return v <= 0 ? std::string(BbSettings::MenuText("Off", "Выкл"))
                              : (std::to_string(v) + " FPS");
            };
            const std::string bg_preview = fmt_bg(cur_bg);
            if (ImGui::BeginCombo(BbSettings::MenuText("Background FPS", "Фоновый FPS"),
                                  bg_preview.c_str())) {
                for (int v : bg_steps) {
                    const std::string lbl = fmt_bg(v);
                    if (ImGui::Selectable(lbl.c_str(), v == cur_bg)) {
                        Store(s.background_fps_limit, v, true);
                        BbFrameRate::SetBackgroundLimit(v);
                    }
                }
                ImGui::EndCombo();
            }
        }
        Hint(BbSettings::MenuText(
            "Saved in bbport.ini. Auto matches your monitor Hz, 0 = uncapped, or Ctrl+click slider to type "
            "any exact target (e.g. 165, 170, 180). At 30 FPS the cinematic of Laurence does not hang.",
            "Сохраняется в bbport.ini. Авто подбирает герцовку монитора, 0 — без лимита, либо Ctrl+клик по ползунку "
            "для ввода точного числа. На 30 FPS кинематика Лоуренса не зависает."));
    }
    {
        const char* vs_labels[] = {
            BbSettings::MenuText("Fast (Default)", "Быстрый (по умолч.)"),
            BbSettings::MenuText("On (VSync)", "Вкл (VSync)"),
            BbSettings::MenuText("Off (G-Sync / FreeSync)", "Выкл (G-Sync / FreeSync)")};
        int vs = std::clamp(s.vsync_mode.load(), 0, BbSettings::VsyncModeCount - 1);
        if (ImGui::Combo(BbSettings::MenuText("VSync", "Вертикальная синхронизация"), &vs,
                         vs_labels, 3)) {
            s.vsync_mode_chosen = true;
            Store(s.vsync_mode, vs, true);
            s.swapchain_generation.fetch_add(1, std::memory_order_relaxed);
        }
    }
    {
        const int ll_backend = s.low_latency_backend.load(std::memory_order_relaxed);
        if (ll_backend == BbSettings::LowLatencyBackendNvReflex) {
            const bool fg_forces_reflex =
                BbSettings::IsDlssFrameGen(BbSettings::EffectiveFrameGen());
            int eff_ll = Vulkan::LowLatency::EffectiveMode(
                ll_backend, s.low_latency.load(std::memory_order_relaxed));
            if (fg_forces_reflex) {
                const char* ll_fg_labels[] = {
                    BbSettings::MenuText("On (Required by DLSS FG)", "Вкл (нужно для DLSS FG)"),
                    BbSettings::MenuText("On + Boost", "Вкл + Boost")};
                int ll_idx = (eff_ll == BbSettings::LowLatencyBoost) ? 1 : 0;
                if (ImGui::Combo(BbSettings::MenuText("NVIDIA Reflex", "NVIDIA Reflex"), &ll_idx,
                                 ll_fg_labels, 2)) {
                    const int next_ll =
                        (ll_idx == 1) ? BbSettings::LowLatencyBoost : BbSettings::LowLatencyOn;
                    Store(s.low_latency, next_ll, true);
                    BbSettings::Save();
                    Vulkan::LowLatency::SyncModeIfChanged();
                    BbSysInfo::LogSettingsIfChanged();
                }
            } else {
                const char* ll_labels[] = {
                    BbSettings::MenuText("Off", "Выкл"),
                    BbSettings::MenuText("On", "Вкл"),
                    BbSettings::MenuText("On + Boost", "Вкл + Boost")};
                int ll = std::clamp(s.low_latency.load(std::memory_order_relaxed), 0,
                                    BbSettings::LowLatencyCount - 1);
                if (ImGui::Combo(BbSettings::MenuText("NVIDIA Reflex", "NVIDIA Reflex"), &ll,
                                 ll_labels, 3)) {
                    Store(s.low_latency, ll, true);
                    BbSettings::Save();
                    Vulkan::LowLatency::SyncModeIfChanged();
                    BbSysInfo::LogSettingsIfChanged();
                }
            }
            const std::uint32_t pc_us =
                BbStats::reflex_pc_latency_us.load(std::memory_order_relaxed);
            if (eff_ll != BbSettings::LowLatencyOff && pc_us > 0) {
                ImGui::SameLine();
                ImGui::TextDisabled("(%.1f ms PC)", double(pc_us) / 1000.0);
            }
        } else if (ll_backend == BbSettings::LowLatencyBackendAmdAntiLag) {
            const char* ll_labels[] = {
                BbSettings::MenuText("Off", "Выкл"),
                BbSettings::MenuText("On", "Вкл")};
            int ll =
                s.low_latency.load(std::memory_order_relaxed) != BbSettings::LowLatencyOff ? 1 : 0;
            if (ImGui::Combo(BbSettings::MenuText("AMD Anti-Lag 2", "AMD Anti-Lag 2"), &ll,
                             ll_labels, 2)) {
                Store(s.low_latency, ll, true);
                BbSettings::Save();
                Vulkan::LowLatency::SyncModeIfChanged();
                BbSysInfo::LogSettingsIfChanged();
            }
            if (ll != 0) {
                if (Vulkan::LowLatency::IsAmdWatchdogPaused()) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("%s", BbSettings::MenuText("(Paused: driver stall)",
                                                                   "(Пауза: задержка драйвера)"));
                } else if (Vulkan::LowLatency::IsAmdFrameGenAutoPaused()) {
                    ImGui::SameLine();
                    ImGui::TextDisabled(
                        "%s", BbSettings::MenuText("(Auto-Off while Frame Gen active)",
                                                   "(Авто-выкл при генерации кадров)"));
                } else if (Vulkan::LowLatency::IsAmdCappedAutoPaused()) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("%s", BbSettings::MenuText("(Auto-Off while FPS capped)",
                                                                   "(Авто-выкл при лимите FPS)"));
                }
            }
        } else {
            ImGui::BeginDisabled(true);
            const char* unavail = BbSettings::MenuText("Unavailable", "Недоступно");
            int zero = 0;
            ImGui::Combo(BbSettings::MenuText("Low Latency", "Низкая задержка"), &zero, &unavail, 1);
            ImGui::EndDisabled();
        }
    }
    Hint(BbSettings::MenuText(
        "The output frame, UI, and 3D G-Buffer resolution update on the next frame boundary "
        "(full Yebis2 post-FX buffer reallocation applies on restart). Another aspect ratio "
        "widens the view while keeping UI anchored to screen edges.",
        "Размер кадра, интерфейса и 3D G-Buffer меняется на следующем кадре (полное "
        "перевыделение буферов постобработки Yebis2 — после перезапуска). Другое соотношение "
        "сторон расширяет обзор, оставляя интерфейс у краёв экрана."));
    if (Checkbox(BbSettings::MenuText("Native HDR10 Output (Rec.2020 ST.2084 PQ)",
                                      "Настоящий HDR10 вывод (Rec.2020 ST.2084 PQ)"),
                 s.hdr_output)) {
        s.swapchain_generation.fetch_add(1, std::memory_order_relaxed);
    }
    Hint(BbSettings::MenuText(
        "Switches the Vulkan swapchain live to 10-bit HDR10 (ST.2084 PQ) with BT.2390 highlight "
        "roll-off for torches, bonfires, and moonlight. Requires HDR enabled in OS display settings.",
        "Переключает Vulkan swapchain на лету в 10-битный HDR10 (ST.2084 PQ) с плавным BT.2390 "
        "расширением яркости факелов, костров и луны. Для эффекта включи HDR в настройках ОС."));
    if (s.hdr_output.load(std::memory_order_relaxed)) {
        ImGui::Indent(16.0f);
        if (s.hdr_swapchain_active.load(std::memory_order_relaxed)) {
            ImGui::TextColored(
                ImVec4(0.45f, 0.92f, 0.55f, 1.0f), "%s",
                s.hdr_native.load(std::memory_order_relaxed)
                    ? BbSettings::MenuText("Active: 10-bit ST.2084 PQ (True 16-bit Pre-Tonemap FP16)",
                                           "Активно: 10-бит ST.2084 PQ (настоящий 16-бит FP16)")
                    : BbSettings::MenuText("Active: 10-bit ST.2084 PQ (ITMO Highlight Expansion)",
                                           "Активно: 10-бит ST.2084 PQ (ITMO расширение)"));
        } else {
            ImGui::TextColored(
                ImVec4(1.0f, 0.72f, 0.30f, 1.0f), "%s",
                BbSettings::MenuText(
                    "HDR10 swapchain not advertised by display (enable HDR in OS / Wayland)",
                    "Дисплей не отдал HDR10 swapchain (включи HDR в настройках ОС / Wayland)"));
        }
        Checkbox(BbSettings::MenuText("Pre-Tonemap Native HDR10 (16-bit FP16)",
                                      "Нативный Pre-Tonemap HDR10 (16-бит FP16)"),
                 s.hdr_native);
        Hint(BbSettings::MenuText(
            "Captures true unclipped 16-bit FP16 scene radiance & bloom before tonemapping across "
            "all AA modes (FXAA/SMAA/TAA/FSR/DLSS), preserving fiery colors and locking HUD to Paper White.",
            "Захватывает настоящий 16-битный линейный свет и блум до тонмаппинга при любом сглаживании "
            "(FXAA/SMAA/TAA/FSR/DLSS), сохраняя цвет огня и фиксируя интерфейс на Paper White."));
        const float os_peak = s.display_hdr_peak_nits.load(std::memory_order_relaxed);
        bool peak_auto = !s.hdr_peak_chosen.load(std::memory_order_relaxed);
        if (ImGui::Checkbox(BbSettings::MenuText("Auto Peak Brightness from Display",
                                                 "Авто пиковая яркость дисплея"),
                            &peak_auto)) {
            s.hdr_peak_chosen.store(!peak_auto, std::memory_order_relaxed);
            if (peak_auto) {
                const float auto_peak = (os_peak >= 300.0f && os_peak <= 4000.0f)
                                            ? (std::round(os_peak / 10.0f) * 10.0f)
                                            : 1000.0f;
                s.hdr_peak_nits.store(std::clamp(auto_peak, 300.0f, 4000.0f),
                                      std::memory_order_relaxed);
            }
            BbSettings::Save();
        }
        if (os_peak >= 300.0f) {
            ImGui::SameLine();
            ImGui::TextDisabled(BbSettings::MenuText("(Display: %.0f nits)", "(Экран: %.0f нит)"),
                                double(os_peak));
        }
        float peak_nits = s.hdr_peak_nits.load(std::memory_order_relaxed);
        ImGui::SetNextItemWidth(220.0f * base_scale);
        if (ImGui::SliderFloat(
                BbSettings::MenuText("Peak Brightness (nits)", "Пиковая яркость (нит)"),
                &peak_nits, 300.0f, 4000.0f, "%.0f nit")) {
            peak_nits = std::round(std::clamp(peak_nits, 300.0f, 4000.0f) / 10.0f) * 10.0f;
            s.hdr_peak_nits.store(peak_nits, std::memory_order_relaxed);
            s.hdr_peak_chosen.store(true, std::memory_order_relaxed);
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            BbSettings::Save();
        }
        float paper_white = s.hdr_paper_white.load(std::memory_order_relaxed);
        ImGui::SetNextItemWidth(220.0f * base_scale);
        if (ImGui::SliderFloat(
                BbSettings::MenuText("HDR Paper White (nits)", "Базовый белый HDR (нит)"),
                &paper_white, 80.0f, 500.0f, "%.0f nit")) {
            paper_white = std::round(std::clamp(paper_white, 80.0f, 500.0f) / 10.0f) * 10.0f;
            s.hdr_paper_white.store(paper_white, std::memory_order_relaxed);
            s.hdr_paper_white_chosen.store(true, std::memory_order_relaxed);
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            BbSettings::Save();
        }
        float ui_nits = s.hdr_ui_nits.load(std::memory_order_relaxed);
        ImGui::SetNextItemWidth(220.0f * base_scale);
        if (ImGui::SliderFloat(
                BbSettings::MenuText("HDR UI Brightness (nits)", "Яркость интерфейса HDR (нит)"),
                &ui_nits, 80.0f, 500.0f, "%.0f nit")) {
            ui_nits = std::round(std::clamp(ui_nits, 80.0f, 500.0f) / 10.0f) * 10.0f;
            s.hdr_ui_nits.store(ui_nits, std::memory_order_relaxed);
            s.hdr_ui_nits_chosen.store(true, std::memory_order_relaxed);
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            BbSettings::Save();
        }
        float hi_boost_pct =
            std::round(std::clamp(s.hdr_highlight_boost.load(std::memory_order_relaxed), 0.0f, 1.5f) *
                       100.0f);
        ImGui::SetNextItemWidth(220.0f * base_scale);
        if (ImGui::SliderFloat(
                BbSettings::MenuText("Highlight Boost", "Усиление ярких огней"),
                &hi_boost_pct, 0.0f, 150.0f, "%.0f%%")) {
            s.hdr_highlight_boost.store(std::clamp(hi_boost_pct / 100.0f, 0.0f, 1.5f),
                                        std::memory_order_relaxed);
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            BbSettings::Save();
        }
        Hint(BbSettings::MenuText(
            "Boosts torches, bonfires, candles, and moonlight into your display's peak HDR headroom "
            "without brightening dark shadows or UI (0% = reference, 100% = High, 140% = Max).",
            "Усиливает факелы, костры, свечи и луну до пиковой яркости экрана, не высветляя тени и "
            "интерфейс (0% = эталон, 100% = Высокое, 140% = Макс)."));
        if (s.hdr_native.load(std::memory_order_relaxed)) {
            float color_pres = s.hdr_color_preserve.load(std::memory_order_relaxed);
            ImGui::SetNextItemWidth(220.0f * base_scale);
            if (ImGui::SliderFloat(
                    BbSettings::MenuText("Highlight Color Preservation",
                                         "Насыщенность ярких огней"),
                    &color_pres, 0.0f, 1.0f, "%.2f")) {
                s.hdr_color_preserve.store(std::clamp(color_pres, 0.0f, 1.0f),
                                           std::memory_order_relaxed);
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) {
                BbSettings::Save();
            }
        }
        bool hdr_cmp = s.hdr_compare.load(std::memory_order_relaxed);
        if (ImGui::Checkbox(BbSettings::MenuText("Compare Split: SDR | HDR",
                                                 "Сравнение: SDR | HDR"),
                            &hdr_cmp)) {
            s.hdr_compare.store(hdr_cmp, std::memory_order_relaxed);
        }
        ImGui::SameLine();
        bool hdr_dbg = s.hdr_debug.load(std::memory_order_relaxed);
        if (ImGui::Checkbox(BbSettings::MenuText("Nit Heatmap (Debug)",
                                                 "Карта нитов (Отладка)"),
                            &hdr_dbg)) {
            s.hdr_debug.store(hdr_dbg, std::memory_order_relaxed);
        }
        ImGui::Unindent(16.0f);
    }
    Checkbox(BbSettings::MenuText("True Black / OLED Contrast De-Haze & Vibrance",
                                  "Глубокий чёрный (True Black / OLED), анти-дымка и сочность"),
             s.true_black_hdr);
    Hint(BbSettings::MenuText(
        "Removes the 2015 PS4 LCD washed-out black floor (~1.1% grey haze) after 3D LUT color "
        "grading with a smooth toe curve and subtle blood/gold vibrance boost.",
        "Убирает серую пелену (~1.1% подъём чёрного под LCD 2015 года) после цветокоррекции "
        "3D LUT с мягкой S-кривой контраста и подчёркиванием оттенков крови и огня."));
    {
        bool restart = BbSettings::ResolutionNeedsRestart();
        for (int e = 0; e < BbSettings::EffectCount; ++e) {
            restart |= !BbSettings::IsHotEffect(e) && s.effects[e] != s.startup_effects[e];
        }
        if (restart) {
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%s",
                               BbSettings::MenuText("Changes apply after restarting the game",
                                                    "Изменения применятся после перезапуска игры"));
            if (ImGui::Button(BbSettings::MenuText("Apply and restart game",
                                                   "Применить и перезапустить игру"))) {
                BbSettings::Save();
                runtime_restart();
            }
        }
    }

}

void DrawAntiAliasingAndUpscalerSection(BbSettings::Values& s) {
    ImGui::SeparatorText(
        BbSettings::MenuText("Anti-Aliasing & Upscaler", "Сглаживание и апскейлер"));
    {
        const char* aa_labels[] = {
            BbSettings::MenuText("Off", "Выкл"),
            BbSettings::MenuText("FXAA (Subpixel AA)", "FXAA (Субпиксельное сглаживание)"),
            BbSettings::MenuText("TAA (Temporal AA)", "TAA (Темпоральное сглаживание)"),
            BbSettings::MenuText("DLAA 4 (DLSS 4 Transformer 100%)",
                                 "DLAA 4 (DLSS 4 Трансформер 100%)"),
            BbSettings::MenuText("DLAA 3 (DLSS 3.7 CNN Fast 100%)",
                                 "DLAA 3 (DLSS 3.7 CNN Быстрый 100%)"),
            BbSettings::MenuText("SMAA 1x (Subpixel Morphological AA Ultra)",
                                 "SMAA 1x (Морфологическое сглаживание Ultra)"),
            BbSettings::MenuText("SMAA T2x (Morphological + Temporal 2x)",
                                 "SMAA T2x (Морфологическое + темпоральное 2x)")};
        const int aa_mode = std::clamp(s.aa_mode.load(), 0, BbSettings::AaCount - 1);
        if (ImGui::BeginCombo(BbSettings::MenuText("Anti-Aliasing", "Сглаживание"),
                              aa_labels[aa_mode])) {
            for (int i = 0; i < BbSettings::AaCount; ++i) {
                const bool supported =
                    (i == BbSettings::AaDlaa || i == BbSettings::AaDlaaCnn) ? s.dlss_supported.load()
                                                                            : true;
                ImGui::BeginDisabled(!supported);
                if (ImGui::Selectable(aa_labels[i], i == aa_mode)) {
                    s.aa_mode_chosen = true;
                    Store(s.aa_mode, i, true);
                    Store(s.effects[4], i == BbSettings::AaFxaa, true);
                    BbGuestHooks::ApplyGameEffects();
                }
                ImGui::EndDisabled();
            }
            ImGui::EndCombo();
        }
    }
    const char* upscalers[] = {
        BbSettings::MenuText("Off (Native 100%)", "Выключен (Native 100%)"),
        "FSR 3.1",
        "FSR 4 (INT8)",
        "FSR 4.1.1",
        BbSettings::MenuText("TAA (native anti-aliasing)", "TAA (нативное сглаживание)"),
        "DLSS (NVIDIA RTX)"};
    static_assert(sizeof(upscalers) / sizeof(upscalers[0]) == BbSettings::UpscalerCount);
    int upscaler = s.upscaler;
    const char* active_upscaler_label =
        upscaler == BbSettings::UpscalerTaa ? upscalers[BbSettings::UpscalerOff] : upscalers[upscaler];
    if (ImGui::BeginCombo(BbSettings::MenuText("Upscaler", "Апскейлер"), active_upscaler_label)) {
        for (int i = 0; i < BbSettings::UpscalerCount; ++i) {
            if (i == BbSettings::UpscalerTaa) continue;
            const bool supported = i == BbSettings::UpscalerFsr4     ? s.fsr4_supported.load()
                                   : i == BbSettings::UpscalerFsr411 ? s.fsr411_supported.load()
                                   : i == BbSettings::UpscalerDlss   ? s.dlss_supported.load()
                                                                     : true;
            ImGui::BeginDisabled(!supported);
            if (ImGui::Selectable(upscalers[i], i == upscaler)) {
                Store(s.upscaler, i, true);
                BbGuestHooks::ApplyGameEffects();
            }
            ImGui::EndDisabled();
            if (!supported) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("— not supported by this GPU",
                                                               "— не поддерживается видеокартой"));
            }
        }
        ImGui::EndCombo();
    }
    if (s.upscaler == BbSettings::UpscalerDlss) {
        Hint(BbSettings::MenuText(
            "NVIDIA DLSS Super Resolution (RTX GPUs; Native AA is DLAA). Needs the DLSS bridge "
            "and NVIDIA's library next to the game; otherwise FSR 3.1 is used.",
            "NVIDIA DLSS Super Resolution (видеокарты RTX; Native AA — это DLAA). Нужны мост DLSS "
            "и библиотека NVIDIA рядом с игрой; без них используется FSR 3.1."));
        const char* dlss_models[] = {
            BbSettings::MenuText("DLSS 4.5 (2nd-Gen Transformer — Preset M)",
                                 "DLSS 4.5 (Трансформер 2-го пок. — Preset M)"),
            BbSettings::MenuText("DLSS 4.5 (2nd-Gen Transformer Ultra — Preset L)",
                                 "DLSS 4.5 (Трансформер 2-го пок. Ultra — Preset L)"),
            BbSettings::MenuText("DLSS 4.0 (Vision Transformer — Preset K)",
                                 "DLSS 4.0 (Vision Transformer — Preset K)"),
            BbSettings::MenuText("DLSS 3.7 (Fast CNN / Low Load — Preset F)",
                                 "DLSS 3.7 (Быстрый CNN / Низкая нагрузка — Preset F)"),
            BbSettings::MenuText("DLSS (Driver Default / Auto Preset)",
                                 "DLSS (Авто пресет драйвера)")};
        const int cur_dlss_p = s.dlss_preset.load();
        int dlss_model_idx = cur_dlss_p == 13                       ? 0
                             : cur_dlss_p == 12                     ? 1
                             : (cur_dlss_p == 6 || cur_dlss_p == 5) ? 3
                             : cur_dlss_p == 0                      ? 4
                                                                    : 2;
        if (ImGui::Combo(BbSettings::MenuText("DLSS Model", "Модель DLSS"), &dlss_model_idx,
                         dlss_models, 5)) {
            const int new_p = dlss_model_idx == 0   ? 13
                              : dlss_model_idx == 1 ? 12
                              : dlss_model_idx == 2 ? 11
                              : dlss_model_idx == 3 ? 6
                                                    : 0;
            Store(s.dlss_preset, new_p, true);
        }
    }
    const auto problem_text = [](const char* text) {
        ImGui::PushTextWrapPos();
        ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "%s", text);
        ImGui::PopTextWrapPos();
    };
    if (const char* problem = s.dlss_problem.load();
        problem && s.upscaler == BbSettings::UpscalerDlss) {
        char line[192];
        std::snprintf(line, sizeof(line), "DLSS: %s", problem);
        problem_text(line);
    }
    if (const char* problem = s.fsr4_problem.load()) {
        char line[192];
        std::snprintf(line, sizeof(line),
                      BbSettings::MenuText("FSR 4 unavailable: %s", "FSR 4 недоступен: %s"),
                      problem);
        problem_text(line);
        if (!BbSettings::IsFsr4(s.upscaler)) {
            ImGui::PushTextWrapPos();
            ImGui::TextUnformatted(BbSettings::MenuText(
                "The mode selected above is active. You can select FSR 4 again.",
                "Активен режим, выбранный выше. FSR 4 можно выбрать снова."));
            ImGui::PopTextWrapPos();
        }
    }
    if (BbSettings::IsFsr4(s.upscaler)) {
        if (s.upscaler == BbSettings::UpscalerFsr411) {
            Hint(BbSettings::MenuText(
                "FSR 4.1.1: the model from AMD's 4.1.1 DLL, reproduced in Vulkan (output matches "
                "the DLL). Assets are built from your DLL in the launcher.",
                "FSR 4.1.1: модель из DLL AMD 4.1.1, воспроизведённая в Vulkan (результат совпадает "
                "с DLL). Ассеты собираются из вашей DLL в лаунчере."));
        } else {
            Hint(BbSettings::MenuText(
                "FSR 4 in INT8 mode (v07 model from AMD FidelityFX SDK sources). Higher quality "
                "than FSR 3.1, but the pass is more demanding. Changing the preset rebuilds the "
                "model (a brief pause).",
                "FSR 4 в режиме INT8 (модель v07 из исходников AMD FidelityFX SDK). Качество выше, "
                "чем у FSR 3.1, но проход тяжелее. Смена пресета пересобирает модель (короткая "
                "пауза)."));
        }
        Checkbox(BbSettings::MenuText("FSR 4: auto exposure", "FSR 4: авто-экспозиция"),
                 s.fsr4_auto_exposure);
        Checkbox(BbSettings::MenuText("FSR 4: invert jitter sign", "FSR 4: обратный знак jitter"),
                 s.fsr4_invert_jitter);
        Hint(BbSettings::MenuText(
            "For diagnosing ghosting: the FSR 4 network normalizes color by exposure and uses "
            "it to decide when to discard previous frames. Changes apply immediately, without a "
            "restart.",
            "Проверка при гостинге: сеть FSR 4 нормирует цвет по экспозиции и по ней решает, "
            "когда отбросить прошлые кадры. Меняются сразу, без перезапуска."));
    }
    const bool upscaler_on =
        s.upscaler != BbSettings::UpscalerOff && s.upscaler != BbSettings::UpscalerTaa;
    ImGui::BeginDisabled(!upscaler_on);
    int preset = s.preset.load();
    char preset_label[64];
    std::snprintf(preset_label, sizeof(preset_label), "%s (x%.1f)", BbSettings::PresetName(preset),
                  BbSettings::PresetScale(preset));
    if (ImGui::BeginCombo(BbSettings::MenuText("Preset", "Пресет"), preset_label)) {
        for (int i = 0; i < BbSettings::PresetCount; ++i) {
            char label[64];
            const float scale = BbSettings::PresetScale(i);
            const auto output = BbSettings::CurrentOutput();
            std::snprintf(
                label, sizeof(label),
                BbSettings::MenuText("%s (x%.1f, render %dx%d)", "%s (x%.1f, рендер %dx%d)"),
                BbSettings::PresetName(i), scale, int(std::lround(output.width / scale / 2) * 2),
                int(std::lround(output.height / scale / 2) * 2));
            if (ImGui::Selectable(label, i == preset)) {
                Store(s.preset, i, true);
            }
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled(); // preset only applies when an upscaler (DLSS/FSR) is active
    ImGui::Text(
        BbSettings::MenuText("Active scene render: %d x %d", "Активный рендер сцены: %d x %d"),
        s.active_render_width.load(), s.active_render_height.load());
    Hint(BbSettings::MenuText(
        "Native AA: the upscaler acts as anti-aliasing. Other presets reduce the 3D G-Buffer and "
        "deferred lighting resolution immediately on the next frame (full Yebis2 post-FX rebuild "
        "applies on game restart).",
        "Native AA: апскейлер работает как сглаживание. Остальные пресеты уменьшают разрешение "
        "3D G-Buffer и освещения со следующего кадра (полная перестройка постобработки Yebis2 — "
        "после перезапуска)."));
    Checkbox(BbSettings::MenuText("Sharpening (RCAS)", "Резкость (RCAS)"), s.sharpen);
    ImGui::BeginDisabled(!s.sharpen);
    Slider(BbSettings::MenuText("Sharpness", "Сила резкости"), s.sharpness, 0.0f, 2.0f);
    Hint(BbSettings::MenuText(
        "Up to 1: the upscaler's own sharpening (RCAS). Above 1 adds another RCAS pass. "
        "Ctrl+click the slider to enter an exact value.",
        "До 1 — резкость самого апскейлера (RCAS). Выше 1 добавляется ещё один проход RCAS. "
        "Ctrl+клик по ползунку — ввести точное значение."));
    ImGui::EndDisabled();
    {
        const float cur_mb = s.upscaler_mip_bias.load(std::memory_order_relaxed);
        static constexpr float mb_vals[] = {
            BbSettings::Values::UpscalerMipBiasAuto, 0.0f, -0.5f, -1.0f, -1.5f, -2.0f,
        };
        const char* mb_labels[] = {
            BbSettings::MenuText("Auto (Recommended)", "Авто (рекомендуется)"),
            BbSettings::MenuText("0.00 (Soft)", "0.00 (мягко)"),
            BbSettings::MenuText("-0.50 (Balanced)", "-0.50 (баланс)"),
            BbSettings::MenuText("-1.00 (Sharp — DLSS/FSR Rec.)", "-1.00 (чётко — рек. DLSS/FSR)"),
            BbSettings::MenuText("-1.50 (Extra Sharp)", "-1.50 (очень чётко)"),
            BbSettings::MenuText("-2.00 (Maximum)", "-2.00 (максимум)"),
        };
        int mb_idx = 0;
        if (!BbSettings::IsUpscalerMipBiasAuto(cur_mb)) {
            const float q = BbSettings::QuantizeUpscalerMipBias(cur_mb);
            mb_idx = q >= -0.25f   ? 1
                     : q >= -0.75f ? 2
                     : q >= -1.25f ? 3
                     : q >= -1.75f ? 4
                                   : 5;
        }
        if (ImGui::Combo(BbSettings::MenuText("Texture Mip Bias", "Mip Bias текстур"), &mb_idx,
                         mb_labels, 6)) {
            Store(s.upscaler_mip_bias, mb_vals[mb_idx], true);
        }
        Hint(BbSettings::MenuText(
            "Extra negative LOD bias on scene textures under DLSS/FSR at zero GPU cost. Auto uses "
            "-1.0 on DLSS/FSR 4 and -0.5 on FSR 3.1 while upscaling (0.0 at Native AA). Applies live.",
            "Дополнительный отрицательный LOD bias для текстур сцены при DLSS/FSR без нагрузки на GPU. "
            "Авто: -1.0 для DLSS/FSR 4 и -0.5 для FSR 3.1 при апскейле (0.0 для Native AA). Применяется сразу."));
    }
    // Frame Generation (FSR 3.1 2x/3x/4x on any GPU; NVIDIA DLSS-G 2x on RTX 40+, 3x/4x on RTX 50+).
    {
        const bool is_ru = s.menu_language.load(std::memory_order_relaxed) ==
                           BbSettings::MenuLanguage::Russian;
        const bool fsr_sup = s.frame_generation_supported.load(std::memory_order_relaxed);
        const bool dlssg_sup = s.dlssg_supported.load(std::memory_order_relaxed);
        const int max_multi = std::max(0, s.dlssg_max_multi_frame.load(std::memory_order_relaxed));
        std::vector<int> modes = {BbSettings::FrameGenOff};
        if (fsr_sup) {
            modes.push_back(BbSettings::FrameGenFsr3);
            modes.push_back(BbSettings::FrameGenFsr3_3x);
            modes.push_back(BbSettings::FrameGenFsr3_4x);
        }
        if (dlssg_sup) {
            modes.push_back(BbSettings::FrameGenDlss2x);
            if (max_multi >= 2) modes.push_back(BbSettings::FrameGenDlss3x);
            if (max_multi >= 3) modes.push_back(BbSettings::FrameGenDlss4x);
        }
        std::vector<const char*> fg_labels;
        fg_labels.reserve(modes.size());
        const int eff = BbSettings::EffectiveFrameGen();
        int fg_idx = 0;
        for (int i = 0; i < int(modes.size()); ++i) {
            fg_labels.push_back(BbSettings::FrameGenLabel(modes[i], is_ru));
            if (modes[i] == eff) fg_idx = i;
        }
        const bool any_fg_sup = modes.size() > 1;
        ImGui::BeginDisabled(!any_fg_sup);
        if (ImGui::Combo(BbSettings::MenuText("Frame Generation", "Генерация кадров"), &fg_idx,
                         fg_labels.data(), int(fg_labels.size()))) {
            const int chosen = modes[std::clamp(fg_idx, 0, int(modes.size()) - 1)];
            Store(s.frame_generation, chosen, true);
            if (BbSettings::IsDlssFrameGen(chosen) &&
                s.low_latency_backend.load(std::memory_order_relaxed) ==
                    BbSettings::LowLatencyBackendNvReflex &&
                s.low_latency.load(std::memory_order_relaxed) == BbSettings::LowLatencyOff) {
                Store(s.low_latency, int(BbSettings::LowLatencyOn), true);
            }
            BbGuestHooks::ApplyGameEffects();
            BbSettings::Save();
            Vulkan::LowLatency::SyncModeIfChanged();
            BbSysInfo::LogSettingsIfChanged();
        }
        ImGui::EndDisabled();
        if (!any_fg_sup) {
            if (const char* problem = s.frame_generation_problem.load(std::memory_order_relaxed)) {
                Hint(problem);
            } else if (const char* dproblem = s.dlssg_problem.load(std::memory_order_relaxed)) {
                Hint(dproblem);
            }
        } else {
            Hint(BbSettings::MenuText(
                "Generates smooth intermediate frames (FSR 3.1 2x/3x/4x on any GPU; NVIDIA DLSS "
                "2x/3x/4x on RTX 40/50+, automatically enables Reflex) with clean HUD separation. "
                "With an FPS limit, base FPS automatically targets Limit / Multiplier.",
                "Создаёт промежуточные кадры (FSR 3.1 2x/3x/4x на любой GPU; NVIDIA DLSS 2x/3x/4x "
                "на RTX 40/50+, автоматически включает Reflex) с чистым HUD. При лимите FPS база "
                "автоматически подбирается как Лимит / Множитель."));
        }
    }
    Checkbox(BbSettings::MenuText("Subpixel jitter", "Субпиксельный сдвиг (jitter)"), s.jitter);
    Hint(BbSettings::MenuText(
        "Each frame shifts the scene by a fraction of a pixel, letting the upscaler reconstruct "
        "more detail from multiple frames. Without it, only history-based anti-aliasing remains.",
        "Каждый кадр сцена сдвигается на долю пикселя, и апскейлер собирает из нескольких "
        "кадров больше деталей. Без него получается только сглаживание по истории."));
    {
        const bool temporal_needed = BbSettings::TemporalMotionNeeded();
        const bool debug_motion =
            s.debug_view.load(std::memory_order_relaxed) == BbSettings::DebugMotion;
        const u8 om_sup = s.object_motion_support_state.load(std::memory_order_relaxed);
        const bool om_unsupported = (om_sup == 1u);
        ImGui::BeginDisabled(om_unsupported || (!temporal_needed && !debug_motion));
        bool om_val = s.object_motion.load(std::memory_order_relaxed);
        if (ImGui::Checkbox(
                BbSettings::MenuText("Character motion vectors", "Векторы движения персонажей"),
                &om_val)) {
            s.object_motion.store(om_val, std::memory_order_relaxed);
            s.object_motion_chosen.store(true, std::memory_order_relaxed);
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
        }
        ImGui::EndDisabled();
        if (om_unsupported) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.30f, 1.0f), "%s",
                               BbSettings::MenuText("[unsupported]", "[не поддерживается]"));
        } else if (!temporal_needed && !debug_motion) {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", BbSettings::MenuText(
                                          "[dormant on FXAA/SMAA/Off]",
                                          "[неактивно при FXAA/SMAA/Выкл]"));
        } else if (om_val) {
            ImGui::SameLine();
            ImGui::TextColored(ImVec4(0.35f, 0.95f, 0.45f, 1.0f), "%s",
                               BbSettings::MenuText("[active]", "[активно]"));
        }
        Hint(BbSettings::MenuText(
            "Accurate motion vectors for characters, cloaks, and weapons to eliminate ghosting "
            "in DLSS, DLAA, FSR, TAA, SMAA T2x, and Frame Generation. Applies live (dormant with "
            "0 MB VRAM on FXAA / SMAA 1x / Off; Off saves ~130 MB VRAM).",
            "Точные векторы движения персонажей, плащей и оружия без шлейфов в DLSS, DLAA, FSR, "
            "TAA, SMAA T2x и генерации кадров. Применяется сразу (неактивно и 0 МБ VRAM при "
            "FXAA / SMAA 1x / Выкл; Выкл экономит ~130 МБ VRAM)."));

        const int eff_up = BbSettings::EffectiveUpscaler();
        const bool reactive_supported =
            eff_up == BbSettings::UpscalerFsr3 || BbSettings::IsFsr4(eff_up) ||
            eff_up == BbSettings::UpscalerTaa;
        if (reactive_supported) {
            Checkbox(BbSettings::MenuText("Reactive mask: Enable mask",
                                          "Маска реактивности: Включить маску"),
                     s.reactive);
            Hint(BbSettings::IsFsr4(eff_up)
                     ? BbSettings::MenuText(
                           "Marks transparent effects (haze, light, water, particles). FSR 4 takes no "
                           "mask itself: its output is blended with the current frame there, so the "
                           "effects do not drag previous frames along.",
                           "Помечает прозрачные эффекты (дымку, свет, воду, частицы). FSR 4 сам маску не "
                           "принимает: там его результат смешивается с текущим кадром, и эффекты не "
                           "тянут за собой прошлые кадры.")
                     : BbSettings::MenuText(
                           "Marks transparent effects (particles, haze) so the upscaler relies less on "
                           "previous frames. Reduces trails behind effects, but shimmering returns "
                           "underneath them.",
                           "Помечает прозрачные эффекты (частицы, дымку), чтобы апскейлер меньше "
                           "опирался на прошлые кадры. Меньше шлейфов за эффектами, но под ними "
                           "возвращается дрожание."));
            ImGui::BeginDisabled(!s.reactive);
            ImGui::Indent(16.0f);
            Slider(BbSettings::MenuText("Scale", "Масштаб"), s.reactive_scale, 0.0f, 4.0f);
            Slider(BbSettings::MenuText("Threshold", "Порог"), s.reactive_threshold, 0.0f, 1.0f);
            Slider(BbSettings::MenuText("Maximum", "Максимум"), s.reactive_max, 0.0f, 1.0f);
            ImGui::Unindent(16.0f);
            ImGui::EndDisabled();
        }
    }

}

void DrawGraphicsAndQualitySection(BbSettings::Values& s) {
    ImGui::SeparatorText(BbSettings::MenuText("Graphics & Quality", "Графика и качество"));
    {
        const char* tq_labels[] = {
            BbSettings::MenuText("Default", "Стандарт"),
            BbSettings::MenuText("Medium", "Среднее"),
            BbSettings::MenuText("Low", "Низкое"),
            BbSettings::MenuText("Very Low", "Очень низкое")};
        int tq_idx = std::clamp(s.texture_quality.load(), 0, 3);
        if (ImGui::Combo(BbSettings::MenuText("Texture quality", "Качество текстур"),
                         &tq_idx, tq_labels, 4)) {
            s.texture_quality_chosen = true;
            Store(s.texture_quality, tq_idx, true);
        }
    }
    {
        const char* sq_labels[] = {
            BbSettings::MenuText("Off", "Выкл"),
            BbSettings::MenuText("Low", "Низкое"),
            BbSettings::MenuText("Default", "Стандарт"),
            BbSettings::MenuText("High", "Высокое"),
            BbSettings::MenuText("Ultra", "Ультра")};
        int sq_idx = std::clamp(s.shadow_quality.load(), 0, 4);
        if (ImGui::Combo(BbSettings::MenuText("Shadow quality", "Качество теней"),
                         &sq_idx, sq_labels, 5)) {
            const int old_sq = std::clamp(s.shadow_quality.load(), 0, 4);
            if (sq_idx != old_sq || !s.shadow_quality_chosen.load()) {
                s.shadow_quality = sq_idx;
                s.shadow_quality_chosen = true;
                BbGuestHooks::ApplyGameEffects();
                BbSettings::Save();
                BbSysInfo::LogSettingsIfChanged();
            }
        }
        Hint(BbSettings::MenuText(
            "Controls sun/moon CSM resolution (Off / 1K / 4K / 6K / 8K) and local dynamic shadow budget. "
            "Off disables all shadows (both CSM and dynamic lights); Ambient Occlusion (VBAO / XeGTAO) is configured separately.",
            "Управляет разрешением теней солнца/луны (Выкл / 1K / 4K / 6K / 8K) и бюджетом локальных теней. "
            "«Выкл» отключает все тени (и солнце/луну, и динамические источники); затенение AO (VBAO / XeGTAO) настраивается отдельно."));
    }
    {
        const char* aniso_labels[] = {
            BbSettings::MenuText("Off", "Выкл"),
            BbSettings::MenuText("4x (Medium)", "4x (Средняя)"),
            BbSettings::MenuText("8x (High)", "8x (Высокая)"),
            BbSettings::MenuText("16x (Ultra)", "16x (Ультра)")};
        static constexpr int aniso_values[] = {1, 4, 8, 16};
        const int cur_aniso = s.anisotropic.load();
        int aniso_idx = cur_aniso >= 16 ? 3 : cur_aniso >= 8 ? 2 : cur_aniso >= 4 ? 1 : 0;
        if (ImGui::Combo(BbSettings::MenuText("Anisotropic filtering", "Анизотропная фильтрация"),
                         &aniso_idx, aniso_labels, 4)) {
            Store(s.anisotropic, aniso_values[aniso_idx], true);
        }
    }
    {
        const char* lods[] = {BbSettings::MenuText("Highest (-2)", "Максимальная (-2)"),
                              BbSettings::MenuText("Default (0)", "Стандарт (0)"),
                              BbSettings::MenuText("Lower (1)", "Ниже (1)"),
                              BbSettings::MenuText("Lowest (2)", "Минимальная (2)")};
        static constexpr int lod_values[] = {-2, 0, 1, 2};
        int lod_index = 1;
        for (int i = 0; i < 4; ++i) {
            if (lod_values[i] == s.model_lod) lod_index = i;
        }
        if (ImGui::BeginCombo(BbSettings::MenuText("Model detail", "Детализация моделей"),
                              lods[lod_index])) {
            for (int i = 0; i < 4; ++i) {
                if (ImGui::Selectable(lods[i], i == lod_index)) {
                    Store(s.model_lod, lod_values[i], true);
                }
            }
            ImGui::EndCombo();
        }
    }
    Checkbox(BbSettings::MenuText("Smooth Distant Characters (Every Frame)",
                                  "Плавные дальние персонажи (каждый кадр)"),
             s.distant_characters_smooth);
    Hint(BbSettings::MenuText(
        "Animates all distant on-screen enemies and NPCs every frame instead of stepping at half "
        "frame rate beyond the nearest 10 characters (automatically reverts to Default in co-op / "
        "multiplayer to preserve network priority ranking).",
        "Анимирует всех дальних врагов и NPC в кадре каждый кадр вместо половинной частоты "
        "обновления дальше 10 ближайших персонажей (в коопе/мультиплеере автоматически "
        "возвращается в стандартный режим ради сетевого приоритета)."));
    Checkbox(BbSettings::MenuText("UI & Icons Super-Resolution (AI / SDF 2x-4x)",
                                  "Апскейл иконок и интерфейса (AI / SDF 2x-4x)"),
             s.ui_upscale);
    Hint(BbSettings::MenuText(
        "2x/4x GPU compute super-resolution (4x4 bilateral de-blocking, xBRZ diagonal & "
        "anisotropic Catmull-Rom reconstruction, Anime4K-style edge thinning, and SDF contour "
        "reconstruction) for the Bloodborne title logo, weapon/armor/item icons, and HUD atlases.",
        "2x/4x апскейл на видеокарте (билатеральный деблокинг 4x4, диагональная xBRZ и "
        "анизотропная реконструкция граней + векторный SDF-контур) для логотипа Bloodborne, "
        "иконок оружия/брони/предметов и атласов HUD."));
    Checkbox(BbSettings::MenuText("Smooth High-FPS UI & HUD Bars",
                                  "Плавные анимации UI и полосок HUD"),
             s.ui_interp);
    Hint(BbSettings::MenuText(
        "Interpolates 30 FPS Scaleform menu transitions, cursor glows, and boss banners "
        "(PREY SLAUGHTERED / NIGHTMARE SLAIN / YOU DIED) to full monitor refresh rate, and "
        "keeps HP/Stamina/Boss yellow damage-drain bars FPS-invariant (auto-bypassed at <= 35 FPS).",
        "Интерполирует 30 FPS анимации меню, свечения курсора и баннеров (PREY SLAUGHTERED / "
        "NIGHTMARE SLAIN / YOU DIED) до полной частоты экрана и делает скорость полосок урона "
        "HP/стамины/боссов независимой от FPS (автовыкл при <= 35 FPS)."));
    {
        const char* cloth_labels[3] = {
            BbSettings::MenuText("Classic", "Классическая"),
            BbSettings::MenuText("Native Smooth", "Плавная (любой FPS)"),
            BbSettings::MenuText("Enhanced (XPBD)", "Улучшенная (XPBD)"),
        };
        const auto cur_cloth = BbClothExp::GetMode();
        const int cloth_ui_idx = (cur_cloth == BbClothExp::ClothExpMode::XpbdEnhanced) ? 2
                               : (cur_cloth == BbClothExp::ClothExpMode::LocalFp64)    ? 1
                               : (cur_cloth == BbClothExp::ClothExpMode::Off)          ? 0
                                                                                       : -1;
        const char* cloth_preview =
            (cloth_ui_idx >= 0) ? cloth_labels[cloth_ui_idx]
                                : BbSettings::MenuText("Havok C++20 1:1 (Dev)",
                                                       "Havok C++20 1:1 (Dev)");
        if (ImGui::BeginCombo(BbSettings::MenuText("Cloth physics", "Физика ткани"),
                              cloth_preview)) {
            static constexpr int cloth_mode_map[3] = {0, 2, 3};
            for (int i = 0; i < 3; ++i) {
                if (ImGui::Selectable(cloth_labels[i], cloth_ui_idx == i)) {
                    const int m = cloth_mode_map[i];
                    BbClothExp::SetMode(static_cast<BbClothExp::ClothExpMode>(m));
                    s.cloth_exp_mode = m;
                    s.cloth_exp_chosen = true;
                    MarkDirty();
                }
            }
            ImGui::EndCombo();
        }
        Hint(BbSettings::MenuText(
            "Classic: original 30 Hz physics with pose interpolation. Native Smooth: native "
            "any-FPS Havok cloth. Enhanced (XPBD, default): full any-FPS aerodynamics and swept "
            "capsule collisions (advanced XPBD tuners live in Developer Debug).",
            "Классическая: оригинальная физика 30 Гц с интерполяцией. Плавная: нативный Havok на "
            "любом FPS. Улучшенная (XPBD, по умолч.): полная аэродинамика и точные коллизии на "
            "любом FPS (тонкие параметры XPBD — в Отладке разработчика)."));
    }

}

void DrawEffectsAndLightingSection(BbSettings::Values& s) {
    ImGui::SeparatorText(BbSettings::MenuText("Effects & Lighting", "Эффекты и освещение"));
    const bool hw_rt = s.hw_rt_available.load(std::memory_order_acquire);
    const int cur_rt_preset = BbSettings::EffectiveRtPreset();
    const bool rt_locked = BbSettings::IsRtPresetManaged();
    const bool pt_preset = BbSettings::IsPathTracingPreset();
    const char* rt_auto_preview = BbSettings::MenuText(
        BbSettings::RtPresetAutoLabel(cur_rt_preset, false),
        BbSettings::RtPresetAutoLabel(cur_rt_preset, true));
    auto rt_locked_detail = [&](char (&buf)[256], const char* active_en, const char* active_ru) -> const char* {
        std::snprintf(
            buf, sizeof(buf),
            BbSettings::MenuText(
                "Managed by Ray Tracing (%s): %s. Switch Ray Tracing to Off or Custom to adjust individually.",
                "Управляется пресетом «Трассировка лучей» (%s): %s. Выберите Выкл или Пользовательский для ручной настройки."),
            BbSettings::MenuText(BbSettings::RtPresetLabel(cur_rt_preset, false),
                                 BbSettings::RtPresetLabel(cur_rt_preset, true)),
            BbSettings::MenuText(active_en, active_ru));
        return buf;
    };
    {
        const char* rt_preset_preview =
            !hw_rt ? BbSettings::MenuText("Off (Unsupported on this GPU)",
                                          "Выкл (Не поддерживается GPU)")
                   : BbSettings::MenuText(BbSettings::RtPresetLabel(cur_rt_preset, false),
                                          BbSettings::RtPresetLabel(cur_rt_preset, true));
        ImGui::BeginDisabled(!hw_rt);
        if (ImGui::BeginCombo(
                BbSettings::MenuText("Ray Tracing", "Трассировка лучей"),
                rt_preset_preview)) {
            for (int k = 0; k < BbSettings::Values::RtPresetCount; ++k) {
                const char* lbl = BbSettings::MenuText(
                    BbSettings::RtPresetLabel(k, false), BbSettings::RtPresetLabel(k, true));
                if (ImGui::Selectable(lbl, cur_rt_preset == k)) {
                    BbSettings::SetRtPreset(k);
                    BbGuestHooks::ApplyGameEffects();
                    BbSettings::Save();
                    BbSysInfo::LogSettingsIfChanged();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        Hint(BbSettings::MenuText(
            "Unified hardware Ray Tracing preset. Off: 0.00 ms / 0 B RT VRAM and restores your saved "
            "raster settings. Hybrid Low/Med/High (0.25x/0.50x/1.00x): RT Shadows + RT Reflections + "
            "RT-GI + XeGTAO/RTAO. Path Tracing Low/Med/High: full unified path-traced lighting "
            "(ReSTIR DI + multi-bounce ReSTIR GI + 3D Radiance Hash Grid + GGX specular + aligned "
            "Sun/Moon + 0% baked lightmaps). Custom: unlocks every individual RT and raster setting.",
            "Единый пресет аппаратной трассировки лучей. Выкл: 0.00 мс / 0 Б VRAM и возвращает ваши "
            "обычные настройки. Гибрид Низкий/Средний/Высокий (0.25x/0.50x/1.00x): RT Тени + RT "
            "Отражения + RT-GI + XeGTAO/RTAO. Path Tracing Низкий/Средний/Высокий: полноценная "
            "трассировка пути (ReSTIR DI + многоотскоковый ReSTIR GI + 3D Radiance Hash Grid + GGX "
            "отражения + физическое Солнце/Луна + 0% запечки). Пользовательский: ручная настройка."));
    }
    if (s.dlss_rr_supported.load(std::memory_order_acquire)) {
        bool rr_on = s.dlss_ray_reconstruction.load(std::memory_order_relaxed);
        const bool rr_live = BbStats::dlss_rr_active.load(std::memory_order_relaxed);
        const bool dlss_on = BbSettings::EffectiveUpscaler() == BbSettings::UpscalerDlss;
        const char* rr_lbl =
            rr_live ? BbSettings::MenuText("DLSS Ray Reconstruction (Active)",
                                           "DLSS Ray Reconstruction (Активно)")
                    : (rr_on && !dlss_on
                           ? BbSettings::MenuText("DLSS Ray Reconstruction (Needs DLSS/DLAA)",
                                                  "DLSS Ray Reconstruction (Нужен DLSS/DLAA)")
                           : BbSettings::MenuText("DLSS Ray Reconstruction",
                                                  "DLSS Ray Reconstruction"));
        if (ImGui::Checkbox(rr_lbl, &rr_on)) {
            Store(s.dlss_ray_reconstruction, rr_on, true);
        }
        Hint(BbSettings::MenuText(
            "NVIDIA DLSS 3.5 / 4 Transformer Ray Reconstruction (DLSS-D). Replaces handcrafted "
            "denoisers with a unified neural denoiser + upscaler whenever DLSS/DLAA and Hybrid RT "
            "or Path Tracing are active, sharpening reflections, contact shadows, and fine details.",
            "NVIDIA DLSS 3.5 / 4 Transformer Ray Reconstruction (DLSS-D). Заменяет ручные шумодавы "
            "единой нейросетью при активных DLSS/DLAA и Ray Tracing / Path Tracing — делает "
            "отражения, тени и мелкие детали значительно чётче."));
    }
    {
        const char* ao_labels[5] = {
            BbSettings::MenuText("Off", "Выкл"),
            BbSettings::MenuText("Default", "Стандарт"),
            BbSettings::MenuText("XeGTAO", "XeGTAO"),
            BbSettings::MenuText("VBAO", "VBAO"),
            BbSettings::MenuText("RTAO (Hardware RT)", "RTAO (Аппаратный RT)"),
        };
        const int ao_count = hw_rt ? 5 : 4;
        const int ao_mode = BbSettings::EffectiveAoMode();
        const int ao_algo = BbSettings::EffectiveAoAlgorithm();
        int cur_ui = 0;
        if (ao_mode == 1) {
            cur_ui = 1;
        } else if (ao_mode >= 2) {
            cur_ui = (ao_algo == 3 && hw_rt) ? 4 : ((ao_algo == 2) ? 2 : 3);
        }
        const char* ao_preview = rt_locked ? rt_auto_preview : ao_labels[cur_ui];
        ImGui::BeginDisabled(rt_locked);
        if (ImGui::BeginCombo(
                BbSettings::MenuText("Ambient occlusion", "Затенение (AO)"),
                ao_preview)) {
            for (int k = 0; k < ao_count; ++k) {
                if (ImGui::Selectable(ao_labels[k], cur_ui == k)) {
                    if (k == 0) {
                        BbSettings::SetAoMode(0);
                    } else if (k == 1) {
                        BbSettings::SetAoMode(1);
                    } else {
                        const int target_algo = (k == 4) ? 3 : ((k == 2) ? 2 : 1);
                        BbSettings::SetAoAlgorithm(target_algo);
                        BbSettings::SetAoMode(2);
                    }
                    BbGuestHooks::ApplyGameEffects();
                    BbSettings::Save();
                    BbSysInfo::LogSettingsIfChanged();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        char ao_hint_buf[256];
        Hint(rt_locked
                 ? rt_locked_detail(ao_hint_buf,
                                    pt_preset ? "Path Tracing" : BbSettings::EffectiveAoLogName(),
                                    pt_preset ? "Path Tracing" : BbSettings::EffectiveAoLogName())
                 : BbSettings::MenuText(
                       "Off: disables AO. Default: original lightweight SSAO. XeGTAO: fast full-resolution "
                       "horizon AO. VBAO: physically based thickness AO. RTAO: hardware ray-traced 3D ambient "
                       "occlusion writing natively into Bloodborne's PBR AO buffer (deep hood/collar shading, "
                       "zero screen-edge fade; shares rays at 0.00 ms extra BVH cost when RT-GI is also on).",
                       "Выкл: отключает AO. Стандарт: оригинальный лёгкий SSAO. XeGTAO: быстрый полноразмерный "
                       "горизонтный AO. VBAO: физический AO с учётом толщины. RTAO: аппаратный 3D AO с записью "
                       "в родной PBR-буфер движка (глубокая тень под капюшоном и воротником, 0 пропадания у краёв "
                       "экрана; при включённом RT-GI делит один луч за 0.00 мс лишней трассировки)."));
    }
    {
        const char* dyn_labels[7] = {
            BbSettings::MenuText("Off", "Выкл"),
            BbSettings::MenuText("Default", "Стандарт"),
            BbSettings::MenuText("Enhanced (Balanced)", "Улучшенные (Баланс)"),
            BbSettings::MenuText("Enhanced (Full)", "Улучшенные (Полные)"),
            BbSettings::MenuText("RT Low (0.25x Quarter-Rate RT)", "RT Низкие (0.25x RT)"),
            BbSettings::MenuText("RT Medium (0.50x Half-Width RT)", "RT Средние (0.50x RT)"),
            BbSettings::MenuText("RT High (1.00x Full-Res RT)", "RT Высокие (1.00x Полный RT)"),
        };
        const bool shadows_off = (s.shadow_quality.load(std::memory_order_relaxed) == 0);
        const int dyn_count = hw_rt ? 7 : 4;
        const int cur_ui = std::min(BbSettings::EffectiveDynamicShadowsUiIndex(), dyn_count - 1);
        const char* preview_lbl =
            shadows_off
                ? BbSettings::MenuText("Off (Shadow Quality: Off)", "Выкл (Качество теней: Выкл)")
                : (rt_locked ? rt_auto_preview : dyn_labels[cur_ui]);
        ImGui::BeginDisabled(shadows_off || rt_locked);
        if (ImGui::BeginCombo(
                BbSettings::MenuText("Dynamic shadows", "Динамические тени"),
                preview_lbl)) {
            for (int k = 0; k < dyn_count; ++k) {
                if (ImGui::Selectable(dyn_labels[k], cur_ui == k)) {
                    BbSettings::SetDynamicShadowsUiIndex(k);
                    BbGuestHooks::ApplyGameEffects();
                    BbSettings::Save();
                    BbSysInfo::LogSettingsIfChanged();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        char dyn_hint_buf[256];
        if (shadows_off) {
            Hint(BbSettings::MenuText(
                "Disabled while Shadow quality is set to Off. Raise Shadow quality above Off to re-enable "
                "your saved Dynamic shadows mode.",
                "Отключено, пока «Качество теней» стоит в положении «Выкл». Повысьте «Качество теней», "
                "чтобы вернуть сохранённый режим динамических теней."));
        } else if (rt_locked) {
            Hint(rt_locked_detail(dyn_hint_buf,
                                  pt_preset ? "Path Tracing" : dyn_labels[cur_ui],
                                  pt_preset ? "Path Tracing" : dyn_labels[cur_ui]));
        } else {
            Hint(BbSettings::MenuText(
                "Raster: Off / Default (256px VSM) / Enhanced Balanced-Full (512px Depth-PCSS). "
                "Hardware RT: RT Low (0.25x) / RT Medium (0.50x) / RT High (1.00x) soft contact-hardening "
                "shadows for Moonlight and unlimited torches, bonfires, and lanterns (bypasses local cubemaps).",
                "Растр: Выкл / Стандарт (256px VSM) / Улучшенные Баланс-Полные (512px Depth-PCSS). "
                "Аппаратный RT: RT Низкие (0.25x) / Средние (0.50x) / Высокие (1.00x) мягкие трассированные "
                "тени от Луны и всех огней без лимита источников (полностью заменяют локальные кубмапы)."));
        }
    }
    {
        const char* refl_labels[6] = {
            BbSettings::MenuText("Off", "Выкл"),
            BbSettings::MenuText("SSR Standard (Half-Res Hi-Z)", "SSR Стандарт (Half-Res Hi-Z)"),
            BbSettings::MenuText("SSR Ultra (Full-Res Hi-Z)", "SSR Ультра (Full-Res Hi-Z)"),
            BbSettings::MenuText("RT Low (0.25x Quarter-Rate RT)", "RT Низкие (0.25x RT)"),
            BbSettings::MenuText("RT Medium (0.50x Adaptive RT)", "RT Средние (0.50x RT)"),
            BbSettings::MenuText("RT High (1.00x Full RT)", "RT Высокие (1.00x Полный RT)"),
        };
        const int refl_count = hw_rt ? 6 : 3;
        const int cur_refl = std::min(BbSettings::EffectiveReflectionsUiIndex(), refl_count - 1);
        const char* refl_preview = rt_locked ? rt_auto_preview : refl_labels[cur_refl];
        ImGui::BeginDisabled(rt_locked);
        if (ImGui::BeginCombo(
                BbSettings::MenuText("Reflections", "Отражения"),
                refl_preview)) {
            for (int k = 0; k < refl_count; ++k) {
                if (ImGui::Selectable(refl_labels[k], cur_refl == k)) {
                    BbSettings::SetReflectionsUiIndex(k);
                    BbSettings::Save();
                    BbSysInfo::LogSettingsIfChanged();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        char refl_hint_buf[256];
        Hint(rt_locked
                 ? rt_locked_detail(refl_hint_buf,
                                    pt_preset ? "Path Tracing" : refl_labels[cur_refl],
                                    pt_preset ? "Path Tracing" : refl_labels[cur_refl])
                 : BbSettings::MenuText(
                       "Specular reflections on puddles, wet cobblestones, blood, marble, and armor: "
                       "SSR Standard/Ultra (screen-space Hi-Z) or RT Low 0.25x / Medium 0.50x / High 1.00x "
                       "(360-degree hardware ray tracing behind camera & Hunter silhouette).",
                       "Отражения в лужах, мокрой брусчатке, крови, мраморе и броне: SSR Стандарт/Ультра "
                       "(экранные Hi-Z) или RT Низкие 0.25x / Средние 0.50x / Высокие 1.00x "
                       "(аппаратная трассировка 360° за спиной камеры и силуэтом Охотника)."));
    }
    {
        const char* gi_labels[5] = {
            BbSettings::MenuText("Off", "Выкл"),
            BbSettings::MenuText("SSGI (Screen-Space)", "SSGI (Экранный)"),
            BbSettings::MenuText("RT-GI Low (0.25x Quarter-Half RT)", "RT-GI Низкое (0.25x RT)"),
            BbSettings::MenuText("RT-GI Medium (0.50x Half-Res RT)", "RT-GI Среднее (0.50x RT)"),
            BbSettings::MenuText("RT-GI High (1.00x Full Half-Res RT)", "RT-GI Высокое (1.00x RT)"),
        };
        const int gi_count = hw_rt ? 5 : 2;
        const int cur_gi = std::min(BbSettings::EffectiveGiUiIndex(), gi_count - 1);
        const char* gi_preview = rt_locked ? rt_auto_preview : gi_labels[cur_gi];
        ImGui::BeginDisabled(rt_locked);
        if (ImGui::BeginCombo(
                BbSettings::MenuText("Global illumination", "Глобальное освещение (GI)"),
                gi_preview)) {
            for (int k = 0; k < gi_count; ++k) {
                if (ImGui::Selectable(gi_labels[k], cur_gi == k)) {
                    BbSettings::SetGiUiIndex(k);
                    BbSettings::Save();
                    BbSysInfo::LogSettingsIfChanged();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (cur_gi > 0) {
            int gi_pct = BbSettings::EffectiveUnifiedGiIntensityPercent();
            if (ImGui::SliderInt(
                    BbSettings::MenuText("GI intensity", "Интенсивность GI"),
                    &gi_pct, BbSettings::RtGiIntensityPercentMin,
                    BbSettings::RtGiIntensityPercentMax, "%d%%")) {
                const int snapped = std::clamp(
                    ((gi_pct + BbSettings::RtGiIntensityPercentStep / 2) /
                     BbSettings::RtGiIntensityPercentStep) *
                        BbSettings::RtGiIntensityPercentStep,
                    BbSettings::RtGiIntensityPercentMin, BbSettings::RtGiIntensityPercentMax);
                BbSettings::SetUnifiedGiIntensityPercent(snapped);
                MarkDirty();
            }
        }
        char gi_hint_buf[256];
        Hint(rt_locked
                 ? rt_locked_detail(gi_hint_buf,
                                    pt_preset ? "Path Tracing" : gi_labels[cur_gi],
                                    pt_preset ? "Path Tracing" : gi_labels[cur_gi])
                 : BbSettings::MenuText(
                       "Indirect diffuse bounce lighting: SSGI (fast screen-space) or RT-GI Low 0.25x / "
                       "Medium 0.50x / High 1.00x (360-degree hardware ray-traced bounce from Moonlight, "
                       "bonfires, torches & lanterns; shares BVH rays when Ambient Occlusion = RTAO).",
                       "Отражённый рассеянный свет: SSGI (быстрый экранный) или RT-GI Низкое 0.25x / "
                       "Среднее 0.50x / Высокое 1.00x (аппаратный 360° отскок Луны, костров, факелов и "
                       "свечей; при Затенении = RTAO делит один проход трассировки)."));
    }
    {
        const bool rt_sh_active = BbSettings::EffectiveRtShadowsMode() > 0;
        const bool sq_too_low = s.shadow_quality.load(std::memory_order_relaxed) < 2;
        const bool addon_locked = rt_sh_active || sq_too_low;
        ImGui::BeginDisabled(addon_locked);
        if (addon_locked) {
            bool fake_off = false;
            ImGui::Checkbox(
                rt_sh_active
                    ? BbSettings::MenuText("PCSS Soft Shadows (Off — handled by RT Shadows)",
                                           "Мягкие тени PCSS (Выкл — заменено RT-тенями)")
                    : BbSettings::MenuText("PCSS Soft Shadows (Off — Shadow Quality < Default)",
                                           "Мягкие тени PCSS (Выкл — Качество теней ниже Стандарт)"),
                &fake_off);
        } else {
            Checkbox(BbSettings::MenuText("PCSS Soft Shadows (Contact-Hardening)",
                                          "Мягкие тени PCSS (контактное размытие)"),
                     s.pcss_shadows);
        }
        ImGui::EndDisabled();
        Hint(rt_sh_active
                 ? BbSettings::MenuText(
                       "Automatically disabled while RT Shadows is active (hardware RT natively renders "
                       "physical contact-hardening penumbra). Your saved choice is restored when RT Shadows is Off.",
                       "Автоматически отключено при активных RT-тенях (аппаратная трассировка сама строит "
                       "физическую контактную полутень). Сохранённый выбор вернётся при отключении RT-теней.")
                 : BbSettings::MenuText(
                       "Physical blocker-distance penumbra for 4K sun/moon CSM shadows and VSM-PCSS tangent-cone "
                       "softening for torches, lanterns, and bonfires: sharp at contact, smoothly soft at distance.",
                       "Физическая полутень по дистанции до препятствия для 4K теней солнца/луны и мягкое "
                       "размытие теней от факелов, фонарей и костров: чёткие у основания, плавно мягкие вдали."));

        ImGui::BeginDisabled(addon_locked);
        if (addon_locked) {
            bool fake_off = false;
            ImGui::Checkbox(
                rt_sh_active
                    ? BbSettings::MenuText("Contact Micro-Shadows (Off — handled by RT Shadows)",
                                           "Контактные микро-тени (Выкл — заменено RT-тенями)")
                    : BbSettings::MenuText("Contact Micro-Shadows (Off — Shadow Quality < Default)",
                                           "Контактные микро-тени (Выкл — Качество теней ниже Стандарт)"),
                &fake_off);
        } else {
            Checkbox(BbSettings::MenuText("Contact Micro-Shadows & 12-Tap Soft Vogel PCF",
                                          "Контактные микро-тени и мягкий 12-Tap Vogel PCF"),
                     s.contact_shadows);
        }
        ImGui::EndDisabled();
        Hint(rt_sh_active
                 ? BbSettings::MenuText(
                       "Automatically disabled while RT Shadows is active (hardware RT provides exact 3D "
                       "contact shadows). Your saved choice is restored when RT Shadows is Off.",
                       "Автоматически отключено при активных RT-тенях (аппаратная трассировка даёт точные 3D "
                       "контактные тени). Сохранённый выбор вернётся при отключении RT-теней.")
                 : BbSettings::MenuText(
                       "Upgrades directional shadows from 4-tap PS4 PCF to a 12-tap Golden-Angle Vogel disk and "
                       "raymarches 8 screen-space contact shadow steps along the exact sun/moon vector.",
                       "Обновляет фильтрацию теней с 4 точек PS4 до 12-точечного диска Вогеля и трассирует "
                       "8 шагов контактных микро-теней в экранном пространстве вдоль точного вектора солнца/луны."));
    }
    {
        const char* vf_labels[3] = {
            BbSettings::MenuText("Off", "Выкл"),
            BbSettings::MenuText("Subtle", "Лёгкий"),
            BbSettings::MenuText("Atmospheric", "Атмосферный"),
        };
        const bool vf_killed = BbSettings::VolumetricFogKillSwitchActive();
        const int cur_vf = BbSettings::EffectiveVolumetricFogMode();
        ImGui::BeginDisabled(vf_killed);
        if (ImGui::BeginCombo(
                BbSettings::MenuText("Volumetric fog", "Объёмный туман"),
                vf_labels[cur_vf])) {
            for (int k = 0; k < 3; ++k) {
                if (ImGui::Selectable(vf_labels[k], cur_vf == k)) {
                    BbSettings::SetVolumetricFogMode(k);
                    BbSettings::Save();
                    BbSysInfo::LogSettingsIfChanged();
                }
            }
            ImGui::EndCombo();
        }
        if (cur_vf > 0) {
            int vf_pct = BbSettings::EffectiveVolumetricFogIntensityPercent();
            const char* vf_fmt = (vf_pct == 0)
                                     ? BbSettings::MenuText("%d%% (Off)", "%d%% (Выкл)")
                                     : "%d%%";
            if (ImGui::SliderInt(
                    BbSettings::MenuText("Volumetric fog intensity", "Интенсивность объёмного тумана"),
                    &vf_pct, BbSettings::VolFogIntensityPercentMin,
                    BbSettings::VolFogIntensityPercentMax, vf_fmt)) {
                const int snapped = std::clamp(
                    ((vf_pct + BbSettings::VolFogIntensityPercentStep / 2) /
                     BbSettings::VolFogIntensityPercentStep) *
                        BbSettings::VolFogIntensityPercentStep,
                    BbSettings::VolFogIntensityPercentMin, BbSettings::VolFogIntensityPercentMax);
                BbSettings::SetVolumetricFogIntensityPercent(snapped);
                MarkDirty();
            }
        }
        ImGui::EndDisabled();
        Hint(BbSettings::MenuText(
            "Native Vulkan 1.3 froxel volumetric fog driven by live moonlight shadows, local bonfires/lanterns, "
            "and each area's atmospheric fog palette (0.00 ms and 0 VRAM when Off).",
            "Нативный объёмный туман Vulkan 1.3 на основе теней от луны, света костров и фонарей и палитры локации "
            "(0.00 мс и 0 видеопамяти в положении Выкл)."));
    }
    {
        int bloom_pct = BbSettings::EffectiveBloomPercent();
        const char* fmt = (bloom_pct == 0)
                              ? BbSettings::MenuText("%d%% (Off)", "%d%% (Выкл)")
                              : "%d%%";
        if (ImGui::SliderInt(BbSettings::MenuText("Bloom intensity", "Интенсивность свечения (Bloom)"),
                             &bloom_pct, BbSettings::BloomPercentMin, BbSettings::BloomPercentMax,
                             fmt)) {
            const int snapped = std::clamp(
                ((bloom_pct + BbSettings::BloomPercentStep / 2) / BbSettings::BloomPercentStep) *
                    BbSettings::BloomPercentStep,
                BbSettings::BloomPercentMin, BbSettings::BloomPercentMax);
            BbSettings::SetBloomPercent(snapped);
            BbGuestHooks::ApplyGameEffects();
            MarkDirty();
        }
        Hint(BbSettings::MenuText(
            "Adjusts Bloom glow strength (0% = completely off, 100% = default, up to 250%, step 10%).",
            "Настраивает яркость свечения Bloom (0% — полностью выкл, 100% — стандарт, до 250%, шаг 10%)."));
    }
    Checkbox(BbSettings::MenuText(BbSettings::Effects[1].label, BbSettings::Effects[1].label_ru),
             s.effects[1]);
    {
        const char* mb_labels[4] = {
            BbSettings::MenuText("Off", "Выкл"),
            BbSettings::MenuText("Low (Subtle)", "Низкий (мягкий)"),
            BbSettings::MenuText("Default", "Стандарт"),
            BbSettings::MenuText("High (Cinematic)", "Высокий (кинематографичный)"),
        };
        auto draw_mb_combo = [&](const char* label, std::atomic<int>& target) {
            int cur = std::clamp(target.load(std::memory_order_relaxed), 0, 3);
            if (ImGui::BeginCombo(label, mb_labels[cur])) {
                for (int k = 0; k < 4; ++k) {
                    if (ImGui::Selectable(mb_labels[k], cur == k)) {
                        target.store(k, std::memory_order_relaxed);
                        const bool any_on =
                            s.motion_blur_camera.load(std::memory_order_relaxed) > 0 ||
                            s.motion_blur_object.load(std::memory_order_relaxed) > 0;
                        s.effects[2].store(any_on, std::memory_order_relaxed);
                        BbGuestHooks::ApplyGameEffects();
                        BbSettings::Save();
                    }
                }
                ImGui::EndCombo();
            }
        };
        draw_mb_combo(BbSettings::MenuText("Camera motion blur", "Размытие камеры"),
                      s.motion_blur_camera);
        Hint(BbSettings::MenuText(
            "World blur when turning the camera, normalized to 30 FPS shutter at any FPS (0 extra CPU draws).",
            "Размытие мира при повороте камеры с адаптацией под любой FPS (без лишней нагрузки на CPU)."));
        draw_mb_combo(BbSettings::MenuText("Object motion blur", "Размытие объектов"),
                      s.motion_blur_object);
        Hint(BbSettings::MenuText(
            "Per-object blur for characters, weapons, and cloth. Setting Off also skips CPU Pass 0x2e.",
            "Пообъектное размытие персонажей, оружия и плащей. Выключение также отключает CPU-проход Pass 0x2e."));
    }
    {
        int ca_pct = BbSettings::EffectiveCaPercent();
        const char* ca_fmt = (ca_pct == 0)
                                 ? BbSettings::MenuText("%d%% (Off)", "%d%% (Выкл)")
                                 : "%d%%";
        if (ImGui::SliderInt(
                BbSettings::MenuText("Chromatic aberration", "Хроматическая аберрация"),
                &ca_pct, BbSettings::CaPercentMin, BbSettings::CaPercentMax, ca_fmt)) {
            const int snapped = std::clamp(
                ((ca_pct + BbSettings::CaPercentStep / 2) / BbSettings::CaPercentStep) *
                    BbSettings::CaPercentStep,
                BbSettings::CaPercentMin, BbSettings::CaPercentMax);
            BbSettings::SetCaPercent(snapped);
            BbGuestHooks::ApplyGameEffects();
            MarkDirty();
        }
        Hint(BbSettings::MenuText(
            "Color fringing intensity (0% = Off, 100% = Default, up to 200%, step 10%). "
            "When enabled, choose Default or Optical style below.",
            "Интенсивность хроматической аберрации (0% — выкл, 100% — стандарт, до 200%, шаг 10%). "
            "При включении ниже появляется выбор стиля: Стандарт или Оптическая."));
        if (BbSettings::EffectiveCaPercent() > 0) {
            ImGui::Indent(16.0f);
            int ca_mode = std::clamp(s.native_ca_mode.load(std::memory_order_relaxed), 0, 1);
            const char* ca_modes[] = {
                BbSettings::MenuText("Default", "Стандарт"),
                BbSettings::MenuText("Optical", "Оптическая"),
            };
            if (ImGui::Combo(
                    BbSettings::MenuText("Chromatic aberration type",
                                         "Тип хром. аберрации"),
                    &ca_mode, ca_modes, 2)) {
                s.native_ca_mode.store(std::clamp(ca_mode, 0, 1), std::memory_order_relaxed);
                s.native_postfx_tuning_chosen = true;
                MarkDirty();
            }
            Hint(BbSettings::MenuText(
                "Default uses the classic linear dispersion. Optical keeps the central ~65% razor-sharp "
                "(1-tap fast-path), uses a smooth 5/7-tap radial prism at edges, and stays uniform on 21:9/32:9.",
                "Стандарт — классический линейный сдвиг. Оптическая держит центральные ~65% идеально чёткими "
                "(1-tap), даёт плавный 5/7-tap радиальный спектр по краям и не растягивается на 21:9/32:9."));
            if (ca_mode != 0) {
                int ca_fall_pct = BbSettings::EffectiveCaFalloffPercent();
                if (ImGui::SliderInt(
                        BbSettings::MenuText("CA edge falloff (center clarity)",
                                             "Чистота центра CA (спад к краям)"),
                        &ca_fall_pct, BbSettings::CaFalloffPercentMin,
                        BbSettings::CaFalloffPercentMax, "%d%%")) {
                    const int snapped_f = std::clamp(
                        ((ca_fall_pct + BbSettings::CaFalloffPercentStep / 2) /
                         BbSettings::CaFalloffPercentStep) *
                            BbSettings::CaFalloffPercentStep,
                        BbSettings::CaFalloffPercentMin, BbSettings::CaFalloffPercentMax);
                    BbSettings::SetCaFalloffPercent(snapped_f);
                    MarkDirty();
                }
                Hint(BbSettings::MenuText(
                    "Default 55%. Higher values widen the razor-sharp center and confine prism dispersion to "
                    "outer edges and corners.",
                    "Стандарт 55%. Чем выше, тем шире идеально чёткий центр и тем сильнее призма прижата к краям."));
            }
            ImGui::Unindent(16.0f);
        }
    }
    Checkbox(BbSettings::MenuText("Fire Heat Haze", "Тепловое марево над огнём"),
             s.fire_heat_haze);
    Hint(BbSettings::MenuText(
        "Built-in 3D depth-tested hot-air shimmer above bonfires and torches (works in all PostFX and Bloom modes).",
        "Встроенное 3D-марево горячего воздуха над кострами и факелами (работает с любым PostFX и Bloom)."));
    Checkbox(BbSettings::MenuText("Organic Fire Flicker", "Живое мерцание огня"),
             s.realistic_fire_flicker);
    Hint(BbSettings::MenuText(
        "Replaces Bloodborne's robotic triangle-wave light pulsing on bonfires, torches, and lamps with natural multi-layer combustion flicker.",
        "Заменяет равномерную цикличную пульсацию костров, факелов и ламп на естественное многослойное мерцание пламени."));
}

void DrawAudioAndControlsSection(BbSettings::Values& s) {
    ImGui::SeparatorText(BbSettings::MenuText("Audio (3D / 7.1)", "Звук (3D / 7.1)"));
    {
        int am = std::clamp(s.audio_mode.load(std::memory_order_relaxed), 0,
                            BbSettings::AudioModeCount - 1);
        const char* am_labels[] = {
            BbSettings::MenuText("Stereo (Speakers)", "Стерео (Колонки)"),
            BbSettings::MenuText("Headphones (7.1 HRTF)", "Наушники (7.1 HRTF)"),
            BbSettings::MenuText("Surround (7.1 / OS Spatial)", "Объёмный (7.1 / OS Spatial)"),
        };
        if (ImGui::Combo(BbSettings::MenuText("Audio Output", "Режим звука"), &am, am_labels,
                         BbSettings::AudioModeCount)) {
            Store(s.audio_mode, am, true);
        }
        bool ui_sfx = s.ui_sfx.load(std::memory_order_relaxed);
        if (ImGui::Checkbox(BbSettings::MenuText("Menu & Co-op UI Sounds", "Звуки меню и коопа"), &ui_sfx)) {
            Store(s.ui_sfx, ui_sfx, true);
            if (ui_sfx) {
                PlayOverlaySfx(BbUiSfx::Sound::Select);
            }
        }
        Hint(BbSettings::MenuText(
            "Stereo: clean full-loudness 7.1->2.0 fold. Headphones (7.1 HRTF): built-in 48 kHz "
            "binaural 3D surround for any headphones/IEMs on Linux & Windows (switches live, zero "
            "reverb coloration). Surround (7.1): discrete 5.1/7.1 receivers or Windows Dolby Atmos/DTS.",
            "Стерео: чистый полногромкий даунмикс 7.1->2.0. Наушники (7.1 HRTF): встроенный 48 кГц "
            "бинауральный 3D-звук для любых наушников/IEM на Linux и Windows (переключается на лету, "
            "нейтральный тональный баланс). Объёмный (7.1): ресиверы 5.1/7.1 или Windows Dolby Atmos/DTS."));
    }
    ImGui::SeparatorText(BbSettings::MenuText("Controls (Keyboard, Mouse & Gamepad)",
                                              "Управление (КиМ и Геймпад)"));
    const bool controls_prev_open = s.menu_sec_controls.load(std::memory_order_relaxed);
    ImGui::SetNextItemOpen(controls_prev_open, ImGuiCond_Always);
    const bool controls_open = ImGui::CollapsingHeader(
        BbSettings::MenuText("Control Type, Keybindings & Gamepad (Live)###sec_controls",
                             "Тип управления, клавиши и геймпад (на лету)###sec_controls"));
    if (controls_open != controls_prev_open) {
        Store(s.menu_sec_controls, controls_open, true);
    }
    if (controls_open) {
        const char* ctrl_types[] = {
            BbSettings::MenuText("Auto (KB+M / Gamepad)", "Авто (КиМ / Геймпад)"),
            BbSettings::MenuText("Keyboard & Mouse", "Клавиатура и мышь"),
            BbSettings::MenuText("Gamepad (PlayStation)", "Геймпад (PlayStation)"),
            BbSettings::MenuText("Gamepad (Xbox)", "Геймпад (Xbox)")};
        int ctrl_type = std::clamp(s.control_type.load(std::memory_order_relaxed),
                                   0, BbSettings::ControlTypeCount - 1);
        ImGui::SetNextItemWidth(250.0f * base_scale);
        if (ImGui::Combo(BbSettings::MenuText("Control type", "Тип управления"), &ctrl_type,
                         ctrl_types, BbSettings::ControlTypeCount)) {
            rebinding_action.store(-1, std::memory_order_relaxed);
            rebinding_is_pad = false;
            rebind_tokens.clear();
            Store(s.control_type, ctrl_type, true);
            BbSettings::Save();
        }
        Hint(BbSettings::MenuText(
            "Auto: Keyboard+Mouse and Gamepad both work, HUD icons switch automatically. "
            "Keyboard & Mouse: locks KB+M prompts and edits keyboard/mouse bindings. "
            "Gamepad (PlayStation / Xbox): locks gamepad prompts, releases mouse look, and edits gamepad button bindings live.",
            "Авто: работают и КиМ, и геймпад, иконки переключаются сами. "
            "Клавиатура и мышь: фиксирует КиМ-подсказки и настройки клавиш. "
            "Геймпад (PlayStation / Xbox): фиксирует иконки геймпада, освобождает мышь и позволяет переназначать кнопки геймпада на лету."));

        const char* menu_cursor_modes[] = {
            BbSettings::MenuText("Auto (Hide on Gamepad)", "Авто (скрывать на геймпаде)"),
            BbSettings::MenuText("On (Always Show)", "Вкл (всегда показывать)"),
            BbSettings::MenuText("Off (Disable in Game Menus)", "Выкл (скрыть в меню игры)")};
        int cursor_mode = std::clamp(s.menu_mouse_cursor.load(std::memory_order_relaxed),
                                     0, BbSettings::MenuCursorCount - 1);
        ImGui::SetNextItemWidth(250.0f * base_scale);
        if (ImGui::Combo(BbSettings::MenuText("Menu mouse cursor", "Курсор мыши в меню"),
                         &cursor_mode, menu_cursor_modes, BbSettings::MenuCursorCount)) {
            Store(s.menu_mouse_cursor, cursor_mode, true);
            BbSettings::Save();
        }
        Hint(BbSettings::MenuText(
            "Auto: hides the cursor in game menus when using a controller and wakes it on real mouse motion (>5 px). "
            "On: always shows and centers the cursor when opening game menus. "
            "Off: disables the mouse cursor and hover in all game menus (this Insert overlay still shows the cursor).",
            "Авто: скрывает курсор в игровых меню при игре с геймпада и пробуждает его при движении мыши (>5 px). "
            "Вкл: всегда показывает и центрирует курсор при открытии меню. "
            "Выкл: полностью отключает курсор и наведение во всех игровых меню (в этом меню Insert курсор работает всегда)."));

        bool tips_timer = s.loading_tips_timer.load(std::memory_order_relaxed);
        if (ImGui::Checkbox(BbSettings::MenuText("Loading screen tips timer (12s)",
                                                 "Таймер подсказок загрузки (12 сек)"),
                            &tips_timer)) {
            s.loading_tips_timer.store(tips_timer, std::memory_order_relaxed);
            BbFastLoad::SyncLoadingTipsTimer(tips_timer);
            BbSettings::Save();
        }
        Hint(BbSettings::MenuText(
            "Keep the original 12-second minimum loading screen timer to read item lore tips (Off = instant close when loaded).",
            "Оставить оригинальный 12-секундный таймер для чтения описаний на экране загрузки (Выкл = мгновенный вход после загрузки)."));

        bool hotkey_use = s.item_hotkey_use.load(std::memory_order_relaxed);
        if (ImGui::Checkbox(BbSettings::MenuText("Quick Item hotkeys (1-6): auto-use item",
                                                 "Клавиши быстрых предметов (1-6): сразу применять"),
                            &hotkey_use)) {
            s.item_hotkey_use.store(hotkey_use, std::memory_order_relaxed);
            BbSettings::Save();
        }
        Hint(BbSettings::MenuText(
            "Unchecked (default): Quick Item Slot 1-6 hotkeys select the slot on the HUD without using it. "
            "Checked: selects and uses the item immediately. Personal Effects 1-6 hotkeys always use directly.",
            "Выкл (по умолч.): клавиши быстрых слотов 1-6 только выбирают предмет на HUD. "
            "Вкл: сразу выбирают и применяют предмет. Личные вещи 1-6 всегда применяются сразу."));

        bool lamp_bonfire = s.lamp_bonfire_mode.load(std::memory_order_relaxed);
        if (ImGui::Checkbox(BbSettings::MenuText("Rest at Lamps (Experimental Bonfire Mode)",
                                                 "Отдых у фонарей (экспериментальный режим костра)"),
                            &lamp_bonfire)) {
            s.lamp_bonfire_mode.store(lamp_bonfire, std::memory_order_relaxed);
            BbSettings::Save();
        }
        Hint(BbSettings::MenuText(
            "Seamless rest & area refresh at lit lamps, travel between headstones, Level Up, Workshop & Memory Altar (off by default; unlit lamps stay vanilla; auto-disabled in Hunter's Dream & co-op).",
            "Бесшовный отдых и рефреш локации у зажжённых фонарей, телепорт, прокачка, мастерская и Алтарь памяти (выкл. по умолчанию; незажжённые фонари без изменений; автоотключение во Сне Охотника и в коопе)."));

        // Show live connected SDL3 gamepad status
        std::string connected_pad_name;
        if (SDL_WasInit(SDL_INIT_GAMEPAD)) {
            int pad_cnt = 0;
            if (SDL_JoystickID* pad_ids = SDL_GetGamepads(&pad_cnt)) {
                if (pad_cnt > 0) {
                    if (const char* n = SDL_GetGamepadNameForID(pad_ids[0]); n && *n) {
                        connected_pad_name = n;
                    } else {
                        connected_pad_name = "SDL Gamepad";
                    }
                }
                SDL_free(pad_ids);
            }
        }
        const bool is_pad_mode = BbSettings::IsGamepadControlType(ctrl_type);
        const bool ps_style = (ctrl_type != BbSettings::ControlGamepadXbox);
        if (!connected_pad_name.empty()) {
            ImGui::TextColored(
                ImVec4(0.45f, 0.90f, 0.55f, 1.0f),
                BbSettings::MenuText("Connected gamepad: %s", "Подключён геймпад: %s"),
                connected_pad_name.c_str());
        } else if (is_pad_mode) {
            ImGui::TextColored(
                ImVec4(1.0f, 0.72f, 0.30f, 1.0f), "%s",
                BbSettings::MenuText(
                    "No gamepad detected — connect a PlayStation / Xbox / Steam controller to play or rebind",
                    "Геймпад не обнаружен — подключи контроллер PlayStation / Xbox / Steam для игры и настройки"));
        }

        const char* cam_modes[] = {
            BbSettings::MenuText("Original (PS4)", "Оригинал (PS4)"),
            BbSettings::MenuText("Balanced", "Баланс"),
            BbSettings::MenuText("Locked (Rigid 1:1)", "Жёсткая (1:1)")};
        int cam_mode = std::clamp(s.camera_follow_mode.load(std::memory_order_relaxed),
                                  0, BbSettings::CameraFollowCount - 1);
        const bool is_ru = s.menu_language == BbSettings::MenuLanguage::Russian;

        auto draw_camera_view_sliders = [&]() {
            int fov = std::clamp(s.camera_fov.load(std::memory_order_relaxed),
                                 BbSettings::Values::CameraFovMin, BbSettings::Values::CameraFovMax);
            const char* fov_fmt =
                (fov == BbSettings::Values::CameraFovDefault)
                    ? BbSettings::MenuText("%d deg (Default)", "%d град. (Станд.)")
                    : BbSettings::MenuText("%d deg", "%d град.");
            const bool fov_changed = ImGui::SliderInt(
                BbSettings::MenuText("Camera field of view", "Угол обзора (FOV)"),
                &fov, BbSettings::Values::CameraFovMin, BbSettings::Values::CameraFovMax, fov_fmt);
            if (fov_changed) {
                Store(s.camera_fov, fov, true);
            }
            const auto out = BbSettings::CurrentOutput();
            const float aspect = (out.width > 0 && out.height > 0)
                                     ? (float(out.width) / float(out.height))
                                     : (16.0f / 9.0f);
            const int hfov = int(std::lround(BbCameraFollow::EffectiveHorizontalFovDegrees(float(fov), aspect)));
            char fov_hint[224];
            std::snprintf(
                fov_hint, sizeof(fov_hint),
                BbSettings::MenuText(
                    "Vertical FOV (default 45 deg = 73 deg horiz. at 16:9). Current horizontal FOV: %d deg. "
                    "Applied live without restarting; cutscenes and Monocular stay untouched.",
                    "Вертикальный FOV (по умолч. 45 град. = 73 град. гориз. при 16:9). Текущий горизонтальный FOV: %d град. "
                    "Применяется на лету без перезапуска; катсцены и монокль не затронуты."),
                hfov);
            Hint(fov_hint);

            int dist = std::clamp(s.camera_distance.load(std::memory_order_relaxed),
                                  BbSettings::Values::CameraDistanceMin,
                                  BbSettings::Values::CameraDistanceMax);
            const char* dist_fmt =
                (dist == BbSettings::Values::CameraDistanceDefault)
                    ? BbSettings::MenuText("%d%% (Default)", "%d%% (Станд.)")
                    : "%d%%";
            const bool dist_changed = ImGui::SliderInt(
                BbSettings::MenuText("Camera distance", "Дальность камеры"),
                &dist, BbSettings::Values::CameraDistanceMin,
                BbSettings::Values::CameraDistanceMax, dist_fmt);
            if (dist_changed) {
                Store(s.camera_distance, dist, true);
            }
            Hint(BbSettings::MenuText(
                "Follow-camera arm distance (default 100%). Pulls the camera further back without wide-angle distortion "
                "while preserving wall collision, boss-room framing, and full lock-on range.",
                "Дистанция камеры от персонажа (по умолч. 100%). Отдаляет камеру без искажения линзы, "
                "сохраняя коллизию со стенами, ракурсы на боссах и полную дальность захвата."));
        };

        if (is_pad_mode) {
            ImGui::TextWrapped("%s", BbSettings::MenuText(
                "Left Stick: Move  |  Right Stick: Camera  |  Overlay: L3 + R3 (or Insert)\n"
                "Click any action below and press a gamepad button or trigger (L2/R2) to rebind live.",
                "Левый стик: Движение  |  Правый стик: Камера  |  Оверлей: L3 + R3 (или Insert)\n"
                "Нажми на действие ниже и нажми кнопку или курок (L2/R2) на геймпаде для переназначения на лету."));
            ImGui::Spacing();
            draw_camera_view_sliders();
            if (ImGui::Combo(BbSettings::MenuText("Camera follow mode", "Следование камеры"), &cam_mode,
                             cam_modes, BbSettings::CameraFollowCount)) {
                Store(s.camera_follow_mode, cam_mode, true);
            }
            Hint(BbSettings::MenuText(
                "Original (PS4): authentic Bloodborne camera inertia scaled smoothly to any FPS. "
                "Balanced: responsive substepped spring follow with subtle sprint pull-back. "
                "Locked (Rigid 1:1): zero-lag 1:1 character lock. Hotkey: F4.",
                "Оригинал (PS4): классическая плавная инерция Bloodborne с коррекцией под любой FPS. "
                "Баланс: отзывчивая пружина следования с лёгким отдалением на спринте. "
                "Жёсткая (1:1): жёсткая привязка 1:1 без отставания. Горячая клавиша: F4."));
            Checkbox(BbSettings::MenuText("Instant sprint", "Мгновенный бег"), s.instant_sprint);
            Hint(BbSettings::MenuText(
                "Removes Bloodborne's 400 ms hold delay before sprinting (0 ms on keyboard Shift; "
                "cuts shared gamepad Circle hold from 400 ms to 200 ms while keeping tap-to-dodge intact).",
                "Убирает задержку 400 мс перед началом бега (0 мс на Shift клавиатуры; "
                "на геймпаде сокращает удержание Круга с 400 мс до 200 мс без влияния на уклонение)."));
            ImGui::Spacing();

            if (rebinding_action.load(std::memory_order_relaxed) >= 0 && rebinding_is_pad) {
                bool cancel_down = false;
                bool delete_down = false;
                if (SDL_WasInit(SDL_INIT_VIDEO)) {
                    int num_keys = 0;
                    const bool* keys = SDL_GetKeyboardState(&num_keys);
                    if (keys) {
                        if (num_keys > SDL_SCANCODE_ESCAPE && keys[SDL_SCANCODE_ESCAPE]) cancel_down = true;
                        if (num_keys > SDL_SCANCODE_DELETE && keys[SDL_SCANCODE_DELETE]) delete_down = true;
                    }
                    const SDL_MouseButtonFlags mb = SDL_GetMouseState(nullptr, nullptr);
                    if (mb & SDL_BUTTON_RMASK) cancel_down = true;
                }
                std::vector<std::string> pad_down;
                if (SDL_WasInit(SDL_INIT_GAMEPAD)) {
                    int pad_cnt = 0;
                    if (SDL_JoystickID* pad_ids = SDL_GetGamepads(&pad_cnt)) {
                        for (int i = 0; i < pad_cnt; ++i) {
                            SDL_Gamepad* g = SDL_GetGamepadFromID(pad_ids[i]);
                            if (!g) continue;
                            for (int b = 0; b < int(SDL_GAMEPAD_BUTTON_COUNT); ++b) {
                                const auto btn = SDL_GamepadButton(b);
                                if (!SDL_GetGamepadButton(g, btn)) continue;
                                if (btn == SDL_GAMEPAD_BUTTON_GUIDE) {
                                    cancel_down = true;
                                    continue;
                                }
                                const char* name = SDL_GetGamepadStringForButton(btn);
                                if (name && *name &&
                                    std::find(pad_down.begin(), pad_down.end(), name) == pad_down.end()) {
                                    pad_down.emplace_back(name);
                                }
                            }
                            if (SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000 &&
                                std::find(pad_down.begin(), pad_down.end(), "lefttrigger") == pad_down.end()) {
                                pad_down.emplace_back("lefttrigger");
                            }
                            if (SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000 &&
                                std::find(pad_down.begin(), pad_down.end(), "righttrigger") == pad_down.end()) {
                                pad_down.emplace_back("righttrigger");
                            }
                        }
                        SDL_free(pad_ids);
                    }
                }
                const long long now_ns = SteadyNowNs();
                if (rebind_wait_initial_release) {
                    const SDL_MouseButtonFlags mb = SDL_WasInit(SDL_INIT_VIDEO) ? SDL_GetMouseState(nullptr, nullptr) : 0;
                    if (!cancel_down && !delete_down && pad_down.empty() && (mb & SDL_BUTTON_LMASK) == 0) {
                        rebind_wait_initial_release = false;
                        rebind_started_ns = now_ns;
                    }
                } else if (cancel_down || (rebind_tokens.empty() && rebind_started_ns > 0 &&
                                           now_ns - rebind_started_ns > 8000000000LL)) {
                    rebind_tokens.clear();
                    rebinding_action.store(-1, std::memory_order_relaxed);
                    rebinding_is_pad = false;
                } else if (delete_down && rebind_tokens.empty()) {
                    BbSettings::SetPadBinding(rebinding_action.load(std::memory_order_relaxed), "");
                    dirty = true;
                    BbSettings::Save();
                    rebind_tokens.clear();
                    rebinding_action.store(-1, std::memory_order_relaxed);
                    rebinding_is_pad = false;
                } else if (!pad_down.empty() && rebind_tokens.empty()) {
                    rebind_tokens.push_back(pad_down.front());
                } else if (pad_down.empty() && !rebind_tokens.empty()) {
                    BbSettings::SetPadBinding(rebinding_action.load(std::memory_order_relaxed), rebind_tokens.front());
                    dirty = true;
                    BbSettings::Save();
                    rebind_tokens.clear();
                    rebinding_action.store(-1, std::memory_order_relaxed);
                    rebinding_is_pad = false;
                }
            }

            for (int p = 0; p < BbSettings::PadActionCount; ++p) {
                ImGui::PushID(1000 + p);
                const auto& def = BbSettings::GetPadActionDef(p);
                const std::string cur = BbSettings::FormatPadBinding(BbSettings::GetPadBinding(p), ps_style, is_ru);
                const bool waiting = (rebinding_action.load(std::memory_order_relaxed) == p && rebinding_is_pad);
                std::string waiting_label;
                if (waiting) {
                    if (!rebind_tokens.empty()) {
                        waiting_label = "[ " + BbSettings::FormatPadBinding(rebind_tokens.front(), ps_style, is_ru) + " ... ]";
                    } else {
                        waiting_label = BbSettings::MenuText("[ Press button (Esc: cancel) ]",
                                                             "[ Нажмите кнопку (Esc: отмена) ]");
                    }
                }
                const char* btn_label = waiting ? waiting_label.c_str() : cur.c_str();
                if (waiting) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.45f, 0.10f, 1.0f));
                }
                if (ImGui::Button(btn_label, ImVec2(230.0f * base_scale, 0.0f))) {
                    if (waiting) {
                        rebinding_action.store(-1, std::memory_order_relaxed);
                        rebinding_is_pad = false;
                        rebind_tokens.clear();
                    } else {
                        rebinding_action.store(p, std::memory_order_relaxed);
                        rebinding_is_pad = true;
                        rebind_wait_initial_release = true;
                        rebind_started_ns = SteadyNowNs();
                        rebind_tokens.clear();
                    }
                }
                if (waiting) {
                    ImGui::PopStyleColor();
                }
                ImGui::SameLine();
                ImGui::TextUnformatted(BbSettings::MenuText(def.name_en, def.name_ru));
                Hint(BbSettings::MenuText(def.help_en, def.help_ru));
                ImGui::PopID();
            }
            ImGui::Spacing();
            if (ImGui::Button(BbSettings::MenuText("Reset gamepad bindings to defaults",
                                                   "Сбросить кнопки геймпада по умолчанию"))) {
                rebinding_action.store(-1, std::memory_order_relaxed);
                rebinding_is_pad = false;
                rebind_tokens.clear();
                BbSettings::ResetPadBindingsToDefault();
                dirty = true;
                BbSettings::Save();
            }
        } else {
            ImGui::TextWrapped("%s", BbSettings::MenuText(
                "Movement: WASD  |  Walk: Left Ctrl + WASD  |  Jump: hold Sprint + press Dodge\n"
                "Switch weapons: 1 (Left hand), 2 (Right hand)  |  Switch items/magic: Mouse Wheel or 3 / 4\n"
                "Personal effects (Right Touchpad): Backspace  |  Release mouse cursor: F1",
                "Движение: WASD  |  Шаг: Left Ctrl + WASD  |  Прыжок: удерживать Бег + нажать Уклонение\n"
                "Смена оружия: 1 (левая рука), 2 (правая рука)  |  Смена предметов: Колесо мыши или 3 / 4\n"
                "Личные вещи (правый тачпад): Backspace  |  Освободить курсор мыши: F1"));
            ImGui::Spacing();
            Checkbox(BbSettings::MenuText("Mouse camera look", "Обзор камерой мыши"), s.mouse_look);
            ImGui::SameLine();
            Checkbox(BbSettings::MenuText("Invert Y axis", "Инверсия оси Y"), s.mouse_invert_y);
            ImGui::BeginDisabled(!s.mouse_look);
            Slider(BbSettings::MenuText("Mouse sensitivity", "Чувствительность мыши"), s.mouse_sensitivity, 0.10f, 4.00f);
            ImGui::EndDisabled();
            draw_camera_view_sliders();
            if (ImGui::Combo(BbSettings::MenuText("Camera follow mode", "Следование камеры"), &cam_mode,
                             cam_modes, BbSettings::CameraFollowCount)) {
                Store(s.camera_follow_mode, cam_mode, true);
            }
            Hint(BbSettings::MenuText(
                "Original (PS4): authentic Bloodborne camera inertia scaled smoothly to any FPS. "
                "Balanced: responsive substepped spring follow with subtle sprint pull-back and 1:1 mouse look. "
                "Locked (Rigid 1:1): zero-lag 1:1 character lock. Hotkey: F4.",
                "Оригинал (PS4): классическая плавная инерция Bloodborne с коррекцией под любой FPS. "
                "Баланс: отзывчивая пружина следования с лёгким отдалением на спринте и 1:1 обзором мыши. "
                "Жёсткая (1:1): жёсткая привязка 1:1 без отставания. Горячая клавиша: F4."));
            const char* turn_modes[BbSettings::KbTurnCount] = {
                BbSettings::MenuText("Snappy (1100 deg/s)", "Резкая (1100 град/с)"),
                BbSettings::MenuText("Balanced (Smooth + Combat Snap)", "Баланс (плавно + 0 мс в бою)"),
                BbSettings::MenuText("Smooth (Analog Curve)", "Плавная (дуга как на стике)"),
            };
            int turn_mode = std::clamp(s.kb_turn_mode.load(std::memory_order_relaxed),
                                       0, BbSettings::KbTurnCount - 1);
            if (ImGui::Combo(BbSettings::MenuText("Keyboard turn speed", "Скорость поворота WASD"),
                             &turn_mode, turn_modes, BbSettings::KbTurnCount)) {
                Store(s.kb_turn_mode, turn_mode, true);
            }
            Hint(BbSettings::MenuText(
                "Controls how smoothly WASD turns your character. Balanced & Smooth ease turns like an analog stick "
                "while snapping instantaneously (0 ms latency) on Dodge, Jump, or Attacks.",
                "Плавность поворота персонажа с WASD. В режимах Баланс и Плавная повороты на бегу мягкие как на стике, "
                "а при уклонении, прыжке или атаке направление переключается мгновенно (0 мс)."));
            Checkbox(BbSettings::MenuText("Instant sprint (no 400 ms delay)",
                                          "Мгновенный бег (без задержки 400 мс)"),
                     s.instant_sprint);
            Hint(BbSettings::MenuText(
                "Starts sprinting immediately (0 ms) when holding Shift without triggering accidental rolls "
                "on short taps; on gamepad halves Circle sprint hold from 400 ms to 200 ms.",
                "Включает бег мгновенно (0 мс) по Shift без случайного переката при коротком нажатии; "
                "на геймпаде сокращает задержку удержания Круга с 400 мс до 200 мс."));
            ImGui::Spacing();

            if (const int cur_rebind = rebinding_action.load(std::memory_order_relaxed);
                cur_rebind >= 0 && !rebinding_is_pad && SDL_WasInit(SDL_INIT_VIDEO)) {
                int num_keys = 0;
                const bool* keys = SDL_GetKeyboardState(&num_keys);
                const SDL_MouseButtonFlags mb = SDL_GetMouseState(nullptr, nullptr);
                const bool esc_down = keys && num_keys > SDL_SCANCODE_ESCAPE && keys[SDL_SCANCODE_ESCAPE];
                std::vector<std::string> down;
                if (keys) {
                    for (int sc = 4; sc < std::min(num_keys, int(SDL_SCANCODE_COUNT)); ++sc) {
                        if (sc == SDL_SCANCODE_ESCAPE || sc == SDL_SCANCODE_LGUI ||
                            sc == SDL_SCANCODE_RGUI ||
                            (sc == SDL_SCANCODE_INSERT && cur_rebind != BbSettings::KeyGodMenu) ||
                            !keys[sc]) continue;
                        const char* raw_name = SDL_GetScancodeName(SDL_Scancode(sc));
                        if (!raw_name || !*raw_name) continue;
                        std::string name = raw_name;
                        if (name == "Return") name = "Enter";
                        down.push_back(std::move(name));
                    }
                }
                if (mb & SDL_BUTTON_LMASK) down.emplace_back("Mouse Left");
                if (mb & SDL_BUTTON_RMASK) down.emplace_back("Mouse Right");
                if (mb & SDL_BUTTON_MMASK) down.emplace_back("Mouse Middle");
                if (mb & SDL_BUTTON_X1MASK) down.emplace_back("Mouse 4");
                if (mb & SDL_BUTTON_X2MASK) down.emplace_back("Mouse 5");

                if (rebind_wait_initial_release) {
                    rebind_wheel_dir = 0;
                    if (!esc_down && down.empty()) {
                        rebind_wait_initial_release = false;
                    }
                } else if (esc_down) {
                    rebind_wheel_dir = 0;
                    rebind_tokens.clear();
                    rebinding_action.store(-1, std::memory_order_relaxed);
                } else {
                    if (rebind_wheel_dir != 0) {
                        const std::string wheel_tok = rebind_wheel_dir > 0 ? "Wheel Up" : "Wheel Down";
                        rebind_wheel_dir = 0;
                        auto is_mod = [](const std::string& t) {
                            return t == "Left Shift" || t == "Right Shift" || t == "Left Ctrl" ||
                                   t == "Right Ctrl" || t == "Left Alt" || t == "Right Alt";
                        };
                        for (const std::string& tok : down) {
                            if (is_mod(tok) && rebind_tokens.size() < 2 &&
                                std::find(rebind_tokens.begin(), rebind_tokens.end(), tok) == rebind_tokens.end()) {
                                rebind_tokens.push_back(tok);
                            }
                        }
                        if (std::find(rebind_tokens.begin(), rebind_tokens.end(), wheel_tok) == rebind_tokens.end()) {
                            rebind_tokens.push_back(wheel_tok);
                        }
                        down.clear();
                    }
                    for (const std::string& tok : down) {
                        if (rebind_tokens.size() < 3 &&
                            std::find(rebind_tokens.begin(), rebind_tokens.end(), tok) == rebind_tokens.end()) {
                            rebind_tokens.push_back(tok);
                        }
                    }
                    if (down.empty() && !rebind_tokens.empty()) {
                        auto is_mod = [](const std::string& t) {
                            return t == "Left Shift" || t == "Right Shift" || t == "Left Ctrl" ||
                                   t == "Right Ctrl" || t == "Left Alt" || t == "Right Alt";
                        };
                        std::stable_partition(rebind_tokens.begin(), rebind_tokens.end(), is_mod);
                        std::string bound;
                        for (std::size_t i = 0; i < rebind_tokens.size(); ++i) {
                            if (i > 0) bound += "+";
                            bound += rebind_tokens[i];
                        }
                        if (bound == "Delete") {
                            BbSettings::SetKeyBinding(cur_rebind, "");
                        } else {
                            BbSettings::SetKeyBinding(cur_rebind, bound);
                            if (cur_rebind == BbSettings::KeyAdditionalDebug &&
                                BbSettings::GetKeyBinding(BbSettings::KeyDebug) == bound) {
                                BbSettings::SetKeyBinding(BbSettings::KeyDebug, "");
                            } else if (cur_rebind == BbSettings::KeyDebug &&
                                       BbSettings::GetKeyBinding(BbSettings::KeyAdditionalDebug) == bound) {
                                BbSettings::SetKeyBinding(BbSettings::KeyAdditionalDebug, "");
                            }
                        }
                        dirty = true;
                        BbSettings::Save();
                        rebind_tokens.clear();
                        rebinding_action.store(-1, std::memory_order_relaxed);
                    }
                }
            }

            for (int k = 0; k < BbSettings::KeyActionCount; ++k) {
                ImGui::PushID(k);
                const auto& def = BbSettings::GetKeyActionDef(k);
                const std::string cur = BbSettings::FormatKeyBinding(BbSettings::GetKeyBinding(k), is_ru);
                const bool waiting = (rebinding_action.load(std::memory_order_relaxed) == k && !rebinding_is_pad);
                std::string waiting_label;
                if (waiting) {
                    if (!rebind_tokens.empty()) {
                        waiting_label = "[ ";
                        for (std::size_t i = 0; i < rebind_tokens.size(); ++i) {
                            if (i > 0) waiting_label += " + ";
                            waiting_label += rebind_tokens[i];
                        }
                        waiting_label += " ... ]";
                    } else {
                        waiting_label = BbSettings::MenuText("[ Press key (Del: clear, Esc: cancel) ]",
                                                             "[ Нажмите кл. (Del: убрать, Esc: отмена) ]");
                    }
                }
                const char* btn_label = waiting ? waiting_label.c_str() : cur.c_str();
                if (waiting) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.75f, 0.45f, 0.10f, 1.0f));
                }
                if (ImGui::Button(btn_label, ImVec2(230.0f * base_scale, 0.0f))) {
                    if (waiting) {
                        rebinding_action.store(-1, std::memory_order_relaxed);
                        rebinding_is_pad = false;
                        rebind_wheel_dir = 0;
                        rebind_tokens.clear();
                    } else {
                        rebinding_action.store(k, std::memory_order_relaxed);
                        rebinding_is_pad = false;
                        rebind_wait_initial_release = true;
                        rebind_wheel_dir = 0;
                        rebind_tokens.clear();
                    }
                }
                if (waiting) {
                    ImGui::PopStyleColor();
                }
                ImGui::SameLine();
                ImGui::TextUnformatted(BbSettings::MenuText(def.name_en, def.name_ru));
                Hint(BbSettings::MenuText(def.help_en, def.help_ru));
                ImGui::PopID();
            }
            ImGui::Spacing();
            if (ImGui::Button(BbSettings::MenuText("Reset controls to defaults", "Сбросить клавиши по умолчанию"))) {
                rebinding_action.store(-1, std::memory_order_relaxed);
                rebinding_is_pad = false;
                rebind_tokens.clear();
                BbSettings::ResetKeyBindingsToDefault();
                dirty = true;
                BbSettings::Save();
            }
        }
    }

}

void DrawWorldAndAtmosphereSection(BbSettings::Values& s) {
    ImGui::SeparatorText(BbSettings::MenuText("World & Atmosphere", "Мир и атмосфера"));
    {
        const char* moon_labels[BbSettings::MoonPhaseOverrideCount] = {
            BbSettings::MenuText("Default (Story)", "По сюжету"),
            BbSettings::MenuText("Morning", "Утро"),
            BbSettings::MenuText("Evening", "Закат"),
            BbSettings::MenuText("Night", "Ночь"),
            BbSettings::MenuText("Blood Moon", "Кровавая луна"),
        };
        int moon_ov = BbSettings::ClampMoonPhaseOverride(
            s.moon_phase_override.load(std::memory_order_relaxed));
        if (ImGui::Combo(
                BbSettings::MenuText("Moon Phase / Time of Day", "Фаза луны / Время суток"),
                &moon_ov, moon_labels, BbSettings::MoonPhaseOverrideCount)) {
            s.moon_phase_override.store(BbSettings::ClampMoonPhaseOverride(moon_ov),
                                        std::memory_order_relaxed);
            BbSettings::Save();
        }
        if (moon_ov != BbSettings::MoonPhaseStoryDefault) {
            ImGui::SameLine();
            if (ImGui::SmallButton(BbSettings::MenuText("Reset###moon_phase_reset",
                                                        "Сброс###moon_phase_reset"))) {
                s.moon_phase_override.store(BbSettings::MoonPhaseStoryDefault,
                                            std::memory_order_relaxed);
                BbSettings::Save();
            }
        }
        Hint(BbSettings::MenuText(
            "Visual-only skybox, lighting, fog, and lightmaps. Never modifies story flags, NPC quests, or save files. "
            "Applies live in areas with time-of-day variants (Central Yharnam, Cathedral Ward, Old Yharnam, Hemwick, "
            "Yahar'gul, Upper Cathedral, Workshop, Dream); single-phase areas stay unchanged.",
            "Только визуал: скайбокс, освещение, туман и лайтмапы. Не меняет сюжетные флаги, квесты NPC и сохранения. "
            "Применяется на лету в локациях с вариантами времени суток (Центральный Ярнам, Соборный округ, Старый Ярнам, "
            "Хемвик, Яаарг'ул, Верхний собор, Мастерская, Сон); однофазные локации не меняются."));

        const char* fire_labels[BbSettings::DreamFireOverrideCount] = {
            BbSettings::MenuText("Default (Story)", "По сюжету"),
            BbSettings::MenuText("Off (Calm)", "Выкл (спокойный Сон)"),
            BbSettings::MenuText("On (Burning)", "Вкл (пожар Мастерской)"),
        };
        int fire_ov = BbSettings::ClampDreamFireOverride(
            s.dream_fire_override.load(std::memory_order_relaxed));
        if (ImGui::Combo(
                BbSettings::MenuText("Hunter's Dream Fire", "Пожар в Сне Охотника"),
                &fire_ov, fire_labels, BbSettings::DreamFireOverrideCount)) {
            s.dream_fire_override.store(BbSettings::ClampDreamFireOverride(fire_ov),
                                        std::memory_order_relaxed);
            BbSettings::Save();
        }
        if (fire_ov != BbSettings::DreamFireStoryDefault) {
            ImGui::SameLine();
            if (ImGui::SmallButton(BbSettings::MenuText("Reset###dream_fire_reset",
                                                        "Сброс###dream_fire_reset"))) {
                s.dream_fire_override.store(BbSettings::DreamFireStoryDefault,
                                            std::memory_order_relaxed);
                BbSettings::Save();
            }
        }
        Hint(BbSettings::MenuText(
            "Visual-only Hunter's Dream Workshop fire and embers (m21_00). Never mutates Gehrman or ending story flags.",
            "Только визуальный пожар Мастерской и пепел в Сне Охотника (m21_00). Не меняет сюжетные флаги Германа и концовок."));
    }
    ImGui::SeparatorText(BbSettings::MenuText("Player & Held Lights", "Освещение персонажа"));
    {
        auto light_slider = [&](const char* en_label, const char* ru_label, int pct,
                                auto setter, const char* en_hint, const char* ru_hint) {
            const char* fmt =
                (pct == 0)     ? BbSettings::MenuText("%d%% (Off)", "%d%% (Выкл)")
                : (pct == 100) ? BbSettings::MenuText("%d%% (Default)", "%d%% (Стандарт)")
                               : "%d%%";
            if (ImGui::SliderInt(BbSettings::MenuText(en_label, ru_label), &pct,
                                 BbSettings::PlayerLightPercentMin,
                                 BbSettings::PlayerLightPercentMax, fmt)) {
                const int step = BbSettings::PlayerLightPercentStep;
                const int snapped = std::clamp(
                    ((pct + step / 2) / step) * step, BbSettings::PlayerLightPercentMin,
                    BbSettings::PlayerLightPercentMax);
                setter(snapped);
                MarkDirty();
            }
            Hint(BbSettings::MenuText(en_hint, ru_hint));
        };
        light_slider(
            "Player Light", "Подсветка персонажа", BbSettings::EffectivePlayerLightPercent(),
            BbSettings::SetPlayerLightPercent,
            "Controls the invisible always-on aura light around the Hunter (0% = Off for true dark atmosphere, "
            "100% = Default, up to 400%). Does not affect multiplayer role glow.",
            "Управляет невидимой постоянной подсветкой вокруг охотника (0% — выкл для реалистичной темноты, "
            "100% — стандарт, до 400%). Не затрагивает свечение коопа/вторжений.");
        light_slider(
            "Multiplayer Role Light", "Свет в мультиплеере", BbSettings::EffectiveCoopLightPercent(),
            BbSettings::SetCoopLightPercent,
            "Separate intensity for co-op, invader, and covenant phantom aura lights (0% = Off, 100% = Default, up to 400%).",
            "Отдельная яркость ауры света для коопа, вторжений и ковенантов (0% — выкл, 100% — стандарт, до 400%).");
        light_slider(
            "Hand Lantern", "Ручной фонарь", BbSettings::EffectiveHandLanternPercent(),
            BbSettings::SetHandLanternPercent,
            "Live brightness & reach of the Hand Lantern (0% = Off, 100% = Default, up to 400%). "
            "Enable Dynamic Shadows = Enhanced for real-time Hand Lantern shadows.",
            "Яркость и дальность ручного фонаря в реальном времени (0% — выкл, 100% — стандарт, до 400%). "
            "При «Динамические тени = Улучшенные» фонарь отбрасывает реальные тени.");
        light_slider(
            "Torch Light", "Свет факела", BbSettings::EffectiveTorchLightPercent(),
            BbSettings::SetTorchLightPercent,
            "Live brightness & reach of the Torch and Hunter's Torch (0% = Off, 100% = Default, up to 400%). "
            "Enable Dynamic Shadows = Enhanced for real-time Torch shadows.",
            "Яркость и дальность факела и факела охотника (0% — выкл, 100% — стандарт, до 400%). "
            "При «Динамические тени = Улучшенные» факел отбрасывает реальные тени.");
    }

}

void DrawHudTelemetryAndOtherSection(BbSettings::Values& s) {
    ImGui::SeparatorText(
        BbSettings::MenuText("HUD, Telemetry & Other", "Интерфейс, телеметрия и прочее"));
    {
        const bool baking = BbStats::shader_autobake_active.load(std::memory_order_relaxed);
        const std::uint32_t done_n = BbStats::shader_autobake_done.load(std::memory_order_relaxed);
        const std::uint32_t total_n = BbStats::shader_autobake_total.load(std::memory_order_relaxed);
        if (baking && total_n > 0) {
            const float frac = std::clamp(float(done_n) / float(total_n), 0.0f, 1.0f);
            ImGui::TextColored(
                ImVec4(0.45f, 0.80f, 1.0f, 1.0f),
                BbSettings::MenuText("Vulkan Shaders: Background Auto-Bake %u%% (%u / %u)",
                                     "Шейдеры Vulkan: фоновая предкомпиляция %u%% (%u / %u)"),
                unsigned(frac * 100.0f), done_n, total_n);
            ImGui::ProgressBar(frac, ImVec2(-1.0f, 0.0f));
        } else if (total_n > 0) {
            ImGui::TextColored(
                ImVec4(0.45f, 0.90f, 0.55f, 1.0f),
                BbSettings::MenuText("Vulkan Shaders: 100%% Ready (%u pre-compiled)",
                                     "Шейдеры Vulkan: 100%% готовы (%u предкомпилировано)"),
                done_n);
        }
    }
    Checkbox(BbSettings::MenuText("Debug & Pipeline Telemetry Overlay (FPS / DirectVk Stats)",
                                  "Оверлей телеметрии и отладки (FPS / Статистика DirectVk)"),
             s.show_fps);
    if (s.show_fps) {
        ImGui::SameLine();
        if (ImGui::SmallButton(BbSettings::MenuText("Reset Avg", "Сбросить Avg"))) {
            reset_hud_avg.store(true, std::memory_order_relaxed);
        }
    }
    {
        const auto tr = BbFrameTrace::GetUiStatus();
        if (tr.state == BbFrameTrace::State::Idle) {
            if (ImGui::Button(BbSettings::MenuText("Capture 30s Frametime Trace (.json)",
                                                   "Записать 30с трейс фреймтайма (.json)"))) {
                BbFrameTrace::ArmFromMenu(30.0f);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "%s",
                    BbSettings::MenuText(
                        "Arms a 30-second per-frame JSON capture (starts 0.5s after you close "
                        "Insert). Records MsBetweenPresents, hardware VK_EXT_present_timing "
                        "scanout DisplayChange (when supported), GPU busy, and every internal "
                        "engine stage into logs/frametime_*.json.",
                        "Запускает 30-секундную покадровую запись в JSON (стартует через 0.5с "
                        "после закрытия Insert). Пишет MsBetweenPresents, аппаратный вывод "
                        "VK_EXT_present_timing (если поддерживается), загрузку GPU и все "
                        "внутренние этапы движка в logs/frametime_*.json."));
            }
            ImGui::SameLine();
            ImGui::TextDisabled(
                tr.hw_present_timing
                    ? BbSettings::MenuText("[VK_EXT_present_timing HW ON]",
                                           "[VK_EXT_present_timing HW ВКЛ]")
                    : BbSettings::MenuText("[CPU/GPU stages]", "[Этапы CPU/GPU]"));
        } else if (tr.state == BbFrameTrace::State::ArmedWaitClose ||
                   tr.state == BbFrameTrace::State::Gracing) {
            ImGui::TextColored(
                ImVec4(1.0f, 0.85f, 0.35f, 1.0f), "%s",
                BbSettings::MenuText("Trace armed (30s): close Insert menu & play...",
                                     "Запись готова (30с): закрой Insert и беги..."));
            ImGui::SameLine();
            if (ImGui::SmallButton(BbSettings::MenuText("Cancel", "Отмена"))) {
                BbFrameTrace::StopEarly();
            }
        } else {
            ImGui::TextColored(
                ImVec4(0.45f, 0.95f, 0.55f, 1.0f),
                BbSettings::MenuText("Recording trace: %.1f / %.0f s (%u frames)",
                                     "Запись трейса: %.1f / %.0f с (%u кадров)"),
                tr.elapsed_sec, tr.target_sec, tr.frames_recorded);
            ImGui::SameLine();
            if (ImGui::SmallButton(BbSettings::MenuText("Stop & Save", "Стоп и сохранить"))) {
                BbFrameTrace::StopEarly();
            }
        }
        if (!tr.last_saved_file.empty()) {
            ImGui::TextDisabled("%s: %s",
                                BbSettings::MenuText("Last trace", "Последний трейс"),
                                tr.last_saved_file.c_str());
            if (!tr.last_summary.empty()) {
                ImGui::TextWrapped("%s", tr.last_summary.c_str());
            }
        }
    }
    for (int e = 8; e < BbSettings::EffectCount; ++e) {
        const auto& effect = BbSettings::Effects[e];
        Checkbox(BbSettings::MenuText(effect.label, effect.label_ru), s.effects[e]);
        if (std::string_view(effect.key) == "debug_camera") {
            Hint(BbSettings::MenuText("Hold Cross and press L3 (keyboard: F + Left Ctrl).",
                                      "Удерживайте Cross и нажмите L3 (клавиатура: F + Left Ctrl)."));
        } else if (std::string_view(effect.key) == "debug_menu") {
            Hint(BbSettings::MenuText(
                "Left side of the touchpad (Tab); right side: Backspace. Needs the adhoc folder "
                "from Nexus mod #253 (the fonts in adhoc/font).",
                "Левая сторона тачпада (Tab), правая — Backspace. Нужна папка adhoc из мода "
                "Nexus #253 (шрифты в adhoc/font)."));
        }
    }
    BbGuestHooks::ApplyGameEffects();

}

void DrawDeveloperDebugSection(BbSettings::Values& s) {
    const bool dev_prev_open = s.menu_sec_developer.load(std::memory_order_relaxed);
    ImGui::SetNextItemOpen(dev_prev_open, ImGuiCond_Always);
    const bool dev_open = ImGui::CollapsingHeader(
        BbSettings::MenuText("Developer / Legacy A/B Debug###sec_developer",
                             "Отладка разработчика / Legacy A/B###sec_developer"));
    if (dev_open != dev_prev_open) {
        Store(s.menu_sec_developer, dev_open, true);
    }
    if (dev_open) {
        ImGui::Indent(12.0f);
        {
            const char* mode_labels_en[4] = {
                "Off (Classic Fixed-30 Interp)",
                "Mode 1: Havok C++20 1:1 (Fixed-30)",
                "Mode 1.1: Havok Local-Space FP64 (Native Any-FPS)",
                "Mode 1.2: XPBD Enhanced Solver (Default, Native Any-FPS)",
            };
            const char* mode_labels_ru[4] = {
                "Выкл (Классический Fixed-30 с интерполяцией)",
                "Режим 1: Havok C++20 1:1 (Fixed-30)",
                "Режим 1.1: Havok Local-Space FP64 (Нативный FPS)",
                "Режим 1.2: Солвер XPBD (По умолчанию, нативный FPS)",
            };
            const bool is_ru = (std::strcmp(BbSettings::MenuText("en", "ru"), "ru") == 0);
            const char* const* mode_labels = is_ru ? mode_labels_ru : mode_labels_en;
            int cur_mode = std::clamp(static_cast<int>(BbClothExp::GetMode()), 0, 3);
            ImGui::SetNextItemWidth(360.0f);
            if (ImGui::Combo(
                    BbSettings::MenuText("Cloth Engine Mode (Live A/B)",
                                         "Режим движка ткани (живой A/B)"),
                    &cur_mode, mode_labels, 4)) {
                BbClothExp::SetMode(static_cast<BbClothExp::ClothExpMode>(cur_mode));
                s.cloth_exp_mode = cur_mode;
                s.cloth_exp_chosen = true;
                MarkDirty();
            }
            const int total_fn = static_cast<int>(BbClothExp::EntryCount());
            const int hooked_fn = static_cast<int>(BbClothExp::InstalledHookCount());
            int r_min = 0, r_max = std::max(0, total_fn - 1);
            BbClothExp::GetActiveRange(r_min, r_max);
            ImGui::SameLine();
            ImGui::TextDisabled("(%d/%d hooked | calls: %llu)",
                                hooked_fn, total_fn,
                                static_cast<unsigned long long>(BbClothExp::TotalDispatchCount()));
            if (cur_mode == 1 && total_fn > 0) {
                const auto* entries = BbClothExp::GetEntries();
                bool range_changed = false;
                if (ImGui::SliderInt(BbSettings::MenuText("Cloth C++ Min Index",
                                                          "Мин. индекс функции ткани"),
                                     &r_min, 0, total_fn - 1)) {
                    r_max = std::max(r_max, r_min);
                    range_changed = true;
                }
                if (ImGui::SliderInt(BbSettings::MenuText("Cloth C++ Max Index",
                                                          "Макс. индекс функции ткани"),
                                     &r_max, 0, total_fn - 1)) {
                    r_min = std::min(r_min, r_max);
                    range_changed = true;
                }
                if (range_changed) {
                    BbClothExp::SetActiveRange(r_min, r_max);
                    s.cloth_exp_min = r_min;
                    s.cloth_exp_max = r_max;
                    s.cloth_exp_chosen = true;
                    MarkDirty();
                }
                ImGui::TextDisabled("[%d] 0x%07llx %s  ..  [%d] 0x%07llx %s",
                                    r_min, static_cast<unsigned long long>(entries[r_min].vma),
                                    entries[r_min].name,
                                    r_max, static_cast<unsigned long long>(entries[r_max].vma),
                                    entries[r_max].name);
            } else if (cur_mode == 3) {
                BbClothExp::XpbdTuningParams xpbd_t = BbClothExp::Xpbd_GetTuning();
                bool xpbd_changed = false;
                ImGui::SetNextItemWidth(240.0f);
                xpbd_changed |= ImGui::SliderFloat(
                    BbSettings::MenuText("XPBD Fabric Softness (Compliance)",
                                         "XPBD Мягкость ткани (податливость)"),
                    &xpbd_t.compliance_scale, 0.10f, 3.00f, "%.2fx");
                ImGui::SetNextItemWidth(240.0f);
                xpbd_changed |= ImGui::SliderFloat(
                    BbSettings::MenuText("XPBD Aerodynamic Lift & Air Cushion",
                                         "XPBD Аэродинамика и парусность"),
                    &xpbd_t.aero_lift_scale, 0.00f, 3.00f, "%.2fx");
                ImGui::SetNextItemWidth(240.0f);
                xpbd_changed |= ImGui::SliderFloat(
                    BbSettings::MenuText("XPBD Weight / Damping",
                                         "XPBD Вес и затухание инерции"),
                    &xpbd_t.damping_scale, 0.15f, 3.00f, "%.2fx");
                if (xpbd_changed) {
                    BbClothExp::Xpbd_SetTuning(xpbd_t);
                    const auto applied = BbClothExp::Xpbd_GetTuning();
                    s.xpbd_compliance = applied.compliance_scale;
                    s.xpbd_aero = applied.aero_lift_scale;
                    s.xpbd_damping = applied.damping_scale;
                    s.xpbd_tuning_chosen = true;
                    MarkDirty();
                }
                ImGui::SameLine();
                if (ImGui::SmallButton(BbSettings::MenuText("Reset XPBD", "Сброс XPBD"))) {
                    BbClothExp::Xpbd_ResetTuningDefaults();
                    const auto defaults = BbClothExp::Xpbd_GetTuning();
                    s.xpbd_compliance = defaults.compliance_scale;
                    s.xpbd_aero = defaults.aero_lift_scale;
                    s.xpbd_damping = defaults.damping_scale;
                    s.xpbd_tuning_chosen = true;
                    MarkDirty();
                }
            }
            Hint(BbSettings::MenuText(
                "Live cloth physics switcher (zero restart): Mode 1.2 (default) = Small-Steps FP64 XPBD with "
                "3D triangle aerodynamics & swept capsule CCD; Mode 1.1 = Character-Local FP64 Havok (Native Any-FPS); "
                "Mode 1 = 1:1 C++20 Havok + Wind; Off = classic Fixed-30 + rigid pose interpolation.",
                "Живое переключение физики ткани без перезапуска: Режим 1.2 (по умолчанию) = Small-Steps FP64 XPBD "
                "с 3D-аэродинамикой и swept-коллизиями капсул; Режим 1.1 = локальный FP64 Havok (нативный FPS); "
                "Режим 1 = чистый C++20 Havok 1:1; Выкл = классический Fixed-30."));
            ImGui::Spacing();
        }
        {
            bool npfx = s.native_postfx.load(std::memory_order_relaxed);
            if (ImGui::Checkbox(
                    BbSettings::MenuText("Native Vulkan PostFX (uncheck for Legacy Yebis2 A/B)",
                                         "Нативный Vulkan PostFX (снять для Legacy Yebis2 A/B)"),
                    &npfx)) {
                s.native_postfx_tuning_chosen = true;
                Store(s.native_postfx, npfx, true);
                BbGuestHooks::ApplyGameEffects();
            }
        }
        Hint(BbSettings::MenuText(
            "Default base post-process renderer (1:1 visual parity with PS4 Yebis2, faster & cleaner on GPU). "
            "Uncheck only for live A/B comparison against legacy Yebis2 (or launch with BB_NATIVE_POSTFX=0).",
            "Базовый нативный Vulkan 1.3 пост-процесс (1-в-1 идентичен PS4 Yebis2, быстрее и чище по GPU). "
            "Снимай только для живого A/B сравнения со старым Yebis2 (или запускай с BB_NATIVE_POSTFX=0)."));
        if (s.native_postfx.load(std::memory_order_relaxed)) {
            float bloom_int = s.native_bloom_intensity.load(std::memory_order_relaxed);
            if (ImGui::SliderFloat(
                    BbSettings::MenuText("Bloom Intensity",
                                         "Сила Bloom"),
                    &bloom_int, 0.00f, 2.50f, "%.2fx")) {
                const float snapped = std::round(std::clamp(bloom_int, 0.0f, 2.50f) * 10.0f) * 0.1f;
                s.native_bloom_intensity.store(snapped, std::memory_order_relaxed);
                s.effects[7].store(snapped > 1e-4f, std::memory_order_relaxed);
                s.native_postfx_tuning_chosen = true;
                BbGuestHooks::ApplyGameEffects();
                MarkDirty();
            }
            float bloom_thr = s.native_bloom_threshold.load(std::memory_order_relaxed);
            if (ImGui::SliderFloat(
                    BbSettings::MenuText("Bloom Threshold",
                                         "Порог Bloom"),
                    &bloom_thr, 0.25f, 4.00f, "%.2fx")) {
                s.native_bloom_threshold.store(std::clamp(bloom_thr, 0.25f, 4.00f),
                                               std::memory_order_relaxed);
                s.native_postfx_tuning_chosen = true;
                MarkDirty();
            }
            float obj_boost = s.native_mb_obj_boost.load(std::memory_order_relaxed);
            if (ImGui::SliderFloat(
                    BbSettings::MenuText("Object Motion Blur Boost",
                                         "Усиление Object Motion Blur"),
                    &obj_boost, 0.25f, 4.00f, "%.2fx")) {
                s.native_mb_obj_boost.store(std::clamp(obj_boost, 0.25f, 4.00f),
                                            std::memory_order_relaxed);
                s.native_postfx_tuning_chosen = true;
                MarkDirty();
            }
            int dof_mode = std::clamp(s.native_dof_mode.load(std::memory_order_relaxed), 0, 1);
            const char* dof_modes[] = {
                BbSettings::MenuText("Default (Original 2048-LUT)",
                                     "По умолчанию (оригинальная 2048-LUT)"),
                BbSettings::MenuText("True Distance (Linear GPARAM)",
                                     "Честная дистанция (линейный GPARAM)"),
            };
            if (ImGui::Combo(
                    BbSettings::MenuText("Depth of Field Mode",
                                         "Режим глубины резкости (DoF)"),
                    &dof_mode, dof_modes, 2)) {
                s.native_dof_mode.store(std::clamp(dof_mode, 0, 1), std::memory_order_relaxed);
                s.native_postfx_tuning_chosen = true;
                MarkDirty();
            }
            Hint(BbSettings::MenuText(
                "Default reproduces the exact PS4 2048-LUT depth curve (50..99 m in Central Yharnam). "
                "True Distance uses FromSoftware's exact linear GPARAM meters (100..200 m Yharnam, 300..600 m Cainhurst) so mid-ground architecture stays crisp in 1440p/4K.",
                "По умолчанию — точная кривая PS4 2048-LUT (50..99 м в Центральном Ярнаме). "
                "Честная дистанция — реальные метры GPARAM без квантования PS4 (100..200 м Ярнам, 300..600 м Кейнхерст): средние здания остаются чёткими в 1440p/4K."));
            float dof_str = s.native_dof_strength.load(std::memory_order_relaxed);
            if (ImGui::SliderFloat(
                    BbSettings::MenuText("Depth of Field Strength (1.00 = Original)",
                                         "Сила глубины резкости DoF (1.00 = оригинал)"),
                    &dof_str, 0.00f, 3.00f, "%.2fx")) {
                s.native_dof_strength.store(std::clamp(dof_str, 0.00f, 3.00f),
                                            std::memory_order_relaxed);
                s.native_postfx_tuning_chosen = true;
                MarkDirty();
            }
            float dof_dist = s.native_dof_distance.load(std::memory_order_relaxed);
            if (ImGui::SliderFloat(
                    BbSettings::MenuText("Depth of Field Distance (1.00 = Original)",
                                         "Дистанция начала DoF (1.00 = оригинал)"),
                    &dof_dist, 0.25f, 3.00f, "%.2fx")) {
                s.native_dof_distance.store(std::clamp(dof_dist, 0.25f, 3.00f),
                                            std::memory_order_relaxed);
                s.native_postfx_tuning_chosen = true;
                MarkDirty();
            }
            bool dbg_vis = s.native_mb_debug_vis.load(std::memory_order_relaxed);
            if (ImGui::Checkbox(
                    BbSettings::MenuText("Debug: Show Velocity Map (Cam=R/G, ObjMask=B, ObjVel=Y)",
                                         "Отладка: Карта скоростей (Мир=R/G, Маска=Синий, Герой=Жёлтый)"),
                    &dbg_vis)) {
                s.native_postfx_tuning_chosen = true;
                Store(s.native_mb_debug_vis, dbg_vis, true);
            }
        }
        {
            const int eff_up = BbSettings::EffectiveUpscaler();
            const bool reactive_supported =
                eff_up == BbSettings::UpscalerFsr3 || BbSettings::IsFsr4(eff_up) ||
                eff_up == BbSettings::UpscalerTaa;
            const bool mask_enabled =
                reactive_supported && s.reactive.load(std::memory_order_relaxed);
            ImGui::BeginDisabled(!mask_enabled);
            bool show_mask = s.debug_view == BbSettings::DebugReactive;
            if (ImGui::Checkbox(
                    BbSettings::MenuText("Show reactive mask (debug)",
                                         "Показать маску реактивности (отладка)"),
                    &show_mask)) {
                s.debug_view = show_mask ? BbSettings::DebugReactive : BbSettings::DebugNone;
            }
            ImGui::EndDisabled();
            if (show_mask && mask_enabled) {
                const u8 rstat = s.dbg_reactive_status.load(std::memory_order_relaxed);
                if (rstat == 1u) {
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(0.35f, 0.95f, 0.45f, 1.0f), "%s",
                                       BbSettings::MenuText("[active]", "[активна]"));
                } else if (rstat == 2u) {
                    ImGui::SameLine();
                    ImGui::TextColored(
                        ImVec4(1.0f, 0.80f, 0.30f, 1.0f), "%s",
                        BbSettings::MenuText("[no transparent VFX in frame]",
                                             "[нет прозрачных эффектов в кадре]"));
                }
            } else if (!mask_enabled) {
                ImGui::SameLine();
                ImGui::TextDisabled(
                    "%s", BbSettings::MenuText("(requires FSR 3.1/4 or TAA + Reactive mask)",
                                               "(нужен FSR 3.1/4 или TAA + Маска реактивности)"));
            }

            const bool temporal_needed = BbSettings::TemporalMotionNeeded();
            ImGui::BeginDisabled(!temporal_needed);
            bool show_motion = s.debug_view == BbSettings::DebugMotion;
            if (ImGui::Checkbox(BbSettings::MenuText("Show motion vectors (debug)",
                                                     "Показать векторы движения (отладка)"),
                                &show_motion)) {
                s.debug_view = show_motion ? BbSettings::DebugMotion : BbSettings::DebugNone;
            }
            Hint(BbSettings::MenuText(
                "Red/green: horizontal/vertical motion (8 pixels = full brightness). "
                "Blue: the pixel received an accurate object vector, not just camera motion. "
                "The upscaler treats a moving object with no blue or red/green as "
                "stationary, causing trails.",
                "Красный/зелёный: движение по горизонтали/вертикали (8 пикселей = полная яркость). "
                "Синий: пиксель получил точный вектор объекта, а не только движение камеры. "
                "Движущийся предмет без синего и без красного/зелёного апскейлер считает "
                "неподвижным, отсюда шлейф."));
            ImGui::EndDisabled();
        }
        ImGui::Spacing();
        {
            const bool busy = Vulkan::GpuProfiler::IsManualCaptureActive();
            if (busy) {
                ImGui::BeginDisabled();
                ImGui::Button(BbSettings::MenuText("Capturing GPU Bottlenecks (120f)...",
                                                   "Сбор GPU-профиля (120 кадров)..."));
                ImGui::EndDisabled();
            } else if (ImGui::Button(BbSettings::MenuText(
                           "Dump ALL GPU Passes & Draws (120f -> logs/gpu_profile_dump_*.txt)",
                           "Выгрузить ВСЕ GPU-проходы и дроуколы (120f -> logs/gpu_profile_dump_*.txt)"))) {
                Vulkan::GpuProfiler::RequestManualCapture(true);
            }
            const u32 n_lbl = Vulkan::GpuProfiler::GetLastManualLabelCount();
            const u32 n_drw = Vulkan::GpuProfiler::GetLastManualDrawCount();
            if (!busy && n_lbl > 0u) {
                const std::string dump_path = Vulkan::GpuProfiler::GetLastManualDumpPath();
                const auto slash = dump_path.find_last_of("/\\");
                const std::string short_name =
                    (slash != std::string::npos) ? dump_path.substr(slash + 1) : dump_path;
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f),
                                   "OK -> %s (%u passes, %u shaders)",
                                   short_name.empty() ? "gpu_profile_dump.txt" : short_name.c_str(),
                                   n_lbl, n_drw);
            }
        }
        ImGui::Spacing();
        {
            ImGui::SeparatorText(BbSettings::MenuText("Hardware Ray Tracing (Stage 2 BVH)",
                                                      "Аппаратный Ray Tracing (Stage 2 BVH)"));
            const auto rt_stats = Vulkan::VkRtAccelManager::SnapshotStatsGlobal();
            if (rt_stats.hw_supported) {
                ImGui::TextColored(
                    ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                    BbSettings::MenuText(
                        "HW RT: VK_KHR_acceleration_structure + VK_KHR_ray_query Ready",
                        "HW RT: VK_KHR_acceleration_structure + VK_KHR_ray_query готов"));
            } else if (rt_stats.disabled_by_env) {
                ImGui::TextColored(
                    ImVec4(1.0f, 0.78f, 0.28f, 1.0f), "%s",
                    BbSettings::MenuText("HW RT: Disabled via BB_HW_RT=0 (non-RT fallback)",
                                         "HW RT: Отключён через BB_HW_RT=0 (non-RT режим)"));
            } else {
                ImGui::TextDisabled(
                    "%s",
                    BbSettings::MenuText("HW RT: Not supported on this GPU / driver",
                                         "HW RT: Не поддерживается этим GPU / драйвером"));
            }

            ImGui::BeginDisabled(!rt_stats.hw_supported);
            int rt_dbg = BbSettings::EffectiveRtBvhDebugMode();
            const char* rt_dbg_items[] = {
                BbSettings::MenuText("Off", "Выкл"),
                BbSettings::MenuText("World Normals", "Мировые нормали (World Normals)"),
                BbSettings::MenuText("Bindless Albedo", "Альбедо Bindless Set 2"),
                BbSettings::MenuText("Alpha-Cutout & Masks", "Альфа-вырезы и маски (Cutout/Masks)"),
                BbSettings::MenuText("360° Rear Mirror", "Зеркало 360° назад (Rear Mirror)"),
                BbSettings::MenuText("Smooth Normal / Terminator",
                                     "Гладкие нормали / Shadow Terminator"),
                BbSettings::MenuText("Emissive Lights (PT-2B)",
                                     "Светящиеся объекты (PT-2B)"),
                BbSettings::MenuText("Radiance Hash Grid (PT-3A)",
                                     "Мировой кэш света Hash Grid (PT-3A)"),
            };
            if (ImGui::Combo(BbSettings::MenuText("RT BVH Debug View", "Отладка RT BVH (Рентген)"),
                             &rt_dbg, rt_dbg_items, 8)) {
                BbSettings::SetRtBvhDebugMode(rt_dbg);
            }
            Hint(BbSettings::MenuText(
                "Developer RT BVH X-Ray (0.00 ms / 0 B VRAM when Off). Inspects Static World BLAS, "
                "Dynamic Skinned BLAS, Bindless Set 2 UV0/Albedo, Alpha-Cutout pass-through, "
                "360-degree off-camera TLAS coverage, Shadow Terminator offset, and extracted "
                "Emissive Lights (glowing windows, stained glass, live 3D fires & torches).",
                "Рентген RT BVH для отладки (0.00 мс и 0 Б VRAM при Выкл). Показывает статические "
                "и динамические BLAS, Bindless Set 2 текстуры, альфа-вырезы решёток/листвы, "
                "360° покрытие TLAS за спиной камеры, смещение Shadow Terminator и извлечённые "
                "источники света (окна, витражи, живой 3D-огонь и факелы)."));
            int rt_sh_dbg = BbSettings::EffectiveRtShadowsDebugMode();
            const char* rt_sh_dbg_items[] = {
                BbSettings::MenuText("Off", "Выкл"),
                BbSettings::MenuText("Final (No DoF)", "Итоговый рендер (Без DoF)"),
                BbSettings::MenuText("Split (Left: Vanilla | Right: RT)",
                                     "Сплит (Слева: Ваниль | Справа: RT)"),
                BbSettings::MenuText("Moon RT Visibility", "Маска лунных RT-теней (Moon Vis)"),
                BbSettings::MenuText("Local Lights RT Visibility",
                                     "Маска локальных RT-теней (Local Vis)"),
            };
            if (ImGui::Combo(
                    BbSettings::MenuText("RT Shadows Debug View", "Отладка RT-теней"),
                    &rt_sh_dbg, rt_sh_dbg_items, 5)) {
                BbSettings::SetRtShadowsDebugMode(rt_sh_dbg);
            }
            int rtao_dbg = BbSettings::EffectiveRtaoDebugMode();
            const char* rtao_dbg_items[] = {
                BbSettings::MenuText("Off", "Выкл"),
                BbSettings::MenuText("Final (No DoF)", "Итоговый рендер (Без DoF)"),
                BbSettings::MenuText("Split (Left: Off | Right: RTAO)",
                                     "Сплит (Слева: Выкл | Справа: RTAO)"),
                BbSettings::MenuText("Hardware RTAO Only", "Только аппаратное RTAO"),
            };
            if (ImGui::Combo(
                    BbSettings::MenuText("RTAO Debug View", "Отладка RTAO"),
                    &rtao_dbg, rtao_dbg_items, 4)) {
                BbSettings::SetRtaoDebugMode(rtao_dbg);
            }
            int rt_rf_dbg = BbSettings::EffectiveRtReflectionsDebugMode();
            const char* rt_rf_dbg_items[] = {
                BbSettings::MenuText("Off", "Выкл"),
                BbSettings::MenuText("Final (No DoF)", "Итоговый рендер (Без DoF)"),
                BbSettings::MenuText("Split (Left: Vanilla IBL | Right: RT)",
                                     "Сплит (Слева: Ваниль | Справа: RT)"),
                BbSettings::MenuText("RT Reflections Only", "Только RT-отражения"),
                BbSettings::MenuText("Hit Distance & Source Mask",
                                     "Дистанция и источник попадания"),
            };
            if (ImGui::Combo(
                    BbSettings::MenuText("RT Reflections Debug View",
                                         "Отладка RT-отражений"),
                    &rt_rf_dbg, rt_rf_dbg_items, 5)) {
                BbSettings::SetRtReflectionsDebugMode(rt_rf_dbg);
            }
            int rt_gi_dbg = BbSettings::EffectiveRtGiDebugMode();
            const char* rt_gi_dbg_items[] = {
                BbSettings::MenuText("Off", "Выкл"),
                BbSettings::MenuText("Final (No DoF)", "Итоговый рендер (Без DoF)"),
                BbSettings::MenuText("Split (Left: Direct | Right: +RT-GI)",
                                     "Сплит (Слева: Прямой | Справа: +RT-GI)"),
                BbSettings::MenuText("RT-GI Irradiance Only", "Только отскок RT-GI"),
                BbSettings::MenuText("GI Hit Source Mask", "Карта источников RT-GI"),
            };
            if (ImGui::Combo(
                    BbSettings::MenuText("RT-GI Debug View", "Отладка RT-GI"),
                    &rt_gi_dbg, rt_gi_dbg_items, 5)) {
                BbSettings::SetRtGiDebugMode(rt_gi_dbg);
            }
            ImGui::EndDisabled();
            {
                bool align_sun_moon = BbSettings::EffectiveAlignSunMoon();
                if (ImGui::Checkbox(
                        BbSettings::MenuText(
                            "Align Sun/Moon Light to Sky Disc (Test)",
                            "Выровнять свет Луны/Солнца по диску в небе (Тест)"),
                        &align_sun_moon)) {
                    BbSettings::SetAlignSunMoon(align_sun_moon);
                }
                Hint(BbSettings::MenuText(
                    "Experimental 0.00 ms upstream hook: aligns the game's primary directional light "
                    "(both Sun and Moon across all phases/maps) to the actual 3D skybox disc. "
                    "Automatically updates CSM, RT Shadows, RT-GI bounces, RT Reflections, and "
                    "Volumetric Fog god rays together. Toggles cleanly live (not saved to ini).",
                    "Экспериментальный хук за 0.00 мс: направляет основной свет игры (и Солнце, и "
                    "Луну во всех фазах/локациях) строго от реального 3D-диска в небе. Сразу "
                    "синхронно перестраивает CSM, RT-тени, отскоки RT-GI, RT-отражения и лучи "
                    "объёмного тумана. Переключается на лету (не сохраняется в ini)."));
                if (align_sun_moon) {
                    bool hooks_ok = false, active = false, matched = false, parallax = false;
                    std::uint32_t map_id = 0u;
                    int visual_phase = -1;
                    float vaz = 0.0f, vel = 0.0f, aaz = 0.0f, ael = 0.0f;
                    std::uint64_t calls = 0ull;
                    BbGuestHooks::GetSunMoonAlignTelemetry(hooks_ok, active, matched, parallax,
                                                           map_id, visual_phase, vaz, vel, aaz, ael,
                                                           calls);
                    const char* phase_lbl = BbMoonAlign::PhaseShortName(visual_phase);
                    if (!hooks_ok) {
                        ImGui::TextColored(
                            ImVec4(1.0f, 0.55f, 0.35f, 1.0f), "%s",
                            BbSettings::MenuText("Sun/Moon Align: hooks not installed",
                                                 "Выравнивание Луны/Солнца: хуки не установлены"));
                    } else if (matched) {
                        ImGui::TextColored(
                            ImVec4(0.45f, 0.95f, 0.55f, 1.0f),
                            "CSM [m%02u_%02u/%s]: (%.1f,%+.1f) -> (%.1f,%+.1f)%s",
                            map_id / 100u, map_id % 100u, phase_lbl, vaz, vel, aaz, ael,
                            parallax ? " [3D]" : "");
                    } else {
                        ImGui::TextColored(
                            ImVec4(1.0f, 0.82f, 0.35f, 1.0f),
                            "CSM [m%02u_%02u/%s]: Unmatched (%.1f,%+.1f) [vanilla]",
                            map_id / 100u, map_id % 100u, phase_lbl, vaz, vel);
                    }
                    float az_off = BbSettings::Get().dbg_rt_align_sun_az_offset.load(
                        std::memory_order_relaxed);
                    float el_off = BbSettings::Get().dbg_rt_align_sun_el_offset.load(
                        std::memory_order_relaxed);
                    ImGui::SetNextItemWidth(160.0f);
                    if (ImGui::SliderFloat(
                            BbSettings::MenuText("Test Azimuth Offset##sun",
                                                 "Сдвиг азимута (Тест)##sun"),
                            &az_off, -180.0f, 180.0f, "%+.0f deg")) {
                        BbSettings::Get().dbg_rt_align_sun_az_offset.store(
                            az_off, std::memory_order_relaxed);
                    }
                    ImGui::SameLine();
                    if (ImGui::SmallButton(BbSettings::MenuText("Reset##sunoff", "Сброс##sunoff"))) {
                        BbSettings::Get().dbg_rt_align_sun_az_offset.store(
                            0.0f, std::memory_order_relaxed);
                        BbSettings::Get().dbg_rt_align_sun_el_offset.store(
                            0.0f, std::memory_order_relaxed);
                    }
                    ImGui::SetNextItemWidth(160.0f);
                    if (ImGui::SliderFloat(
                            BbSettings::MenuText("Test Elevation Offset##sun",
                                                 "Сдвиг высоты (Тест)##sun"),
                            &el_off, -30.0f, 50.0f, "%+.0f deg")) {
                        BbSettings::Get().dbg_rt_align_sun_el_offset.store(
                            el_off, std::memory_order_relaxed);
                    }
                }
                {
                    float baked_pct = BbSettings::EffectiveBakedLightmapScale() * 100.0f;
                    ImGui::SetNextItemWidth(160.0f);
                    if (ImGui::SliderFloat(
                            BbSettings::MenuText("Test Baked Lightmap Scale##rt",
                                                 "Масштаб запечки 2015 (Тест)##rt"),
                            &baked_pct, 0.0f, 100.0f, "%.0f%%")) {
                        BbSettings::SetBakedLightmapScale(baked_pct * 0.01f);
                    }
                    ImGui::SameLine();
                    if (ImGui::SmallButton(BbSettings::MenuText("0% RT##baked0", "0% RT##baked0"))) {
                        BbSettings::SetBakedLightmapScale(0.0f);
                    }
                    ImGui::SameLine();
                    if (ImGui::SmallButton(BbSettings::MenuText("100%##baked100", "100%##baked100"))) {
                        BbSettings::SetBakedLightmapScale(1.0f);
                    }
                    Hint(BbSettings::MenuText(
                        "Developer lighting test (0.00 ms, not saved to ini): fades Bloodborne's "
                        "2015 baked DOL1/DOL2 lightmaps, flat diffuse IBL, and unshadowed L1..L3 "
                        "fill lights from 100% (vanilla) down to 0% while smoothly handing sky "
                        "visibility & multi-bounce indirect light over to Hardware RT-GI.",
                        "Тест освещения (0.00 мс, не сохраняется в ini): плавно приглушает старую "
                        "запечку DOL1/DOL2 2015 года, плоский IBL и фейковые fill-лампы L1..L3 от "
                        "100% (оригинал) до 0%, одновременно передавая небо и отскоки света в RT-GI."));
                }
                {
                    int restir_mode = BbSettings::EffectiveRtRestirDiMode();
                    const char* restir_items[] = {
                        BbSettings::MenuText("Off", "Выкл"),
                        BbSettings::MenuText("Emissive Lights (Windows/Candles/Fire)",
                                             "Эмиссивный свет (Окна/Свечи/Огонь)"),
                        BbSettings::MenuText("Full Direct + Emissive (All Local Lights)",
                                             "Весь прямой + Эмиссивный (Все локальные лампы)"),
                    };
                    if (ImGui::Combo(
                            BbSettings::MenuText("Test ReSTIR DI (PT-2C)##rt",
                                                 "Тест ReSTIR DI (PT-2C)##rt"),
                            &restir_mode, restir_items, 3)) {
                        BbSettings::SetRtRestirDiMode(restir_mode);
                    }
                    Hint(BbSettings::MenuText(
                        "Stage PT-2C Spatiotemporal ReSTIR Direct Illumination (0.00 ms & 0 B VRAM "
                        "when Off; not saved to ini). Emissive Lights adds real ray-traced colored "
                        "lighting & soft shadows from stained glass, windows, candles, headstones, "
                        "bonfires, and torches. Full Direct + Emissive replaces raster local lights "
                        "with unified ReSTIR DI across ALL BTL Point/Spot + Emissive lights.",
                        "Этап PT-2C Spatiotemporal ReSTIR DI (0.00 мс и 0 Б VRAM при Выкл; не "
                        "сохраняется в ini). Эмиссивный свет добавляет настоящий RT-свет и мягкие "
                        "тени от витражей, окон, свечей, надгробий, костров и факелов. Весь прямой "
                        "заменяет растровые локальные лампы на единый ReSTIR DI для ВСЕХ ламп и эмиссивов."));
                    if (restir_mode > 0) {
                        int restir_dbg = BbSettings::EffectiveRtRestirDiDebugMode();
                        const char* restir_dbg_items[] = {
                            BbSettings::MenuText("Final", "Итоговый рендер"),
                            BbSettings::MenuText("Split (Left: Vanilla | Right: ReSTIR DI)",
                                                 "Сплит (Слева: Ванилла | Справа: ReSTIR DI)"),
                            BbSettings::MenuText("ReSTIR DI Irradiance Only",
                                                 "Только прямой свет ReSTIR DI"),
                        };
                        if (ImGui::Combo(
                                BbSettings::MenuText("ReSTIR DI Debug View##rt",
                                                     "Отладка ReSTIR DI##rt"),
                                &restir_dbg, restir_dbg_items, 3)) {
                            BbSettings::SetRtRestirDiDebugMode(restir_dbg);
                        }
                        float restir_pct = BbSettings::EffectiveRtRestirDiIntensity() * 100.0f;
                        ImGui::SetNextItemWidth(160.0f);
                        if (ImGui::SliderFloat(
                                BbSettings::MenuText("ReSTIR DI Intensity##rt",
                                                     "Яркость ReSTIR DI##rt"),
                                &restir_pct, 20.0f, 250.0f, "%.0f%%")) {
                            BbSettings::SetRtRestirDiIntensity(restir_pct * 0.01f);
                        }
                        ImGui::SameLine();
                        if (ImGui::SmallButton(BbSettings::MenuText("100%##rdi100", "100%##rdi100"))) {
                            BbSettings::SetRtRestirDiIntensity(1.0f);
                        }
                    }
                }
                {
                    // Quick A/B comparison bar + Jitter health guard for DLAA/DLSS-RR calibration.
                    {
                        static int s_last_rt_ab_preset = BbSettings::Values::RtPresetPathHigh;
                        const int cur_rt_preset = BbSettings::EffectiveRtPreset();
                        if (cur_rt_preset != BbSettings::Values::RtPresetOff) {
                            s_last_rt_ab_preset = cur_rt_preset;
                        }
                        if (BbSettings::TemporalMotionNeeded() &&
                            !s.jitter.load(std::memory_order_relaxed)) {
                            ImGui::TextColored(
                                ImVec4(1.0f, 0.78f, 0.25f, 1.0f), "%s",
                                BbSettings::MenuText(
                                    "WARNING: Camera Jitter is OFF (degrades DLAA / DLSS-RR)!",
                                    "ВНИМАНИЕ: Jitter камеры ВЫКЛ (портит DLAA / DLSS-RR)!"));
                            ImGui::SameLine();
                            if (ImGui::SmallButton(BbSettings::MenuText("Enable Jitter##rtjit",
                                                                        "Включить Jitter##rtjit"))) {
                                Store(s.jitter, true, true);
                                BbSysInfo::LogSettingsIfChanged();
                            }
                        }
                        const char* ab_lbl =
                            (cur_rt_preset != BbSettings::Values::RtPresetOff)
                                ? BbSettings::MenuText("A/B: Switch to Vanilla (Off)##rtab",
                                                       "A/B: Переключить на Ваниллу (Выкл)##rtab")
                                : BbSettings::MenuText("A/B: Restore Last RT/PT##rtab",
                                                       "A/B: Вернуть последний RT/PT##rtab");
                        if (ImGui::SmallButton(ab_lbl)) {
                            const int target_p =
                                (cur_rt_preset != BbSettings::Values::RtPresetOff)
                                    ? BbSettings::Values::RtPresetOff
                                    : s_last_rt_ab_preset;
                            BbSettings::SetRtPreset(target_p);
                            BbGuestHooks::ApplyGameEffects();
                            BbSettings::Save();
                            BbSysInfo::LogSettingsIfChanged();
                        }
                        if (s.dlss_rr_supported.load(std::memory_order_acquire) &&
                            BbSettings::EffectiveUpscaler() == BbSettings::UpscalerDlss) {
                            ImGui::SameLine();
                            const bool rr_on =
                                s.dlss_ray_reconstruction.load(std::memory_order_relaxed);
                            if (ImGui::SmallButton(
                                    rr_on ? BbSettings::MenuText("DLSS-RR: ON -> Off##rtabrr",
                                                                 "DLSS-RR: ВКЛ -> Выкл##rtabrr")
                                          : BbSettings::MenuText("DLSS-RR: OFF -> On##rtabrr",
                                                                 "DLSS-RR: ВЫКЛ -> Вкл##rtabrr"))) {
                                Store(s.dlss_ray_reconstruction, !rr_on, true);
                                BbSysInfo::LogSettingsIfChanged();
                            }
                        }
                    }
                    int pt_mode = BbSettings::EffectiveRtPathTracerMode();
                    const char* pt_items[] = {
                        BbSettings::MenuText("Off", "Выкл"),
                        BbSettings::MenuText("Low (Half-Res 1B + Hash Read)",
                                             "Низкий (1/2 Разр. 1 отскок + Хэш-кэш)"),
                        BbSettings::MenuText("Medium (Half-Res 2B + Hash R/W + GGX)",
                                             "Средний (1/2 Разр. 2 отскока + Хэш R/W + GGX)"),
                        BbSettings::MenuText("High (1.5 spp RIS + 2B Shadow + Hash R/W)",
                                             "Высокий (1.5 spp RIS + 2B Тени + Хэш R/W)"),
                    };
                    if (ImGui::Combo(
                            BbSettings::MenuText("Test Path Tracing (PT-3B)##rt",
                                                 "Тест Path Tracing (PT-3B)##rt"),
                            &pt_mode, pt_items, 4)) {
                        // Always route through the visible Ray Tracing preset (no hidden overlay
                        // on top of Hybrid): Off only leaves Path Tracing when it is active.
                        const bool pt_active = BbSettings::IsPathTracingPreset();
                        if (pt_mode > 0 || pt_active) {
                            BbSettings::SetRtPreset(pt_mode == 0
                                                        ? BbSettings::Values::RtPresetOff
                                                        : (BbSettings::Values::RtPresetPathLow + pt_mode - 1));
                            BbGuestHooks::ApplyGameEffects();
                            BbSettings::Save();
                            BbSysInfo::LogSettingsIfChanged();
                        }
                    }
                    Hint(BbSettings::MenuText(
                        "Stage PT-3B/3C Unified Multi-Bounce Path Tracing + ReSTIR GI (0.00 ms & "
                        "0 B VRAM when Off). Also available directly in Effects -> Ray Tracing "
                        "(Path Tracing: Low / Medium / High). Automatically enables Align Sun/Moon, "
                        "0% baked lightmaps + 0% flat specular IBL, ReSTIR DI Full Direct+Emissive, "
                        "and Radiance Hash Grid while replacing separate RTAO, RT-GI, and RT Reflections.",
                        "Этап PT-3B/3C Единый многоотскоковый Path Tracing + ReSTIR GI (0.00 мс и "
                        "0 Б VRAM при Выкл). Также доступен напрямую в Эффекты -> Трассировка лучей "
                        "(Path Tracing: Низкий / Средний / Высокий). Автоматически включает Align "
                        "Sun/Moon, 0% запечки + 0% плоского IBL, ReSTIR DI и 3D Radiance Hash Grid."));
                    if (pt_mode > 0) {
                        int pt_dbg = BbSettings::EffectiveRtPathTracerDebugMode();
                        const char* pt_dbg_items[] = {
                            BbSettings::MenuText("Final", "Итоговый рендер"),
                            BbSettings::MenuText("Split (Left: Direct Only | Right: Path Traced)",
                                                 "Сплит (Слева: Только прямой | Справа: Path Tracing)"),
                            BbSettings::MenuText("Indirect Diffuse GI Only",
                                                 "Только непрямой Diffuse GI"),
                            BbSettings::MenuText("Indirect Specular Reflections Only",
                                                 "Только непрямые Specular отражения"),
                            BbSettings::MenuText("Combined Indirect (Diffuse + Specular)",
                                                 "Весь непрямой свет (Diffuse + Specular)"),
                            BbSettings::MenuText("Multi-Bounce Source (Green=Hash, Blue=1B, Yel=Sky)",
                                                 "Источник отскоков (Зел=Хэш, Син=1B, Жел=Небо)"),
                        };
                        if (ImGui::Combo(
                                BbSettings::MenuText("Path Tracing Debug View##rt",
                                                     "Отладка Path Tracing##rt"),
                                &pt_dbg, pt_dbg_items, 6)) {
                            BbSettings::SetRtPathTracerDebugMode(pt_dbg);
                        }
                        float pt_pct = BbSettings::EffectiveRtPathTracerIntensity() * 100.0f;
                        ImGui::SetNextItemWidth(160.0f);
                        if (ImGui::SliderFloat(
                                BbSettings::MenuText("Path Tracing Bounce Intensity##rt",
                                                     "Яркость отскоков PT##rt"),
                                &pt_pct, 20.0f, 250.0f, "%.0f%%")) {
                            BbSettings::SetRtPathTracerIntensity(pt_pct * 0.01f);
                        }
                        ImGui::SameLine();
                        if (ImGui::SmallButton(BbSettings::MenuText("100%##pt100", "100%##pt100"))) {
                            BbSettings::SetRtPathTracerIntensity(1.0f);
                        }

                        if (ImGui::TreeNode(BbSettings::MenuText(
                                "PT Live Calibration & Tuning##rtcal",
                                "Живая калибровка Path Tracing##rtcal"))) {
                            float spec_pct = BbSettings::EffectiveRtPtSpecIntensity() * 100.0f;
                            ImGui::SetNextItemWidth(160.0f);
                            if (ImGui::SliderFloat(
                                    BbSettings::MenuText("Specular Reflection Scale##rtcal",
                                                         "Яркость отражений (Spec)##rtcal"),
                                    &spec_pct, 0.0f, 250.0f, "%.0f%%")) {
                                s.dbg_rt_pt_spec_intensity.store(spec_pct * 0.01f,
                                                                 std::memory_order_relaxed);
                            }
                            ImGui::SameLine();
                            if (ImGui::SmallButton("100%##ptsp100")) {
                                s.dbg_rt_pt_spec_intensity.store(1.0f, std::memory_order_relaxed);
                            }

                            float sky_s = BbSettings::EffectiveRtPtSkyScale();
                            ImGui::SetNextItemWidth(160.0f);
                            if (ImGui::SliderFloat(
                                    BbSettings::MenuText("Sky Dome Bounce Scale##rtcal",
                                                         "Яркость неба в PT##rtcal"),
                                    &sky_s, 0.0f, 2.0f, "%.2f")) {
                                s.dbg_rt_pt_sky_scale.store(sky_s, std::memory_order_relaxed);
                            }
                            ImGui::SameLine();
                            if (ImGui::SmallButton("0.78##ptskydef")) {
                                s.dbg_rt_pt_sky_scale.store(0.78f, std::memory_order_relaxed);
                            }

                            bool mb_auto =
                                s.dbg_rt_pt_multibounce_gain.load(std::memory_order_relaxed) < 0.0f;
                            if (ImGui::Checkbox(BbSettings::MenuText("Auto##ptmbauto",
                                                                     "Авто##ptmbauto"),
                                                &mb_auto)) {
                                s.dbg_rt_pt_multibounce_gain.store(
                                    mb_auto ? -1.0f
                                            : BbSettings::EffectiveRtPtMultiBounceGain(pt_mode),
                                    std::memory_order_relaxed);
                            }
                            ImGui::SameLine();
                            float mb_pct = BbSettings::EffectiveRtPtMultiBounceGain(pt_mode) * 100.0f;
                            ImGui::BeginDisabled(mb_auto);
                            ImGui::SetNextItemWidth(140.0f);
                            if (ImGui::SliderFloat(
                                    BbSettings::MenuText("Hash Multi-Bounce Gain##rtcal",
                                                         "Отскок Hash Grid (2B+)##rtcal"),
                                    &mb_pct, 0.0f, 72.0f, "%.0f%%")) {
                                s.dbg_rt_pt_multibounce_gain.store(mb_pct * 0.01f,
                                                                   std::memory_order_relaxed);
                            }
                            ImGui::EndDisabled();

                            float floor_v = BbSettings::EffectiveRtPtDarkFloor();
                            ImGui::SetNextItemWidth(160.0f);
                            if (ImGui::SliderFloat(
                                    BbSettings::MenuText("Dark Tunnel Floor##rtcal",
                                                         "Пол яркости в пещерах##rtcal"),
                                    &floor_v, 0.0f, 0.040f, "%.3f")) {
                                s.dbg_rt_pt_dark_floor.store(floor_v, std::memory_order_relaxed);
                            }
                            ImGui::SameLine();
                            if (ImGui::SmallButton("0.008##ptflrdef")) {
                                s.dbg_rt_pt_dark_floor.store(0.008f, std::memory_order_relaxed);
                            }

                            bool sg_auto =
                                s.dbg_rt_pt_spec_gloss_min.load(std::memory_order_relaxed) < 0.0f;
                            if (ImGui::Checkbox(BbSettings::MenuText("Auto##ptsgauto",
                                                                     "Авто##ptsgauto"),
                                                &sg_auto)) {
                                s.dbg_rt_pt_spec_gloss_min.store(
                                    sg_auto ? -1.0f
                                            : BbSettings::EffectiveRtPtSpecGlossMin(pt_mode),
                                    std::memory_order_relaxed);
                            }
                            ImGui::SameLine();
                            float sg_v = BbSettings::EffectiveRtPtSpecGlossMin(pt_mode);
                            ImGui::BeginDisabled(sg_auto);
                            ImGui::SetNextItemWidth(140.0f);
                            if (ImGui::SliderFloat(
                                    BbSettings::MenuText("Spec Gloss Cutoff##rtcal",
                                                         "Порог глянца Spec##rtcal"),
                                    &sg_v, 0.10f, 0.70f, "%.2f")) {
                                s.dbg_rt_pt_spec_gloss_min.store(sg_v, std::memory_order_relaxed);
                            }
                            ImGui::EndDisabled();

                            float ff_d = BbSettings::EffectiveRtPtFireflyDiff();
                            ImGui::SetNextItemWidth(160.0f);
                            if (ImGui::SliderFloat(
                                    BbSettings::MenuText("Firefly Clamp (Diff)##rtcal",
                                                         "Клэмп светлячков (Diff)##rtcal"),
                                    &ff_d, 0.5f, 12.0f, "%.1f")) {
                                s.dbg_rt_pt_firefly_diff.store(ff_d, std::memory_order_relaxed);
                            }
                            float ff_s = BbSettings::EffectiveRtPtFireflySpec();
                            ImGui::SetNextItemWidth(160.0f);
                            if (ImGui::SliderFloat(
                                    BbSettings::MenuText("Firefly Clamp (Spec)##rtcal",
                                                         "Клэмп светлячков (Spec)##rtcal"),
                                    &ff_s, 1.0f, 40.0f, "%.1f")) {
                                s.dbg_rt_pt_firefly_spec.store(ff_s, std::memory_order_relaxed);
                            }

                            const int cur_at = BbSettings::EffectiveRtPtAtrousOverride();
                            int at_idx = (cur_at == 0) ? 1 : (cur_at == 1 ? 2 : (cur_at == 3 ? 3 : 0));
                            const char* at_items[4] = {
                                BbSettings::MenuText("Auto (RR=1 / Off=3)",
                                                     "Авто (RR=1 / Выкл=3)"),
                                BbSettings::MenuText("0 Passes (Raw -> DLSS-RR)",
                                                     "0 проходов (Сырой -> DLSS-RR)"),
                                BbSettings::MenuText("1 Pass (Light)", "1 проход (Лёгкий)"),
                                BbSettings::MenuText("3 Passes (Full)", "3 прохода (Полный)"),
                            };
                            if (ImGui::Combo(
                                    BbSettings::MenuText("PT A-Trous Denoiser##rtcal",
                                                         "Проходы шумодава A-Trous##rtcal"),
                                    &at_idx, at_items, 4)) {
                                static constexpr int kAtVals[4] = {-1, 0, 1, 3};
                                s.dbg_rt_pt_atrous_override.store(kAtVals[at_idx],
                                                                  std::memory_order_relaxed);
                            }

                            int sh2_m = BbSettings::EffectiveRtPtSh2Mode();
                            const char* sh2_items[3] = {
                                BbSettings::MenuText("Auto (On Med/High)", "Авто (Вкл Med/High)"),
                                BbSettings::MenuText("Force Off (Faster Trace)",
                                                     "Выкл (Быстрее Trace)"),
                                BbSettings::MenuText("Force On (2B Shadows)",
                                                     "Вкл (Тени 2-го отскока)"),
                            };
                            if (ImGui::Combo(
                                    BbSettings::MenuText("2nd-Bounce Shadow Rays (Sh2)##rtcal",
                                                         "Тени 2-го отскока (Sh2)##rtcal"),
                                    &sh2_m, sh2_items, 3)) {
                                s.dbg_rt_pt_sh2_mode.store(sh2_m, std::memory_order_relaxed);
                            }

                            if (ImGui::SmallButton(BbSettings::MenuText(
                                    "Reset All PT Calibration##rtcalrst",
                                    "Сбросить всю калибровку PT##rtcalrst"))) {
                                BbSettings::ResetRtPathTracerCalibration();
                            }
                            ImGui::TreePop();
                        }
                    }
                    if (s.dlss_rr_supported.load(std::memory_order_acquire)) {
                        const int cur_rrp = BbSettings::EffectiveDlssRrPreset();
                        int rrp_idx = (cur_rrp == 4) ? 1 : (cur_rrp == 5 ? 2 : (cur_rrp == 6 ? 3 : 0));
                        const char* rrp_items[4] = {
                            "Auto / Default (Latest Transformer)",
                            "Preset D (Transformer)",
                            "Preset E (Latest Transformer)",
                            "Preset F (RR2 Model)",
                        };
                        if (ImGui::Combo("DLSS-RR Model Preset##rt", &rrp_idx, rrp_items, 4)) {
                            static constexpr int kRrpVals[4] = {0, 4, 5, 6};
                            Store(s.dlss_rr_preset, kRrpVals[rrp_idx], true);
                        }
                        const bool rr_live = BbStats::dlss_rr_active.load(std::memory_order_relaxed);
                        const double rr_mib =
                            double(BbStats::dlss_rr_guide_vram_bytes.load(std::memory_order_relaxed)) /
                            (1024.0 * 1024.0);
                        ImGui::TextDisabled("DLSS-RR: %s | Preset=%d | Guides VRAM: %.1f MiB",
                                            rr_live ? "ACTIVE" : "Idle",
                                            BbStats::dlss_rr_preset_used.load(std::memory_order_relaxed),
                                            rr_mib);
                    }
                }
            }
            if (rt_stats.active || rt_stats.TotalVramBytes() > 0u) {
                const double vram_mib = static_cast<double>(rt_stats.TotalVramBytes()) / (1024.0 * 1024.0);
                ImGui::TextDisabled(
                    "BLAS: Static %u/%u cmp (pend %u) | Dyn %u (refit %u) | TLAS: %u "
                    "(Opq %u / Cut %u / Skin %u / Prop %u) | VRAM: %.1f MiB",
                    rt_stats.static_blas_compacted, rt_stats.static_blas_total,
                    rt_stats.static_blas_pending_build, rt_stats.dynamic_blas_active,
                    rt_stats.dynamic_blas_refit_this_frame, rt_stats.tlas_total,
                    rt_stats.tlas_static_opaque, rt_stats.tlas_static_cutout,
                    rt_stats.tlas_skinned, rt_stats.tlas_dynamic_prop, vram_mib);
            }
            const auto rt_sh = Vulkan::VkRtShadowsPass::SnapshotStatsGlobal();
            if (rt_sh.active || rt_sh.vram_bytes > 0u) {
                const double sh_mib = static_cast<double>(rt_sh.vram_bytes) / (1024.0 * 1024.0);
                ImGui::TextDisabled(
                    "RT Shadows: %.2f ms (Moon %.2f/%.2f/%.2f | Local %.2f/%.2f/%.2f) | "
                    "LocLights %u (Cubes %u) | VRAM: %.1f MiB",
                    rt_sh.TotalMs(), rt_sh.ms_moon_trace, rt_sh.ms_moon_temporal,
                    rt_sh.MoonAtrousMs(), rt_sh.ms_local_trace, rt_sh.ms_local_temporal,
                    rt_sh.LocalAtrousMs(), rt_sh.rt_local_lights_frame,
                    rt_sh.cubemaps_bypassed_frame, sh_mib);
            }
            const auto rt_rf = Vulkan::VkRtReflectionsPass::SnapshotStatsGlobal();
            if (rt_rf.active || rt_rf.vram_bytes > 0u) {
                const double rf_mib = static_cast<double>(rt_rf.vram_bytes) / (1024.0 * 1024.0);
                const char* rf_tag =
                    rt_rf.hybrid_ssr
                        ? "Hybrid"
                        : (rt_rf.mode == 1u ? "LowRT"
                                            : (rt_rf.mode == 2u ? "AdaptRT" : "FullRT"));
                ImGui::TextDisabled(
                    "RT Refl [%s]: %.2f ms (Pre %.2f / Tr %.2f [S%.2f O%.2f C%.2f H%.2f] / Tp %.2f / AT %.2f / Cp %.2f) | "
                    "RT %.0f%% (SSR %u / Scr %u / Off %u / Sky %u) | VRAM: %.1f MiB",
                    rf_tag, rt_rf.total_ms, rt_rf.pre_ms,
                    rt_rf.trace_ms, rt_rf.ssr_ms, rt_rf.trace_opaque_ms, rt_rf.trace_cutout_ms,
                    rt_rf.shade_off_ms, rt_rf.temporal_ms, rt_rf.atrous_ms, rt_rf.composite_ms,
                    rt_rf.rt_fallback_pct, rt_rf.ssr_hits, rt_rf.rt_screen_reuse,
                    rt_rf.rt_offscreen_hits, rt_rf.sky_misses, rf_mib);
            }
            const auto rt_gi = Vulkan::VkRtGiPass::SnapshotStatsGlobal();
            if (rt_gi.rtao_active) {
                const double gi_mib = static_cast<double>(rt_gi.vram_bytes) / (1024.0 * 1024.0);
                ImGui::TextDisabled(
                    "RTAO%s: %.2f ms (Tr %.2f / Tp %.2f / At %.2f) | Rays %u | Occ %.0f%% | Pool: %.1f MiB",
                    rt_gi.rtao_fused ? " [Fused+GI]" : "", rt_gi.rtao_total_ms,
                    rt_gi.rtao_trace_ms, rt_gi.rtao_denoise_ms, rt_gi.rtao_upsample_ms,
                    rt_gi.rtao_rays, rt_gi.ao_occluded_pct, gi_mib);
            }
            if (rt_gi.active || (!rt_gi.rtao_active && rt_gi.vram_bytes > 0u)) {
                const double gi_mib = static_cast<double>(rt_gi.vram_bytes) / (1024.0 * 1024.0);
                const char* gi_tag =
                    (rt_gi.mode >= 3u) ? "High" : (rt_gi.mode == 2u ? "Med" : "Low");
                ImGui::TextDisabled(
                    "RT-GI [%s%s]: %.2f ms (Pre %.2f / Tr %.2f / Tp %.2f / AT %.2f / Cp %.2f) | "
                    "Rays %u (Scr %u / Off %u / Sky %u) | Pool: %.1f MiB",
                    gi_tag, rt_gi.rtao_fused ? "/Fused" : "", rt_gi.total_ms, rt_gi.pre_ms,
                    rt_gi.trace_ms, rt_gi.temporal_ms, rt_gi.atrous_ms, rt_gi.composite_ms,
                    rt_gi.traced_rays, rt_gi.screen_hits, rt_gi.offscreen_hits, rt_gi.sky_misses,
                    gi_mib);
            }
            const auto rt_em = Vulkan::VkRtEmissivePool::SnapshotStatsGlobal();
            if (rt_em.active || rt_em.vram_bytes > 0u) {
                const double em_mib = static_cast<double>(rt_em.vram_bytes) / (1024.0 * 1024.0);
                ImGui::TextDisabled(
                    "RT Emissive: %.2f ms (Ext %.2f / CDF %.2f) | Lights %u "
                    "(Mesh %u [Jobs %u] / Fire %u / VFX %u / Torch %u | BTL %u) | Flux %.1f | VRAM: %.1f MiB",
                    rt_em.TotalMs(), rt_em.ms_extract, rt_em.ms_cdf, rt_em.total_lights,
                    rt_em.mesh_tris, rt_em.mesh_jobs, rt_em.fire_emitters, rt_em.vfx_emitters,
                    rt_em.torch_emitters, rt_em.btl_lights, rt_em.total_flux, em_mib);
            }
            const auto rt_rdi = Vulkan::VkRtRestirDiPass::SnapshotStatsGlobal();
            if (rt_rdi.active || rt_rdi.vram_bytes > 0u) {
                const double rdi_mib = static_cast<double>(rt_rdi.vram_bytes) / (1024.0 * 1024.0);
                const char* rdi_tag = (rt_rdi.mode >= 2u) ? "Full+Em" : "Emissive";
                ImGui::TextDisabled(
                    "RT ReSTIR DI [%s]: %.2f ms (In %.2f / Sp %.2f / Tp %.2f / AT %.2f / Cp %.2f) | "
                    "Rays %u (Vis %.0f%% | Cfm %u | Em %u / BTL %u) | VRAM: %.1f MiB",
                    rdi_tag, rt_rdi.TotalMs(), rt_rdi.ms_initial, rt_rdi.ms_spatial,
                    rt_rdi.ms_temporal, rt_rdi.ms_atrous, rt_rdi.ms_composite, rt_rdi.traced_rays,
                    rt_rdi.VisiblePct(), rt_rdi.spatial_confirm_rays, rt_rdi.emissive_wins,
                    rt_rdi.btl_wins, rdi_mib);
            }
            const auto rt_hg = Vulkan::VkRtRadianceHashGrid::SnapshotStatsGlobal();
            if (rt_hg.active || rt_hg.vram_bytes > 0u) {
                const double hg_mib = static_cast<double>(rt_hg.vram_bytes) / (1024.0 * 1024.0);
                ImGui::TextDisabled(
                    "RT Hash Grid: %.2f ms (Inj %.2f / Res %.2f) | Cells %u/%u (%.1f%% | Upd %u | "
                    "Evict %u | Drop %u) | VRAM: %.1f MiB",
                    rt_hg.TotalMs(), rt_hg.ms_inject, rt_hg.ms_resolve, rt_hg.active_cells,
                    rt_hg.capacity, rt_hg.OccupancyPct(), rt_hg.updated_cells, rt_hg.evicted_cells,
                    rt_hg.dropped_collisions, hg_mib);
            }
            const auto rt_pt = Vulkan::VkPathTracerPass::SnapshotStatsGlobal();
            if (rt_pt.active || rt_pt.vram_bytes > 0u) {
                const double pt_mib = static_cast<double>(rt_pt.vram_bytes) / (1024.0 * 1024.0);
                const char* pt_tag = (rt_pt.mode >= 3u) ? "High"
                                                        : (rt_pt.mode == 2u ? "Med"
                                                                            : (rt_pt.mode == 1u ? "Low" : "Off"));
                ImGui::TextDisabled(
                    "RT Path Tracing [%s]: %.2f ms (Tr %.2f / RTp %.2f / RSp %.2f / DTp %.2f / "
                    "AT %.2f / Cp %.2f) | Diff %u Spec %u (HashGeo %.0f%% [All %.0f%% Sky %.0f%%] "
                    "Wr %u Cfm %u Sh2 %u) | VRAM: %.1f MiB",
                    pt_tag, rt_pt.TotalMs(), rt_pt.ms_trace, rt_pt.ms_restir_temp,
                    rt_pt.ms_restir_spat, rt_pt.ms_denoise_temp, rt_pt.ms_denoise_atrous,
                    rt_pt.ms_composite, rt_pt.diff_rays, rt_pt.spec_rays, rt_pt.HashGeoHitPct(),
                    rt_pt.HashHitPct(), rt_pt.SkyMissPct(), rt_pt.hash_writes,
                    rt_pt.spatial_confirm_rays, rt_pt.bounce_shadow_rays, pt_mib);
            }
        }
        ImGui::Spacing();
        {
            ImGui::SeparatorText(BbSettings::MenuText("GPU-Driven Tier 1/2 (A/B)",
                                                      "GPU-Driven Tier 1/2 (A/B)"));
            bool force_legacy_shadow =
                s.dbg_shadow_mdi_force_legacy.load(std::memory_order_relaxed);
            bool force_legacy_gbuf = s.dbg_gbuf_mdi_force_legacy.load(std::memory_order_relaxed);
            bool force_legacy_cl =
                s.dbg_clustered_lights_force_legacy.load(std::memory_order_relaxed);
            bool force_legacy_skin =
                s.dbg_gpu_skinning_force_legacy.load(std::memory_order_relaxed);
            bool force_legacy_skin_gbuf =
                s.dbg_skin_gbuf_force_legacy.load(std::memory_order_relaxed);
            bool force_legacy_skin_vel =
                s.dbg_skin_vel_force_legacy.load(std::memory_order_relaxed);
            bool force_legacy_hiz = !s.dbg_gbuf_mdi_hiz_enable.load(std::memory_order_relaxed);
            bool force_legacy_lod =
                !s.dbg_gbuf_mdi_gpu_lod_enable.load(std::memory_order_relaxed);
            bool force_off_depth_prepass =
                s.dbg_gbuf_mdi_depth_prepass_force_off.load(std::memory_order_relaxed);
            {
                const int initial_legacy_cnt =
                    (force_legacy_shadow ? 1 : 0) + (force_legacy_gbuf ? 1 : 0) +
                    (force_legacy_cl ? 1 : 0) + (force_legacy_skin ? 1 : 0) +
                    (force_legacy_skin_gbuf ? 1 : 0) + (force_legacy_skin_vel ? 1 : 0) +
                    (force_legacy_hiz ? 1 : 0) + (force_legacy_lod ? 1 : 0);
                bool all_legacy = (initial_legacy_cnt == 8);
                if (ImGui::Checkbox(BbSettings::MenuText("ALL GPU-Driven: Force Legacy (A/B)",
                                                         "ВСЕ GPU-Driven: Принуд. Legacy (A/B)"),
                                    &all_legacy)) {
                    s.dbg_shadow_mdi_force_legacy.store(all_legacy, std::memory_order_relaxed);
                    s.dbg_gbuf_mdi_force_legacy.store(all_legacy, std::memory_order_relaxed);
                    s.dbg_clustered_lights_force_legacy.store(all_legacy,
                                                              std::memory_order_relaxed);
                    s.dbg_gpu_skinning_force_legacy.store(all_legacy, std::memory_order_relaxed);
                    s.dbg_skin_gbuf_force_legacy.store(all_legacy, std::memory_order_relaxed);
                    s.dbg_skin_vel_force_legacy.store(all_legacy, std::memory_order_relaxed);
                    s.dbg_gbuf_mdi_hiz_enable.store(!all_legacy, std::memory_order_relaxed);
                    s.dbg_gbuf_mdi_gpu_lod_enable.store(!all_legacy, std::memory_order_relaxed);
                    Vulkan::Runtime::BumpLocalShadowStaticEpoch();
                    force_legacy_shadow = all_legacy;
                    force_legacy_gbuf = all_legacy;
                    force_legacy_cl = all_legacy;
                    force_legacy_skin = all_legacy;
                    force_legacy_skin_gbuf = all_legacy;
                    force_legacy_skin_vel = all_legacy;
                    force_legacy_hiz = all_legacy;
                    force_legacy_lod = all_legacy;
                }
                const int shown_legacy_cnt =
                    (force_legacy_shadow ? 1 : 0) + (force_legacy_gbuf ? 1 : 0) +
                    (force_legacy_cl ? 1 : 0) + (force_legacy_skin ? 1 : 0) +
                    (force_legacy_skin_gbuf ? 1 : 0) + (force_legacy_skin_vel ? 1 : 0) +
                    (force_legacy_hiz ? 1 : 0) + (force_legacy_lod ? 1 : 0);
                ImGui::SameLine();
                ImGui::TextDisabled("(%d/8 Legacy)", shown_legacy_cnt);
            }

            const auto shadow_mdi_mode = Vulkan::GetShadowMdiMode();
            const bool shadow_mdi_active_env = (shadow_mdi_mode == Vulkan::ShadowMdiMode::Active);
            ImGui::BeginDisabled(!shadow_mdi_active_env);
            if (ImGui::Checkbox(BbSettings::MenuText("Shadow MDI: Force Legacy (A/B)",
                                                     "Shadow MDI: Принуд. Legacy (A/B)"),
                                &force_legacy_shadow)) {
                s.dbg_shadow_mdi_force_legacy.store(force_legacy_shadow,
                                                    std::memory_order_relaxed);
                Vulkan::Runtime::BumpLocalShadowStaticEpoch();
            }
            ImGui::EndDisabled();
            if (shadow_mdi_mode == Vulkan::ShadowMdiMode::Off) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(BB_GPU_SHADOW_MDI=0 at startup)",
                                                               "(BB_GPU_SHADOW_MDI=0 при старте)"));
            } else if (shadow_mdi_mode == Vulkan::ShadowMdiMode::DryRunAudit) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(BB_GPU_SHADOW_MDI=2 Dry-Run)",
                                                               "(BB_GPU_SHADOW_MDI=2 аудит)"));
            }

            const auto gbuf_mdi_mode = Vulkan::GetGbufMdiMode();
            const bool gbuf_mdi_active_env = (gbuf_mdi_mode == Vulkan::GbufMdiMode::Active);
            ImGui::BeginDisabled(!gbuf_mdi_active_env);
            if (ImGui::Checkbox(BbSettings::MenuText("G-Buffer MDI: Force Legacy (A/B)",
                                                     "G-Buffer MDI: Принуд. Legacy (A/B)"),
                                &force_legacy_gbuf)) {
                s.dbg_gbuf_mdi_force_legacy.store(force_legacy_gbuf, std::memory_order_relaxed);
            }
            ImGui::EndDisabled();
            if (gbuf_mdi_mode == Vulkan::GbufMdiMode::Off) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(BB_GPU_GBUF_MDI=0 at startup)",
                                                               "(BB_GPU_GBUF_MDI=0 при старте)"));
            } else if (gbuf_mdi_mode == Vulkan::GbufMdiMode::DryRunAudit) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(BB_GPU_GBUF_MDI=2 Dry-Run)",
                                                               "(BB_GPU_GBUF_MDI=2 аудит)"));
            } else if (Vulkan::StaticMeshRegistry::IsGbufMotionOrProxyBlockedGlobal() ||
                       !Vulkan::BindlessRegistry::IsAvailableGlobal()) {
                ImGui::SameLine();
                ImGui::TextDisabled(
                    "%s", BbSettings::MenuText("(Auto-fallback: G-Buffer target/Bindless unavailable)",
                                               "(Авто-фоллбэк: цель G-Buffer/Bindless недоступна)"));
            }

            const auto cl_mode = Vulkan::GetClusteredLightsMode();
            const bool cl_active_env = (cl_mode == Vulkan::ClusteredLightsMode::Active);
            ImGui::BeginDisabled(!cl_active_env);
            if (ImGui::Checkbox(BbSettings::MenuText("Clustered Lights: Force Legacy (A/B)",
                                                     "Clustered Lights: Принуд. Legacy (A/B)"),
                                &force_legacy_cl)) {
                s.dbg_clustered_lights_force_legacy.store(force_legacy_cl,
                                                          std::memory_order_relaxed);
            }
            ImGui::EndDisabled();
            if (cl_mode == Vulkan::ClusteredLightsMode::Off) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(BB_GPU_CLUSTERED_LIGHTS=0 at startup)",
                                                               "(BB_GPU_CLUSTERED_LIGHTS=0 при старте)"));
            } else if (cl_mode == Vulkan::ClusteredLightsMode::Audit) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(BB_GPU_CLUSTERED_LIGHTS=2 Audit)",
                                                               "(BB_GPU_CLUSTERED_LIGHTS=2 аудит)"));
            } else if (Vulkan::VkClusteredLightPass::SnapshotTelemetryGlobal().recent_overflow) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(Auto-fallback: cluster overflow)",
                                                               "(Авто-фоллбэк: переполнение кластера)"));
            }

            const auto skin_mode = Vulkan::GetGpuSkinningMode();
            // Step 3.2A: live A/B toggle switches Skinned Shadow MDI + legacy skip without restart.
            ImGui::BeginDisabled(skin_mode != Vulkan::GpuSkinningMode::Active);
            if (ImGui::Checkbox(BbSettings::MenuText("GPU Skinning: Force Legacy (A/B)",
                                                     "GPU Skinning: Принуд. Legacy (A/B)"),
                                &force_legacy_skin)) {
                s.dbg_gpu_skinning_force_legacy.store(force_legacy_skin,
                                                      std::memory_order_relaxed);
            }
            ImGui::EndDisabled();
            if (skin_mode == Vulkan::GpuSkinningMode::Off) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(BB_GPU_SKINNING=0 at startup)",
                                                               "(BB_GPU_SKINNING=0 при старте)"));
            } else if (skin_mode == Vulkan::GpuSkinningMode::Audit) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(BB_GPU_SKINNING=2 Audit)",
                                                               "(BB_GPU_SKINNING=2 аудит)"));
            } else if (!force_legacy_skin) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(Shadow MDI active)",
                                                               "(Shadow MDI активен)"));
            }

            const auto skin_gbuf_mode = Vulkan::GetGpuSkinGbufMode();
            const bool skin_gbuf_active_env =
                (skin_mode == Vulkan::GpuSkinningMode::Active &&
                 skin_gbuf_mode == Vulkan::GpuSkinGbufMode::Active);
            ImGui::BeginDisabled(!skin_gbuf_active_env);
            if (ImGui::Checkbox(BbSettings::MenuText("Skinned G-Buffer: Force Legacy (A/B)",
                                                     "Skinned G-Buffer: Принуд. Legacy (A/B)"),
                                &force_legacy_skin_gbuf)) {
                s.dbg_skin_gbuf_force_legacy.store(force_legacy_skin_gbuf,
                                                   std::memory_order_relaxed);
            }
            ImGui::EndDisabled();
            if (skin_gbuf_mode == Vulkan::GpuSkinGbufMode::Off) {
                ImGui::SameLine();
                if (!Vulkan::BindlessRegistry::IsAvailableGlobal()) {
                    ImGui::TextDisabled("%s", BbSettings::MenuText("(Bindless unavailable)",
                                                                   "(Bindless недоступен)"));
                } else {
                    ImGui::TextDisabled("%s", BbSettings::MenuText("(BB_GPU_SKIN_GBUF=0 at startup)",
                                                                   "(BB_GPU_SKIN_GBUF=0 при старте)"));
                }
            } else if (skin_gbuf_mode == Vulkan::GpuSkinGbufMode::Audit ||
                       skin_mode != Vulkan::GpuSkinningMode::Active) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(Audit mode)",
                                                               "(Режим аудита)"));
            } else if (force_legacy_skin) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(via GPU Skinning Legacy)",
                                                               "(через GPU Skinning Legacy)"));
            } else if (!force_legacy_skin_gbuf) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(G-Buffer + RT7 MV active)",
                                                               "(G-Buffer + RT7 MV активен)"));
            }
            if (skin_gbuf_active_env ||
                Vulkan::GetGbufMdiMode() == Vulkan::GbufMdiMode::Active) {
                static float s_gbuf_cmp_flash = 0.0f;
                std::string cmp_res;
                if (Vulkan::BbDrawBisect::ConsumeGbufRtCompareResult(cmp_res)) {
                    ImGui::SetClipboardText(cmp_res.c_str());
                    s_gbuf_cmp_flash = 4.0f;
                }
                if (s_gbuf_cmp_flash > 0.0f) {
                    s_gbuf_cmp_flash = std::max(0.0f, s_gbuf_cmp_flash - ImGui::GetIO().DeltaTime);
                }
                const bool cmp_busy =
                    Vulkan::BbDrawBisect::g_gbuf_rt_cmp_active.load(std::memory_order_relaxed) ||
                    Vulkan::BbDrawBisect::g_pair_capture_active.load(std::memory_order_relaxed);
                ImGui::BeginDisabled(cmp_busy);
                if (ImGui::SmallButton(cmp_busy
                                           ? "Capturing RT0..5+Depth..."
                                           : "Compare G-Buf RT0..5+Depth (All MDI vs Legacy)")) {
                    Vulkan::BbDrawBisect::StartGbufRtCompare(
                        Vulkan::BbDrawBisect::GbufRtCmpMode::AllMdi);
                }
                ImGui::EndDisabled();
                if (s_gbuf_cmp_flash > 0.0f) {
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(0.45f, 1.0f, 0.55f, 1.0f),
                                       "Copied RT0..5+Depth diff to clipboard!");
                }
            }

            const bool skin_vel_env_on = Vulkan::IsGpuSkinVelEnvEnabledGlobal();
            const bool skin_vel_native_pfx = BbSettings::NativePostFxActive();
            const bool skin_vel_active_env =
                (skin_mode == Vulkan::GpuSkinningMode::Active && skin_vel_env_on &&
                 skin_vel_native_pfx);
            ImGui::BeginDisabled(!skin_vel_active_env);
            if (ImGui::Checkbox(BbSettings::MenuText("Skinned Velocity: Force Legacy (A/B)",
                                                     "Skinned Velocity: Принуд. Legacy (A/B)"),
                                &force_legacy_skin_vel)) {
                s.dbg_skin_vel_force_legacy.store(force_legacy_skin_vel,
                                                  std::memory_order_relaxed);
            }
            ImGui::EndDisabled();
            if (skin_mode == Vulkan::GpuSkinningMode::Off) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(BB_GPU_SKINNING=0 at startup)",
                                                               "(BB_GPU_SKINNING=0 при старте)"));
            } else if (skin_mode == Vulkan::GpuSkinningMode::Audit) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(Audit mode)",
                                                               "(Режим аудита)"));
            } else if (!skin_vel_env_on) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(BB_GPU_SKIN_VEL=0 at startup)",
                                                               "(BB_GPU_SKIN_VEL=0 при старте)"));
            } else if (!skin_vel_native_pfx) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(Yebis2 fallback)",
                                                               "(Фоллбэк Yebis2)"));
            } else if (force_legacy_skin) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(via GPU Skinning Legacy)",
                                                               "(через GPU Skinning Legacy)"));
            } else if (!force_legacy_skin_vel) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(720p Vel MDI active)",
                                                               "(720p Vel MDI активен)"));
            }

            const bool gbuf_hiz_env_on = Vulkan::GetGbufHiZEnvEnabled();
            ImGui::BeginDisabled(!gbuf_mdi_active_env || !gbuf_hiz_env_on || force_legacy_gbuf);
            if (ImGui::Checkbox(
                    BbSettings::MenuText("G-Buffer Hi-Z Occlusion: Force Legacy / Off (A/B)",
                                         "G-Buffer Hi-Z отсечение: Принуд. Legacy / Выкл (A/B)"),
                    &force_legacy_hiz)) {
                s.dbg_gbuf_mdi_hiz_enable.store(!force_legacy_hiz, std::memory_order_relaxed);
            }
            ImGui::EndDisabled();
            if (!gbuf_hiz_env_on) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(BB_GPU_GBUF_HIZ=0 at startup)",
                                                               "(BB_GPU_GBUF_HIZ=0 при старте)"));
            }

            const bool gbuf_lod_env_on = Vulkan::GetGbufLodEnvEnabled();
            ImGui::BeginDisabled((!gbuf_mdi_active_env && !shadow_mdi_active_env) ||
                                 !gbuf_lod_env_on || (force_legacy_gbuf && force_legacy_shadow));
            if (ImGui::Checkbox(
                    BbSettings::MenuText("G-Buffer GPU LOD & Dist Cull: Force Legacy / Off (A/B)",
                                         "G-Buffer GPU LOD и дист. отсеч.: Принуд. Legacy / Выкл (A/B)"),
                    &force_legacy_lod)) {
                s.dbg_gbuf_mdi_gpu_lod_enable.store(!force_legacy_lod, std::memory_order_relaxed);
            }
            ImGui::EndDisabled();
            if (!gbuf_lod_env_on) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(BB_GPU_GBUF_LOD=0 at startup)",
                                                               "(BB_GPU_GBUF_LOD=0 при старте)"));
            }

            const bool gbuf_dp_locked_off = Vulkan::GetGbufDepthPrepassEnvLockedOff();
            bool enable_depth_prepass = !gbuf_dp_locked_off && !force_off_depth_prepass;
            ImGui::BeginDisabled(!gbuf_mdi_active_env || gbuf_dp_locked_off || force_legacy_gbuf);
            if (ImGui::Checkbox(
                    BbSettings::MenuText("G-Buffer Depth Pre-Pass (A/B, Default Off)",
                                         "G-Buffer Depth Pre-Pass (A/B, Выкл. по умолч.)"),
                    &enable_depth_prepass)) {
                force_off_depth_prepass = !enable_depth_prepass;
                s.dbg_gbuf_mdi_depth_prepass_force_off.store(force_off_depth_prepass,
                                                             std::memory_order_relaxed);
            }
            ImGui::EndDisabled();
            if (gbuf_dp_locked_off) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", BbSettings::MenuText("(BB_GBUF_DEPTH_PREPASS=0 at startup)",
                                                               "(BB_GBUF_DEPTH_PREPASS=0 при старте)"));
            }

            bool auto_hud_log = s.dbg_auto_hud_log_15s.load(std::memory_order_relaxed);
            if (ImGui::Checkbox(BbSettings::MenuText("Auto 15s HUD Log",
                                                     "Авто-лог HUD каждые 15с"),
                                &auto_hud_log)) {
                s.dbg_auto_hud_log_15s.store(auto_hud_log, std::memory_order_relaxed);
                BbSettings::Save();
            }

            {
                const bool online_coop = (bbcoop_active() != 0 && !BbGameMenu::IsOfflineMode());
                bool freeze_world =
                    !online_coop && s.dbg_freeze_world_ab.load(std::memory_order_relaxed);
                ImGui::BeginDisabled(online_coop);
                if (ImGui::Checkbox(
                        BbSettings::MenuText("Freeze World Simulation (Dev A/B)",
                                             "Заморозить симуляцию мира (Dev A/B)"),
                        &freeze_world)) {
                    s.dbg_freeze_world_ab.store(freeze_world, std::memory_order_relaxed);
                }
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip(
                        "%s",
                        BbSettings::MenuText(
                            "Offline-only laboratory freeze for exact A/B telemetry & bisection: "
                            "halts enemy AI, movement, character animation graphs, cloth, and "
                            "fire flicker while keeping full rendering, GpuSkinning, Vulkan, and "
                            "Insert running at full FPS. Auto-resets on map load, main menu, or co-op.",
                            "Офлайн-заморозка мира для лабораторно-чистых A/B-замеров и бисекции: "
                            "останавливает ИИ, движение, анимации персонажей, ткань и мерцание "
                            "огня, сохраняя полный рендер, GpuSkinning, Vulkan и Insert на полном "
                            "FPS. Автоматически сбрасывается при загрузке карты, в меню и в коопе."));
                }
                if (online_coop) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("%s", BbSettings::MenuText("(offline only)",
                                                                   "(только офлайн)"));
                } else if (BbCheats::IsWorldFreezeAbLive()) {
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(0.45f, 0.90f, 1.0f, 1.0f), "%s",
                                       BbSettings::MenuText("[FROZEN]", "[ЗАМОРОЖЕНО]"));
                }
            }

            int ab_state = 0;
            std::uint32_t ab_prog = 0;
            std::uint32_t ab_target = 120;
            std::uint32_t ab_last_id = 0;
            bool ab_has_text = false;
            GetAbTelemetrySnapshotUiState(ab_state, ab_prog, ab_target, ab_last_id, ab_has_text);
            if (ImGui::Button(BbSettings::MenuText("Capture A/B Telemetry Snapshot (120f)",
                                                   "Снять A/B снимок телеметрии (120f)"))) {
                StartAbTelemetrySnapshot();
                GetAbTelemetrySnapshotUiState(ab_state, ab_prog, ab_target, ab_last_id, ab_has_text);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "%s",
                    BbSettings::MenuText(
                        "Captures 120 clean frames (after 15f warmup) with zero profiling overhead: "
                        "all F9 X-Ray CPU/GPU/RHI/HW metrics + all 8 GPU-Driven modules. Appends "
                        "every snapshot cleanly to a dedicated logs/ab_snapshots_*.txt file.",
                        "Снимает 120 чистых кадров (после 15f прогрева) без оверхеда профилировщика: "
                        "всю телеметрию F9 (CPU/GPU/RHI/сенсоры) + все 8 модулей GPU-Driven. "
                        "Сохраняет каждый снимок в отдельный чистый файл logs/ab_snapshots_*.txt."));
            }
            ImGui::SameLine();
            ImGui::BeginDisabled(!ab_has_text);
            static double ab_snap_copied_until = 0.0;
            if (ImGui::Button(BbSettings::MenuText("Copy Last Snapshot##ab_snap",
                                                   "Копировать последний снимок##ab_snap"))) {
                const std::string snap_txt = CopyLastAbTelemetrySnapshot();
                if (!snap_txt.empty()) {
                    ImGui::SetClipboardText(snap_txt.c_str());
                    ab_snap_copied_until = ImGui::GetTime() + 1.5;
                }
            }
            ImGui::EndDisabled();
            if (ab_state == 1) {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.35f, 1.0f),
                                   BbSettings::MenuText("Warmup %u/%uf...",
                                                        "Прогрев %u/%uf..."),
                                   ab_prog, ab_target);
            } else if (ab_state == 2) {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(0.45f, 0.85f, 1.0f, 1.0f),
                                   BbSettings::MenuText("Capturing... %u/%uf",
                                                        "Сбор... %u/%uf"),
                                   ab_prog, ab_target);
            } else if (ab_last_id > 0u) {
                const std::string ab_path = GetLastAbTelemetrySnapshotPath();
                const auto slash = ab_path.find_last_of("/\\");
                const std::string short_ab =
                    (slash != std::string::npos) ? ab_path.substr(slash + 1) : ab_path;
                ImGui::SameLine();
                if (!short_ab.empty()) {
                    ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f),
                                       "OK: #%u -> %s", ab_last_id, short_ab.c_str());
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("%s", ab_path.c_str());
                    }
                } else {
                    ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f),
                                       "OK: [AB-SNAPSHOT #%u]", ab_last_id);
                }
            }
            if (ImGui::GetTime() < ab_snap_copied_until) {
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                                   BbSettings::MenuText("Copied!", "Скопировано!"));
            }

            ImGui::Spacing();
        }
        static u32 g_dev_bisect_reset_gen = 0u;
        auto reset_all_dev_bisectors = [&]() {
            BbUnifiedBisect::ApplyMode(s, false, BbUnifiedBisect::kFilterAllEverything,
                                       /*reset_ranges=*/true);
            Vulkan::BbDrawBisect::ClearPinnedDraws();
            Vulkan::StaticMeshRegistry::ClearGbufMdiPinsGlobal();
            Vulkan::VkGpuSkinningPass::ClearSkinGbufPinsGlobal();
            s.dbg_bypass_paint_tex.store(false, std::memory_order_relaxed);
            BbUnifiedBisect::ResetAllDrawsTempToggles(s);
            Vulkan::BbDrawBisect::g_hide_selected.store(true, std::memory_order_relaxed);
            Vulkan::BbDrawBisect::g_force_twosided_shadow.store(false, std::memory_order_relaxed);
            // NativePostFX Sub-Pass Bisector
            s.dbg_npfx_disable_mask.store(0u, std::memory_order_relaxed);
            s.dbg_npfx_bloom_mip_cap.store(0, std::memory_order_relaxed);
            s.dbg_npfx_async_bloom.store(0, std::memory_order_relaxed);
            s.dbg_npfx_bloom_res.store(0, std::memory_order_relaxed);
            // Native Shaders Bisector
            Shader::Backend::SPIRV::SetLiveNativeShaderBisect(true, 0xFFFFFFFFu, 0xFFFFFFFFu);
            Shader::Backend::SPIRV::ClearPinnedSkips();
            // CPU 1 GameEngine Bisector
            BbGameEngine::SetLiveSkipRange(-1, -1);
            BbGameEngine::SetLiveDisabledModuleMask(0u);
            BbGameEngine::ClearPinnedSkips();
            BbGameEngine::SetMode(BbGameEngine::GameEngineMode::NativeOpt);
            // GX Modules & Functions Bisector
            BbGoldenEngine::ClearGxBisectConfig();
            ++g_dev_bisect_reset_gen;
        };
        auto render_full_reset_button = [&](const char* id_suffix) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.18f, 0.16f, 0.90f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.72f, 0.24f, 0.20f, 1.00f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.45f, 0.14f, 0.12f, 1.00f));
            char btn_lbl[96];
            std::snprintf(btn_lbl, sizeof(btn_lbl), "%s##full_reset_%s",
                          BbSettings::MenuText("FULL RESET ALL BISECTORS",
                                               "ПОЛНЫЙ СБРОС ВСЕХ БИСЕКТОРОВ"),
                          id_suffix);
            if (ImGui::Button(btn_lbl)) {
                reset_all_dev_bisectors();
            }
            ImGui::PopStyleColor(3);
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
                ImGui::SetTooltip(
                    "%s",
                    BbSettings::MenuText(
                        "Resets Unified Draw & MDI Bisector (+ all pins & compute skips), "
                        "NativePostFX Sub-Pass Bisector, Native Shaders Bisector (+ pins), "
                        "CPU 1 GameEngine Bisector (+ pins), and GX Bisector config.\n"
                        "Does NOT change your GPU-Driven Tier 1/2 (A/B) Force Legacy toggles.",
                        "Сбрасывает Unified Draw & MDI Bisector (+ все пины и compute-пропуски), "
                        "бисекцию NativePostFX, нативных шейдеров (+ пины), CPU 1 GameEngine (+ пины) "
                        "и конфиг GX Bisector.\n"
                        "НЕ трогает ваши галочки GPU-Driven Tier 1/2 (A/B) Force Legacy."));
            }
        };
        auto render_pin_chip = [](const char* label, bool& first_on_row) -> bool {
            const float chip_w =
                ImGui::CalcTextSize(label, nullptr, true).x + ImGui::GetStyle().FramePadding.x * 2.0f;
            if (!first_on_row) {
                if (ImGui::GetContentRegionAvail().x >= chip_w + ImGui::GetStyle().ItemSpacing.x) {
                    ImGui::SameLine();
                }
            }
            first_on_row = false;
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.26f, 0.34f, 0.48f, 0.85f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.65f, 0.24f, 0.22f, 0.95f));
            const bool clicked = ImGui::SmallButton(label);
            ImGui::PopStyleColor(2);
            return clicked;
        };

        ImGui::SeparatorText(BbSettings::MenuText("Unified Draw & MDI Bisector (Dev)",
                                                  "Единая бисекция дроуколов и MDI (Dev)"));
        {
            render_full_reset_button("draw_hdr");
            int filt = BbUnifiedBisect::ClampFilter(s.dbg_draw_filter.load(std::memory_order_relaxed));
            bool bisect_on = BbUnifiedBisect::IsMasterEnabled(s);
            if (ImGui::Checkbox(BbSettings::MenuText("Enable Draw & MDI Bisector (skip range)",
                                                     "Включить бисекцию дроуколов и MDI (пропуск диапазона)"),
                                &bisect_on)) {
                BbUnifiedBisect::ApplyMode(s, bisect_on, filt, /*reset_ranges=*/true);
                if (!bisect_on) {
                    Vulkan::BbDrawBisect::ClearPinnedDraws();
                    Vulkan::StaticMeshRegistry::ClearGbufMdiPinsGlobal();
                    Vulkan::VkGpuSkinningPass::ClearSkinGbufPinsGlobal();
                    Vulkan::BbDrawBisect::g_hide_selected.store(true, std::memory_order_relaxed);
                    Vulkan::BbDrawBisect::g_force_twosided_shadow.store(false, std::memory_order_relaxed);
                }
            }
            bool bypass_paint = s.dbg_bypass_paint_tex.load(std::memory_order_relaxed);
            if (ImGui::Checkbox(BbSettings::MenuText("Bypass Character Blood (PaintTex)",
                                                     "Отключить кровь на одежде (PaintTex)"),
                                &bypass_paint)) {
                s.dbg_bypass_paint_tex.store(bypass_paint, std::memory_order_relaxed);
            }
            {
                static Vulkan::BbDrawBisect::SceneMismatchScanResult last_scan{};
                static double scan_copied_until = 0.0;
                Vulkan::BbDrawBisect::SceneMismatchScanResult fresh{};
                if (Vulkan::BbDrawBisect::ConsumeSceneMismatchScanResult(fresh)) {
                    last_scan = std::move(fresh);
                    if (!last_scan.report.empty()) {
                        ImGui::SetClipboardText(last_scan.report.c_str());
                        scan_copied_until = ImGui::GetTime() + 4.0;
                    }
                }
                const bool scan_busy =
                    Vulkan::BbDrawBisect::g_mismatch_scan_active.load(std::memory_order_relaxed);
                ImGui::BeginDisabled(scan_busy);
                if (ImGui::Button(scan_busy
                                      ? BbSettings::MenuText("Scanning Scene...##mm_scan",
                                                             "Сканирование сцены...##mm_scan")
                                      : BbSettings::MenuText(
                                            "Scan ALL Mismatches (Legacy+MDI) -> Copy & Log##mm_scan",
                                            "Сканировать ВСЕ мисматчи (Legacy+MDI) -> Буфер и лог##mm_scan"))) {
                    const std::string loc = BbGuestHooks::CurrentLocationLabel() +
                                            BbGuestHooks::CurrentLocationTelemetrySuffix();
                    char hdr[512];
                    std::snprintf(
                        hdr, sizeof(hdr),
                        "[MismatchScanContext] Loc=\"%s\" | Up=%s AA=%d UiUpscale=%d AF=%d",
                        loc.c_str(),
                        BbSettings::UpscalerName(s.upscaler.load(std::memory_order_relaxed)),
                        s.aa_mode.load(std::memory_order_relaxed),
                        s.ui_upscale.load(std::memory_order_relaxed) ? 1 : 0,
                        s.anisotropic.load(std::memory_order_relaxed));
                    Vulkan::BbDrawBisect::RequestSceneMismatchScan(hdr);
                }
                ImGui::EndDisabled();
                if (last_scan.valid) {
                    ImGui::SameLine();
                    if (ImGui::Button(BbSettings::MenuText("Copy Last Scan##mm_scan",
                                                           "Копировать отчёт##mm_scan"))) {
                        ImGui::SetClipboardText(last_scan.report.c_str());
                        scan_copied_until = ImGui::GetTime() + 3.0;
                    }
                    const ImVec4 col = (last_scan.real_bug_count > 0u)
                                           ? ImVec4(1.0f, 0.35f, 0.35f, 1.0f)
                                           : ImVec4(0.45f, 0.95f, 0.55f, 1.0f);
                    ImGui::TextColored(
                        col,
                        "Scan: REAL=%u | Info(SameImg)=%u | Benign(UI/Proxy)=%u "
                        "[Leg=%u StatMDI=%u SkinMDI=%u]%s",
                        last_scan.real_bug_count, last_scan.info_count, last_scan.benign_count,
                        last_scan.legacy_draws_scanned, last_scan.static_mdi_scanned,
                        last_scan.skin_mdi_scanned,
                        (ImGui::GetTime() < scan_copied_until) ? "  [COPIED]" : "");
                }
            }
            if (bisect_on) {
                const char* filt_labels[BbUnifiedBisect::kFilterCount] = {
                    BbSettings::MenuText(
                        "ALL DRAWS (Active Mode: GPU-Driven + Legacy + Pass Skips)",
                        "ВСЕ ДРОУКОЛЫ (Текущий режим: GPU-Driven + Legacy + Пропуски)"),
                    BbSettings::MenuText("Static World (G-Buffer MDI)",
                                         "Статика мира (G-Buffer MDI)"),
                    BbSettings::MenuText("Characters & NPC (Skinned G-Buffer MDI)",
                                         "Персонажи и NPC (Skinned G-Buffer MDI)"),
                    BbSettings::MenuText("Legacy G-Buffer Meshes (4+ MRT)",
                                         "Legacy G-Buffer меши (4+ MRT)"),
                    BbSettings::MenuText("Decals (Floor / Wall Blood, 5 MRT)",
                                         "Декали (кровь на полу/стенах, 5 MRT)"),
                    BbSettings::MenuText("VFX / Forward / Fire (1-2 MRT)",
                                         "VFX / Forward / Огонь (1-2 MRT)"),
                    BbSettings::MenuText("Shadow Passes (CSM / Local Shadows)",
                                         "Теневые проходы (CSM / локальные тени)"),
                    BbSettings::MenuText("All Legacy Draws (keep MDI ON)",
                                         "Все Legacy дроуколы (MDI оставить ВКЛ)"),
                };
                int combo_idx = BbUnifiedBisect::FilterToComboIndex(filt);
                ImGui::SetNextItemWidth(std::min(460.0f, ImGui::GetContentRegionAvail().x * 0.72f));
                if (ImGui::Combo(BbSettings::MenuText("Bisect Filter", "Фильтр прохода"),
                                 &combo_idx, filt_labels, BbUnifiedBisect::kFilterCount)) {
                    filt = BbUnifiedBisect::ComboIndexToFilter(combo_idx);
                    Vulkan::BbDrawBisect::ClearPinnedDraws();
                    Vulkan::StaticMeshRegistry::ClearGbufMdiPinsGlobal();
                    Vulkan::VkGpuSkinningPass::ClearSkinGbufPinsGlobal();
                    BbUnifiedBisect::ApplyMode(s, true, filt, /*reset_ranges=*/true);
                    Vulkan::BbDrawBisect::g_hide_selected.store(true, std::memory_order_relaxed);
                    Vulkan::BbDrawBisect::g_force_twosided_shadow.store(false, std::memory_order_relaxed);
                }

                const bool is_all_everything = (filt == BbUnifiedBisect::kFilterAllEverything);
                const bool is_static_mdi = (filt == BbUnifiedBisect::kFilterStaticGbufMdi);
                const bool is_skin_mdi = (filt == BbUnifiedBisect::kFilterSkinnedGbufMdi);

                if (is_all_everything) {
                    bool force_legacy_all =
                        s.dbg_bisect_all_force_legacy.load(std::memory_order_relaxed);
                    if (ImGui::Checkbox(
                            BbSettings::MenuText(
                                "Force All GPU-Driven -> Legacy (single 1..N list)",
                                "Временно все GPU-Driven -> Legacy (единый список 1..N)"),
                            &force_legacy_all)) {
                        Vulkan::BbDrawBisect::ClearPinnedDraws();
                        Vulkan::StaticMeshRegistry::ClearGbufMdiPinsGlobal();
                        Vulkan::VkGpuSkinningPass::ClearSkinGbufPinsGlobal();
                        BbUnifiedBisect::ApplyAllDrawsForceLegacy(s, force_legacy_all);
                    }
                    if (force_legacy_all) {
                        ImGui::TextDisabled(
                            "%s",
                            BbSettings::MenuText(
                                "All MDI/Clustered/Shadow Caches routed to Legacy (your 8/8 toggles untouched).",
                                "Все MDI/Clustered/кэши теней временно в Legacy (галочки 8/8 не тронуты)."));
                    } else {
                        ImGui::TextDisabled(
                            "%s",
                            BbSettings::MenuText(
                                "Unified 1..N combines Legacy + Static MDI + Skinned MDI in your current 8/8 mode. Hide-only pass skips:",
                                "Единый список 1..N объединяет Legacy + Static MDI + Skinned MDI в текущем режиме 8/8. Скрытие проходов:"));
                        bool skip_smdi =
                            s.dbg_bisect_skip_static_gbuf_mdi.load(std::memory_order_relaxed);
                        if (ImGui::Checkbox(BbSettings::MenuText("Skip Static MDI",
                                                                 "Скрыть Static MDI"),
                                            &skip_smdi)) {
                            s.dbg_bisect_skip_static_gbuf_mdi.store(skip_smdi,
                                                                    std::memory_order_relaxed);
                        }
                        ImGui::SameLine();
                        bool skip_skmdi =
                            s.dbg_bisect_skip_skin_gbuf_mdi.load(std::memory_order_relaxed);
                        if (ImGui::Checkbox(BbSettings::MenuText("Skip Skinned MDI",
                                                                 "Скрыть Skinned MDI"),
                                            &skip_skmdi)) {
                            s.dbg_bisect_skip_skin_gbuf_mdi.store(skip_skmdi,
                                                                  std::memory_order_relaxed);
                        }
                        ImGui::SameLine();
                        bool skip_cl =
                            s.dbg_bisect_skip_clustered_lights.load(std::memory_order_relaxed);
                        if (ImGui::Checkbox(BbSettings::MenuText("Skip Clustered Lights",
                                                                 "Скрыть Clustered Lights"),
                                            &skip_cl)) {
                            s.dbg_bisect_skip_clustered_lights.store(skip_cl,
                                                                     std::memory_order_relaxed);
                        }
                        ImGui::SameLine();
                        bool skip_shmdi =
                            s.dbg_bisect_skip_shadow_mdi.load(std::memory_order_relaxed);
                        if (ImGui::Checkbox(BbSettings::MenuText("Skip Shadow MDI",
                                                                 "Скрыть Shadow MDI"),
                                            &skip_shmdi)) {
                            s.dbg_bisect_skip_shadow_mdi.store(skip_shmdi,
                                                               std::memory_order_relaxed);
                        }
                    }
                    bool skip_ao = s.dbg_bisect_skip_native_ao.load(std::memory_order_relaxed);
                    if (ImGui::Checkbox(BbSettings::MenuText("Skip Native AO", "Скрыть Native AO"),
                                        &skip_ao)) {
                        s.dbg_bisect_skip_native_ao.store(skip_ao, std::memory_order_relaxed);
                    }
                    ImGui::SameLine();
                    bool skip_ssr = s.dbg_bisect_skip_native_ssr.load(std::memory_order_relaxed);
                    if (ImGui::Checkbox(BbSettings::MenuText("Skip Native SSR", "Скрыть Native SSR"),
                                        &skip_ssr)) {
                        s.dbg_bisect_skip_native_ssr.store(skip_ssr, std::memory_order_relaxed);
                    }
                    ImGui::SameLine();
                    bool skip_vf = s.dbg_bisect_skip_volumetric_fog.load(std::memory_order_relaxed);
                    if (ImGui::Checkbox(BbSettings::MenuText("Skip Volumetric Fog",
                                                             "Скрыть Volumetric Fog"),
                                        &skip_vf)) {
                        s.dbg_bisect_skip_volumetric_fog.store(skip_vf, std::memory_order_relaxed);
                    }
                    ImGui::SameLine();
                    bool skip_rt_sh = s.dbg_bisect_skip_rt_shadows.load(std::memory_order_relaxed);
                    if (ImGui::Checkbox(BbSettings::MenuText("Skip RT Shadows",
                                                             "Скрыть RT Тени"),
                                        &skip_rt_sh)) {
                        s.dbg_bisect_skip_rt_shadows.store(skip_rt_sh, std::memory_order_relaxed);
                    }
                    ImGui::SameLine();
                    bool skip_rt_rf =
                        s.dbg_bisect_skip_rt_reflections.load(std::memory_order_relaxed);
                    if (ImGui::Checkbox(BbSettings::MenuText("Skip RT Reflections",
                                                             "Скрыть RT Отражения"),
                                        &skip_rt_rf)) {
                        s.dbg_bisect_skip_rt_reflections.store(skip_rt_rf,
                                                               std::memory_order_relaxed);
                    }
                    ImGui::SameLine();
                    bool skip_svel = s.dbg_bisect_skip_skin_vel.load(std::memory_order_relaxed);
                    if (ImGui::Checkbox(BbSettings::MenuText("Skip Skinned Velocity",
                                                             "Скрыть Skinned Velocity"),
                                        &skip_svel)) {
                        s.dbg_bisect_skip_skin_vel.store(skip_svel, std::memory_order_relaxed);
                    }
                } else if (filt == BbUnifiedBisect::kFilterShadowPasses) {
                    bool skip_mdi = s.dbg_draw_skip_shadow_mdi.load(std::memory_order_relaxed);
                    if (ImGui::Checkbox(BbSettings::MenuText("Skip GPU Shadow MDI",
                                                             "Пропускать GPU Shadow MDI"),
                                        &skip_mdi)) {
                        s.dbg_draw_skip_shadow_mdi.store(skip_mdi, std::memory_order_relaxed);
                    }
                    ImGui::SameLine();
                    bool force_legacy =
                        s.dbg_draw_force_legacy_shadows.load(std::memory_order_relaxed);
                    if (ImGui::Checkbox(BbSettings::MenuText("Force Legacy Shadows (No MDI)",
                                                             "Принуд. Legacy-тени (Без MDI)"),
                                        &force_legacy)) {
                        s.dbg_draw_force_legacy_shadows.store(force_legacy,
                                                              std::memory_order_relaxed);
                    }
                    ImGui::TextDisabled(
                        "%s",
                        BbSettings::MenuText(
                            "Shadow caches (LocalStatic / FullFace / CSM) auto-bypassed while Shadow Passes filter is active.",
                            "Кэши теней (LocalStatic / FullFace / CSM) авто-отключены при активном фильтре теней."));
                } else if (is_static_mdi) {
                    const bool static_mdi_live =
                        (Vulkan::GetGbufMdiMode() == Vulkan::GbufMdiMode::Active) &&
                        !s.dbg_gbuf_mdi_force_legacy.load(std::memory_order_relaxed) &&
                        Vulkan::BindlessRegistry::IsAvailableGlobal();
                    if (!static_mdi_live) {
                        ImGui::TextColored(
                            ImVec4(1.0f, 0.75f, 0.35f, 1.0f), "%s",
                            BbSettings::MenuText(
                                "Note: Static G-Buffer MDI is currently inactive or forced to Legacy.",
                                "Внимание: Static G-Buffer MDI сейчас выключен или переведён в Legacy."));
                    }
                } else if (is_skin_mdi) {
                    const bool skin_mdi_live =
                        (Vulkan::GetGpuSkinningMode() == Vulkan::GpuSkinningMode::Active) &&
                        (Vulkan::GetGpuSkinGbufMode() == Vulkan::GpuSkinGbufMode::Active) &&
                        !s.dbg_gpu_skinning_force_legacy.load(std::memory_order_relaxed) &&
                        !s.dbg_skin_gbuf_force_legacy.load(std::memory_order_relaxed) &&
                        Vulkan::BindlessRegistry::IsAvailableGlobal();
                    if (!skin_mdi_live) {
                        ImGui::TextColored(
                            ImVec4(1.0f, 0.75f, 0.35f, 1.0f), "%s",
                            BbSettings::MenuText(
                                "Note: Skinned G-Buffer MDI is currently inactive or forced to Legacy.",
                                "Внимание: Skinned G-Buffer MDI сейчас выключен или переведён в Legacy."));
                    }
                }

                const bool is_unified_all_active =
                    is_all_everything &&
                    !s.dbg_bisect_all_force_legacy.load(std::memory_order_relaxed);
                const bool is_legacy =
                    (!is_static_mdi && !is_skin_mdi && !is_unified_all_active);
                const bool static_mdi_live_now =
                    (Vulkan::GetGbufMdiMode() == Vulkan::GbufMdiMode::Active) &&
                    !s.dbg_gbuf_mdi_force_legacy.load(std::memory_order_relaxed) &&
                    !s.dbg_bisect_all_force_legacy.load(std::memory_order_relaxed) &&
                    !s.dbg_bisect_skip_static_gbuf_mdi.load(std::memory_order_relaxed) &&
                    Vulkan::BindlessRegistry::IsAvailableGlobal();
                const bool skin_mdi_live_now =
                    (Vulkan::GetGpuSkinningMode() == Vulkan::GpuSkinningMode::Active) &&
                    (Vulkan::GetGpuSkinGbufMode() == Vulkan::GpuSkinGbufMode::Active) &&
                    !s.dbg_gpu_skinning_force_legacy.load(std::memory_order_relaxed) &&
                    !s.dbg_skin_gbuf_force_legacy.load(std::memory_order_relaxed) &&
                    !s.dbg_bisect_all_force_legacy.load(std::memory_order_relaxed) &&
                    !s.dbg_bisect_skip_skin_gbuf_mdi.load(std::memory_order_relaxed) &&
                    Vulkan::BindlessRegistry::IsAvailableGlobal();

                Vulkan::GbufMdiBisectInfo static_binfo{};
                Vulkan::SkinGbufBisectInfo skin_binfo{};
                std::atomic<int>* min_atom = &s.dbg_draw_min;
                std::atomic<int>* max_atom = &s.dbg_draw_max;
                const int n_leg = std::max(0, s.dbg_draw_total.load(std::memory_order_relaxed));
                if (is_static_mdi || is_unified_all_active) {
                    static_binfo = Vulkan::StaticMeshRegistry::SnapshotGbufMdiBisectInfoGlobal();
                }
                if (is_skin_mdi || is_unified_all_active) {
                    skin_binfo = Vulkan::VkGpuSkinningPass::SnapshotSkinGbufBisectInfoGlobal();
                }
                const int n_smdi =
                    static_mdi_live_now ? static_cast<int>(static_binfo.total_visible) : 0;
                const int n_skmdi =
                    skin_mdi_live_now ? static_cast<int>(skin_binfo.total_visible) : 0;

                int total = 0;
                if (is_unified_all_active) {
                    total = n_leg + n_smdi + n_skmdi;
                    min_atom = &s.dbg_bisect_all_min;
                    max_atom = &s.dbg_bisect_all_max;
                } else if (is_static_mdi) {
                    total = static_cast<int>(static_binfo.total_visible);
                    min_atom = &s.dbg_gbuf_mdi_bisect_min;
                    max_atom = &s.dbg_gbuf_mdi_bisect_max;
                } else if (is_skin_mdi) {
                    total = static_cast<int>(skin_binfo.total_visible);
                    min_atom = &s.dbg_skin_gbuf_bisect_min;
                    max_atom = &s.dbg_skin_gbuf_bisect_max;
                } else {
                    total = n_leg;
                }

                const int slider_hi = std::max(total, 1);
                int dmin = std::clamp(min_atom->load(std::memory_order_relaxed), 0, slider_hi);
                int dmax = std::clamp(max_atom->load(std::memory_order_relaxed), 0, slider_hi);

                if (is_unified_all_active) {
                    if (ImGui::Button(BbSettings::MenuText("Refresh Snapshot##uni_bisect",
                                                           "Обновить снимок##uni_bisect"))) {
                        s.dbg_draw_bisect_refresh.store(true, std::memory_order_release);
                        s.dbg_gbuf_mdi_bisect_refresh.store(true, std::memory_order_release);
                        s.dbg_skin_gbuf_bisect_refresh.store(true, std::memory_order_release);
                    }
                    ImGui::SameLine();
                    ImGui::TextDisabled(
                        BbSettings::MenuText(
                            "ALL DRAWS: %d (Legacy: %d | Static MDI: %d | Skin MDI: %d) | Skip: %d..%d",
                            "ВСЕ ДРОУКОЛЫ: %d (Legacy: %d | Static MDI: %d | Skin MDI: %d) | Пропуск: %d..%d"),
                        total, n_leg, n_smdi, n_skmdi, dmin, dmax);
                } else if (is_static_mdi || is_skin_mdi) {
                    if (ImGui::Button(BbSettings::MenuText("Refresh Snapshot##uni_bisect",
                                                           "Обновить снимок##uni_bisect"))) {
                        if (is_static_mdi) {
                            s.dbg_gbuf_mdi_bisect_refresh.store(true, std::memory_order_release);
                        } else {
                            s.dbg_skin_gbuf_bisect_refresh.store(true, std::memory_order_release);
                        }
                    }
                    ImGui::SameLine();
                    ImGui::TextDisabled(
                        is_static_mdi
                            ? BbSettings::MenuText("Visible Static MDI draws: %d | Skipping: %d..%d",
                                                   "Видимых Static MDI дроу: %d | Пропуск: %d..%d")
                            : BbSettings::MenuText("Visible Skinned MDI draws: %d | Skipping: %d..%d",
                                                   "Видимых Skinned MDI дроу: %d | Пропуск: %d..%d"),
                        total, dmin, dmax);
                } else {
                    ImGui::TextDisabled(
                        BbSettings::MenuText("Unique meshes in filter: %d (%s) | Skipping: %d..%d",
                                             "Уникальных мешей в фильтре: %d (%s) | Пропуск: %d..%d"),
                        total,
                        (dmin >= 1) ? BbSettings::MenuText("locked", "зафиксирован")
                                    : BbSettings::MenuText("live", "живой"),
                        dmin, dmax);
                }

                bool rng_changed = false;
                ImGui::SetNextItemWidth(300.0f);
                if (ImGui::SliderInt(BbSettings::MenuText("Skip Min##uni_bisect", "Пропуск От (Min)##uni_bisect"),
                                     &dmin, 0, slider_hi)) {
                    if (dmin == 0) {
                        dmax = 0;
                    } else if (dmax < dmin) {
                        dmax = dmin;
                    }
                    rng_changed = true;
                }
                ImGui::SetNextItemWidth(300.0f);
                if (ImGui::SliderInt(BbSettings::MenuText("Skip Max##uni_bisect", "Пропуск До (Max)##uni_bisect"),
                                     &dmax, 0, slider_hi)) {
                    if (dmax == 0) {
                        dmin = 0;
                    } else if (dmin == 0) {
                        dmin = 1;
                    } else if (dmin > dmax) {
                        dmin = dmax;
                    }
                    rng_changed = true;
                }
                // Row 1: Range & stepping controls (compact, fits without horizontal clipping)
                if (ImGui::Button("All (1..N)##uni_bisect") && total > 0) {
                    dmin = 1;
                    dmax = total;
                    rng_changed = true;
                }
                ImGui::SameLine();
                if (ImGui::Button("1st Half##uni_bisect") && dmin >= 1 && dmax > dmin) {
                    dmax = dmin + (dmax - dmin) / 2;
                    rng_changed = true;
                }
                ImGui::SameLine();
                if (ImGui::Button("2nd Half##uni_bisect") && dmin >= 1 && dmax > dmin) {
                    dmin = dmin + (dmax - dmin) / 2 + 1;
                    rng_changed = true;
                }
                ImGui::SameLine();
                if (ImGui::Button("-10##uni_bisect") && dmin > 1) {
                    dmin = std::max(1, dmin - 10);
                    dmax = dmin;
                    rng_changed = true;
                }
                ImGui::SameLine();
                if (ImGui::Button("-1##uni_bisect") && dmin > 1) {
                    --dmin;
                    dmax = dmin;
                    rng_changed = true;
                }
                ImGui::SameLine();
                if (ImGui::Button("+1##uni_bisect") && total > 0 && dmin < slider_hi) {
                    dmin = (dmin <= 0) ? 1 : (dmin + 1);
                    dmax = dmin;
                    rng_changed = true;
                }
                ImGui::SameLine();
                if (ImGui::Button("+10##uni_bisect") && total > 0 && dmin < slider_hi) {
                    dmin = (dmin <= 0) ? 1 : std::min(slider_hi, dmin + 10);
                    dmax = dmin;
                    rng_changed = true;
                }
                ImGui::SameLine();
                if (ImGui::Button("Only Min##uni_bisect") && dmin >= 1) {
                    dmax = dmin;
                    rng_changed = true;
                }

                // Row 2: Multi-Pin, Reset, Log, and Copy Pins
                const u32 leg_pin_cnt = Vulkan::BbDrawBisect::GetPinnedDrawCount();
                const u32 smdi_pin_cnt = Vulkan::StaticMeshRegistry::GetGbufMdiPinCountGlobal();
                const u32 skmdi_pin_cnt = Vulkan::VkGpuSkinningPass::GetSkinGbufPinCountGlobal();
                const u32 uni_pin_cnt =
                    is_unified_all_active
                        ? (leg_pin_cnt + smdi_pin_cnt + skmdi_pin_cnt)
                        : (is_static_mdi ? smdi_pin_cnt
                                         : (is_skin_mdi ? skmdi_pin_cnt : leg_pin_cnt));
                const auto pin_static_min = [&]() {
                    if (static_binfo.valid) {
                        Vulkan::StaticMeshRegistry::PinGbufMdiDrawGlobal(
                            {static_binfo.inst_id, static_binfo.mesh_id, static_binfo.entity_slot,
                             static_binfo.selected_ordinal});
                    } else {
                        const auto br =
                            Vulkan::StaticMeshRegistry::SnapshotGbufMdiBisectRangeGlobal();
                        if (!br.draws.empty()) {
                            const auto& d0 = br.draws.front();
                            Vulkan::StaticMeshRegistry::PinGbufMdiDrawGlobal(
                                {d0.inst_id, d0.mesh_id, d0.entity_slot, d0.selected_ordinal});
                        }
                    }
                };
                const auto pin_skin_min = [&]() {
                    auto pin_from_skin_info = [](const Vulkan::SkinGbufBisectInfo& d) {
                        const auto key = Vulkan::MakeGpuSkinGbufBisectKey(
                            d.model_ins_ptr, d.mat_key_hash, d.mesh_idx, d.first_index,
                            d.index_count, d.is_cutout ? 2u : 1u, d.cull_none ? 1u : 0u,
                            d.stencil_ref);
                        Vulkan::VkGpuSkinningPass::PinSkinGbufDrawGlobal(
                            {key, d.selected_ordinal});
                    };
                    if (skin_binfo.valid) {
                        pin_from_skin_info(skin_binfo);
                    } else {
                        const auto sr =
                            Vulkan::VkGpuSkinningPass::SnapshotSkinGbufBisectRangeGlobal();
                        if (!sr.draws.empty()) {
                            pin_from_skin_info(sr.draws.front());
                        }
                    }
                };
                const auto cur_uni_split =
                    is_unified_all_active
                        ? BbUnifiedBisect::SplitUnifiedRange(dmin, dmax, n_leg, n_smdi, n_skmdi)
                        : BbUnifiedBisect::UnifiedRangeSplit{};
                if (ImGui::Button(BbSettings::MenuText("Pin Min##uni_bisect",
                                                       "Закрепить Min##uni_bisect")) &&
                    dmin >= 1) {
                    if (is_unified_all_active) {
                        const auto tgt =
                            BbUnifiedBisect::ClassifyUnifiedOrdinal(dmin, n_leg, n_smdi, n_skmdi);
                        if (tgt.kind == BbUnifiedBisect::UnifiedBackendKind::Legacy) {
                            Vulkan::BbDrawBisect::RequestPinRange(
                                static_cast<u32>(tgt.local_ordinal),
                                static_cast<u32>(tgt.local_ordinal));
                        } else if (tgt.kind == BbUnifiedBisect::UnifiedBackendKind::StaticMdi) {
                            pin_static_min();
                        } else if (tgt.kind == BbUnifiedBisect::UnifiedBackendKind::SkinnedMdi) {
                            pin_skin_min();
                        }
                    } else if (is_static_mdi) {
                        pin_static_min();
                    } else if (is_skin_mdi) {
                        pin_skin_min();
                    } else {
                        Vulkan::BbDrawBisect::RequestPinRange(static_cast<u32>(dmin),
                                                              static_cast<u32>(dmin));
                    }
                }
                if (dmin >= 1 && dmax > dmin) {
                    ImGui::SameLine();
                    if (ImGui::Button(BbSettings::MenuText("Pin Range##uni_bisect",
                                                           "Закрепить диапазон##uni_bisect"))) {
                        if (is_unified_all_active) {
                            if (cur_uni_split.leg_min >= 1) {
                                Vulkan::BbDrawBisect::RequestPinRange(
                                    static_cast<u32>(cur_uni_split.leg_min),
                                    static_cast<u32>(cur_uni_split.leg_max));
                            }
                            if (cur_uni_split.smdi_min >= 1) {
                                const auto br =
                                    Vulkan::StaticMeshRegistry::SnapshotGbufMdiBisectRangeGlobal();
                                for (const auto& d : br.draws) {
                                    Vulkan::StaticMeshRegistry::PinGbufMdiDrawGlobal(
                                        {d.inst_id, d.mesh_id, d.entity_slot, d.selected_ordinal});
                                }
                            }
                            if (cur_uni_split.skmdi_min >= 1) {
                                const auto sr =
                                    Vulkan::VkGpuSkinningPass::SnapshotSkinGbufBisectRangeGlobal();
                                for (const auto& d : sr.draws) {
                                    const auto key = Vulkan::MakeGpuSkinGbufBisectKey(
                                        d.model_ins_ptr, d.mat_key_hash, d.mesh_idx, d.first_index,
                                        d.index_count, d.is_cutout ? 2u : 1u, d.cull_none ? 1u : 0u,
                                        d.stencil_ref);
                                    Vulkan::VkGpuSkinningPass::PinSkinGbufDrawGlobal(
                                        {key, d.selected_ordinal});
                                }
                            }
                        } else if (is_static_mdi) {
                            const auto br =
                                Vulkan::StaticMeshRegistry::SnapshotGbufMdiBisectRangeGlobal();
                            for (const auto& d : br.draws) {
                                Vulkan::StaticMeshRegistry::PinGbufMdiDrawGlobal(
                                    {d.inst_id, d.mesh_id, d.entity_slot, d.selected_ordinal});
                            }
                        } else if (is_skin_mdi) {
                            const auto sr =
                                Vulkan::VkGpuSkinningPass::SnapshotSkinGbufBisectRangeGlobal();
                            for (const auto& d : sr.draws) {
                                const auto key = Vulkan::MakeGpuSkinGbufBisectKey(
                                    d.model_ins_ptr, d.mat_key_hash, d.mesh_idx, d.first_index,
                                    d.index_count, d.is_cutout ? 2u : 1u, d.cull_none ? 1u : 0u,
                                    d.stencil_ref);
                                Vulkan::VkGpuSkinningPass::PinSkinGbufDrawGlobal(
                                    {key, d.selected_ordinal});
                            }
                        } else {
                            Vulkan::BbDrawBisect::RequestPinRange(static_cast<u32>(dmin),
                                                                  static_cast<u32>(dmax));
                        }
                    }
                }
                ImGui::SameLine();
                {
                    char clr_lbl[64];
                    std::snprintf(clr_lbl, sizeof(clr_lbl), "%s (%u)##uni_bisect_clr",
                                  BbSettings::MenuText("Clear Pins", "Снять пины"), uni_pin_cnt);
                    if (ImGui::Button(clr_lbl) && uni_pin_cnt > 0u) {
                        if (is_unified_all_active) {
                            Vulkan::BbDrawBisect::ClearPinnedDraws();
                            Vulkan::StaticMeshRegistry::ClearGbufMdiPinsGlobal();
                            Vulkan::VkGpuSkinningPass::ClearSkinGbufPinsGlobal();
                        } else if (is_static_mdi) {
                            Vulkan::StaticMeshRegistry::ClearGbufMdiPinsGlobal();
                        } else if (is_skin_mdi) {
                            Vulkan::VkGpuSkinningPass::ClearSkinGbufPinsGlobal();
                        } else {
                            Vulkan::BbDrawBisect::ClearPinnedDraws();
                        }
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button("Reset##uni_bisect")) {
                    dmin = 0;
                    dmax = 0;
                    rng_changed = true;
                    Vulkan::BbDrawBisect::ClearPinnedDraws();
                    Vulkan::StaticMeshRegistry::ClearGbufMdiPinsGlobal();
                    Vulkan::VkGpuSkinningPass::ClearSkinGbufPinsGlobal();
                    BbUnifiedBisect::ApplyMode(s, true, filt, /*reset_ranges=*/true);
                    if (is_legacy || is_unified_all_active) {
                        s.dbg_draw_skip_shadow_mdi.store(false, std::memory_order_relaxed);
                        s.dbg_draw_force_legacy_shadows.store(false, std::memory_order_relaxed);
                        Vulkan::BbDrawBisect::g_hide_selected.store(true, std::memory_order_relaxed);
                        Vulkan::BbDrawBisect::g_force_twosided_shadow.store(false, std::memory_order_relaxed);
                    }
                }
                if (is_legacy || is_unified_all_active) {
                    ImGui::SameLine();
                    if (ImGui::Button(BbSettings::MenuText("Log -> logs/##uni_bisect", "В лог##uni_bisect")) &&
                        (dmin >= 1 || uni_pin_cnt > 0u)) {
                        s.dbg_draw_log_once.store(true, std::memory_order_relaxed);
                    }
                }
                static double uni_pins_copied_until = 0.0;
                if (uni_pin_cnt > 0u) {
                    ImGui::SameLine();
                    if (ImGui::Button(BbSettings::MenuText("Copy Pins##uni_bisect",
                                                           "Копировать пины##uni_bisect"))) {
                        std::string out;
                        out.reserve(768u);
                        char line[256];
                        if (is_unified_all_active) {
                            const auto lpins = Vulkan::BbDrawBisect::SnapshotPinnedDraws();
                            const auto spins =
                                Vulkan::StaticMeshRegistry::SnapshotGbufMdiPinsGlobal();
                            const auto kpins =
                                Vulkan::VkGpuSkinningPass::SnapshotSkinGbufPinsGlobal();
                            std::snprintf(
                                line, sizeof(line),
                                "ALL DRAWS (Active) #%d..#%d + Pins[%zu Leg | %zu Static | %zu Skin]:",
                                dmin, dmax, lpins.size(), spins.size(), kpins.size());
                            out += line;
                            for (const auto& pk : lpins) {
                                std::snprintf(
                                    line, sizeof(line),
                                    "\n  [Legacy] #%u idx=%u %ux%u [MRT=%u] vs=%016llx ps=%016llx",
                                    pk.orig_ordinal, pk.idx_cnt, unsigned(pk.w), unsigned(pk.h),
                                    unsigned(pk.mrt), static_cast<unsigned long long>(pk.vs),
                                    static_cast<unsigned long long>(pk.ps));
                                out += line;
                            }
                            for (const auto& pk : spins) {
                                std::snprintf(line, sizeof(line),
                                              "\n  [StaticMDI] #%u inst=%u mesh=%u eslot=%u",
                                              pk.orig_ordinal, pk.inst_id, pk.mesh_id,
                                              pk.entity_slot);
                                out += line;
                            }
                            for (const auto& pe : kpins) {
                                std::snprintf(
                                    line, sizeof(line),
                                    "\n  [SkinMDI] #%u model=0x%llx mesh=%u idx=%u first=%u mat_hash=0x%016llx",
                                    pe.orig_ordinal,
                                    static_cast<unsigned long long>(pe.key.model_ins_ptr),
                                    pe.key.mesh_idx, pe.key.index_count, pe.key.first_index,
                                    static_cast<unsigned long long>(pe.key.mat_key_hash));
                                out += line;
                            }
                        } else if (is_static_mdi) {
                            const auto pins = Vulkan::StaticMeshRegistry::SnapshotGbufMdiPinsGlobal();
                            std::snprintf(line, sizeof(line),
                                          "StaticMDI Bisect #%d..#%d + Pins[%zu]:", dmin, dmax,
                                          pins.size());
                            out += line;
                            for (const auto& pk : pins) {
                                std::snprintf(line, sizeof(line),
                                              "\n  #%u inst=%u mesh=%u eslot=%u",
                                              pk.orig_ordinal, pk.inst_id, pk.mesh_id,
                                              pk.entity_slot);
                                out += line;
                            }
                        } else if (is_skin_mdi) {
                            const auto pins = Vulkan::VkGpuSkinningPass::SnapshotSkinGbufPinsGlobal();
                            std::snprintf(line, sizeof(line),
                                          "SkinMDI Bisect #%d..#%d + Pins[%zu]:", dmin, dmax,
                                          pins.size());
                            out += line;
                            for (const auto& pe : pins) {
                                std::snprintf(
                                    line, sizeof(line),
                                    "\n  #%u model=0x%llx mesh=%u idx=%u first=%u mat_hash=0x%016llx",
                                    pe.orig_ordinal,
                                    static_cast<unsigned long long>(pe.key.model_ins_ptr),
                                    pe.key.mesh_idx, pe.key.index_count, pe.key.first_index,
                                    static_cast<unsigned long long>(pe.key.mat_key_hash));
                                out += line;
                            }
                        } else {
                            const auto pins = Vulkan::BbDrawBisect::SnapshotPinnedDraws();
                            std::snprintf(line, sizeof(line),
                                          "DrawBisect (filt=%d) #%d..#%d + Pins[%zu]:", filt, dmin,
                                          dmax, pins.size());
                            out += line;
                            for (const auto& pk : pins) {
                                std::snprintf(
                                    line, sizeof(line),
                                    "\n  #%u idx=%u %ux%u [MRT=%u] vs=%016llx ps=%016llx",
                                    pk.orig_ordinal, pk.idx_cnt, unsigned(pk.w), unsigned(pk.h),
                                    unsigned(pk.mrt), static_cast<unsigned long long>(pk.vs),
                                    static_cast<unsigned long long>(pk.ps));
                                out += line;
                            }
                        }
                        ImGui::SetClipboardText(out.c_str());
                        uni_pins_copied_until = ImGui::GetTime() + 1.5;
                    }
                    if (ImGui::GetTime() < uni_pins_copied_until) {
                        ImGui::SameLine();
                        ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                                           BbSettings::MenuText("Copied!", "Скопировано!"));
                    }
                }
                if (rng_changed) {
                    min_atom->store(dmin, std::memory_order_relaxed);
                    max_atom->store(dmax, std::memory_order_relaxed);
                }
                const auto synced_uni_split =
                    is_unified_all_active
                        ? BbUnifiedBisect::SplitUnifiedRange(dmin, dmax, n_leg, n_smdi, n_skmdi)
                        : BbUnifiedBisect::UnifiedRangeSplit{};
                if (is_unified_all_active) {
                    s.dbg_draw_min.store(synced_uni_split.leg_min, std::memory_order_relaxed);
                    s.dbg_draw_max.store(synced_uni_split.leg_max, std::memory_order_relaxed);
                    s.dbg_gbuf_mdi_bisect_min.store(synced_uni_split.smdi_min,
                                                    std::memory_order_relaxed);
                    s.dbg_gbuf_mdi_bisect_max.store(synced_uni_split.smdi_max,
                                                    std::memory_order_relaxed);
                    s.dbg_skin_gbuf_bisect_min.store(synced_uni_split.skmdi_min,
                                                     std::memory_order_relaxed);
                    s.dbg_skin_gbuf_bisect_max.store(synced_uni_split.skmdi_max,
                                                     std::memory_order_relaxed);
                }

                // Clickable pin chips (click to unpin individual items)
                if (uni_pin_cnt > 0u) {
                    bool first_chip = true;
                    if (is_unified_all_active || is_legacy) {
                        const auto pins = Vulkan::BbDrawBisect::SnapshotPinnedDraws();
                        for (std::size_t pi = 0u; pi < pins.size(); ++pi) {
                            const auto& pk = pins[pi];
                            char clbl[96];
                            std::snprintf(clbl, sizeof(clbl), "x %s#%u idx=%u ps=%08llx##drp%zu",
                                          is_unified_all_active ? "[Leg] " : "", pk.orig_ordinal,
                                          pk.idx_cnt,
                                          static_cast<unsigned long long>(pk.ps & 0xFFFFFFFFULL),
                                          pi);
                            if (render_pin_chip(clbl, first_chip)) {
                                Vulkan::BbDrawBisect::UnpinDrawKey(pk.vs, pk.ps, pk.idx_cnt);
                            }
                        }
                    }
                    if (is_unified_all_active || is_static_mdi) {
                        const auto pins = Vulkan::StaticMeshRegistry::SnapshotGbufMdiPinsGlobal();
                        for (std::size_t pi = 0u; pi < pins.size(); ++pi) {
                            const auto& pk = pins[pi];
                            char clbl[96];
                            std::snprintf(clbl, sizeof(clbl), "x %s#%u inst=%u m=%u##smp%zu",
                                          is_unified_all_active ? "[Static] " : "",
                                          pk.orig_ordinal, pk.inst_id, pk.mesh_id, pi);
                            if (render_pin_chip(clbl, first_chip)) {
                                Vulkan::StaticMeshRegistry::UnpinGbufMdiDrawGlobal(pk.inst_id,
                                                                                   pk.mesh_id);
                            }
                        }
                    }
                    if (is_unified_all_active || is_skin_mdi) {
                        const auto pins = Vulkan::VkGpuSkinningPass::SnapshotSkinGbufPinsGlobal();
                        for (std::size_t pi = 0u; pi < pins.size(); ++pi) {
                            const auto& pe = pins[pi];
                            char clbl[96];
                            std::snprintf(clbl, sizeof(clbl), "x %s#%u m=%u idx=%u##skp%zu",
                                          is_unified_all_active ? "[Skin] " : "",
                                          pe.orig_ordinal, pe.key.mesh_idx, pe.key.index_count,
                                          pi);
                            if (render_pin_chip(clbl, first_chip)) {
                                Vulkan::VkGpuSkinningPass::UnpinSkinGbufDrawGlobal(pe.key);
                            }
                        }
                    }
                }

                // ---- Mode-specific inspector + standardized Copy Selected / Pair / Range --------
                static constexpr const char* kFilterAsciiNames[BbUnifiedBisect::kFilterCount] = {
                    "All Legacy Draws",
                    "Legacy G-Buffer (4+ MRT)",
                    "VFX / Forward (1-2 MRT)",
                    "Shadow Passes (CSM / Local)",
                    "Decals (5 MRT)",
                    "Static World (G-Buffer MDI)",
                    "Characters & NPC (Skinned G-Buffer MDI)",
                    "ALL DRAWS",
                };
                auto build_bisect_context_header = [&]() -> std::string {
                    const std::string loc = BbGuestHooks::CurrentLocationLabel() +
                                            BbGuestHooks::CurrentLocationTelemetrySuffix();
                    const bool gbuf_on =
                        (Vulkan::GetGbufMdiMode() == Vulkan::GbufMdiMode::Active) &&
                        !s.dbg_gbuf_mdi_force_legacy.load(std::memory_order_relaxed);
                    const bool sh_on =
                        (Vulkan::GetShadowMdiMode() == Vulkan::ShadowMdiMode::Active) &&
                        !s.dbg_shadow_mdi_force_legacy.load(std::memory_order_relaxed) &&
                        !s.dbg_draw_force_legacy_shadows.load(std::memory_order_relaxed);
                    const bool skin_on =
                        (Vulkan::GetGpuSkinningMode() == Vulkan::GpuSkinningMode::Active) &&
                        !s.dbg_gpu_skinning_force_legacy.load(std::memory_order_relaxed) &&
                        !s.dbg_skin_gbuf_force_legacy.load(std::memory_order_relaxed);
                    const bool cl_on =
                        (Vulkan::GetClusteredLightsMode() == Vulkan::ClusteredLightsMode::Active) &&
                        !s.dbg_clustered_lights_force_legacy.load(std::memory_order_relaxed);
                    const int sh_q = s.shadow_quality.load(std::memory_order_relaxed);
                    const int dsh = BbSettings::EffectiveDynamicShadowsMode();
                    const char* dsh_str =
                        (dsh == 2) ? "EnhancedFull"
                                   : ((dsh == 3) ? "EnhancedBal"
                                                 : ((dsh == 1) ? "Default" : "Off"));
                    const float bl_af = Vulkan::BindlessRegistry::ActiveAnisoLevelGlobal();
                    char buf[640];
                    std::snprintf(
                        buf, sizeof(buf),
                        "[BisectContext] Filter=\"%s\" | Loc=\"%s\" | "
                        "GbufMDI=%s ShadowMDI=%s SkinMDI=%s Clustered=%s ShQ=%d DynSh=%s "
                        "AF=%d(BL=%.0f) Up=%s AA=%d Jit=%d\n",
                        kFilterAsciiNames[BbUnifiedBisect::ClampFilter(filt)], loc.c_str(),
                        gbuf_on ? "ON" : "Legacy", sh_on ? "ON" : "Legacy",
                        skin_on ? "ON" : "Legacy", cl_on ? "ON" : "Legacy", sh_q, dsh_str,
                        s.anisotropic.load(std::memory_order_relaxed), bl_af,
                        BbSettings::UpscalerName(s.upscaler.load(std::memory_order_relaxed)),
                        s.aa_mode.load(std::memory_order_relaxed),
                        s.jitter.load(std::memory_order_relaxed) ? 1 : 0);
                    return std::string(buf);
                };
                static double pair_copied_until = 0.0;
                static bool pair_copied_matched = false;
                static u8 pair_copied_score = 0u;
                static bool pair_copied_shadow_matched = false;
                static bool pair_copied_rt_cmp = false;
                {
                    Vulkan::BbDrawBisect::PairCaptureResult pres{};
                    if (Vulkan::BbDrawBisect::ConsumePairCaptureResult(pres)) {
                        static constexpr const char* kMatchTags[5] = {
                            "", " [match=idx]", " [match=idx+tex]", " [match=exact]",
                            " [match=exact+inst]"};
                        std::string combined = pres.mdi_report;
                        combined += "\n\n";
                        if (pres.kind == Vulkan::BbDrawBisect::PairTargetKind::LegacyGbuf) {
                            if (pres.shadow_matched) {
                                combined += Vulkan::BbDrawBisect::FormatLegacyDrawReport(
                                    pres.shadow_detail, 0, pres.csm_hits, pres.csm_cull,
                                    pres.local_hits, pres.local_max_res, pres.local_cull,
                                    kMatchTags[pres.shadow_match_score < 5u
                                                   ? pres.shadow_match_score
                                                   : 0u],
                                    "LegacyShadowBisect");
                            } else {
                                char miss_buf[192];
                                std::snprintf(
                                    miss_buf, sizeof(miss_buf),
                                    "[LegacyShadowBisect] NOT FOUND (idx=%u did not cast a Legacy shadow within 10 frames)",
                                    pres.target_idx_cnt);
                                combined += miss_buf;
                            }
                            pair_copied_matched = pres.shadow_matched;
                            pair_copied_score = pres.shadow_match_score;
                            pair_copied_shadow_matched = pres.shadow_matched;
                        } else if (pres.kind == Vulkan::BbDrawBisect::PairTargetKind::ShadowPass) {
                            if (pres.matched) {
                                combined += Vulkan::BbDrawBisect::FormatLegacyDrawReport(
                                    pres.legacy_detail, 0, pres.csm_hits, pres.csm_cull,
                                    pres.local_hits, pres.local_max_res, pres.local_cull,
                                    kMatchTags[pres.match_score < 5u ? pres.match_score : 0u],
                                    "LegacyGbufBisect");
                            } else {
                                char miss_buf[192];
                                std::snprintf(
                                    miss_buf, sizeof(miss_buf),
                                    "[LegacyGbufBisect] NOT FOUND (idx=%u did not emit a Main-Scene G-Buffer draw within 10 frames)",
                                    pres.target_idx_cnt);
                                combined += miss_buf;
                            }
                            pair_copied_matched = pres.matched;
                            pair_copied_score = pres.match_score;
                            pair_copied_shadow_matched = false;
                        } else {
                            if (pres.matched) {
                                combined += Vulkan::BbDrawBisect::FormatLegacyDrawReport(
                                    pres.legacy_detail, 0, pres.csm_hits, pres.csm_cull,
                                    pres.local_hits, pres.local_max_res, pres.local_cull,
                                    kMatchTags[pres.match_score < 5u ? pres.match_score : 0u]);
                            } else {
                                char miss_buf[192];
                                std::snprintf(
                                    miss_buf, sizeof(miss_buf),
                                    "[LegacyDrawBisect] NOT FOUND (idx=%u did not emit in Legacy within 10 frames)",
                                    pres.target_idx_cnt);
                                combined += miss_buf;
                            }
                            if (pres.shadow_matched) {
                                combined += "\n\n";
                                combined += Vulkan::BbDrawBisect::FormatLegacyDrawReport(
                                    pres.shadow_detail, 0, pres.csm_hits, pres.csm_cull,
                                    pres.local_hits, pres.local_max_res, pres.local_cull,
                                    kMatchTags[pres.shadow_match_score < 5u
                                                   ? pres.shadow_match_score
                                                   : 0u],
                                    "LegacyShadowBisect");
                            }
                            if (!pres.rt_compare_report.empty()) {
                                combined += "\n\n";
                                combined += pres.rt_compare_report;
                            }
                            pair_copied_matched = pres.matched;
                            pair_copied_score = pres.match_score;
                            pair_copied_shadow_matched = pres.shadow_matched;
                            pair_copied_rt_cmp = !pres.rt_compare_report.empty();
                        }
                        ImGui::SetClipboardText(combined.c_str());
                        pair_copied_until = ImGui::GetTime() + 2.5;
                    }
                }
                const bool pair_busy =
                    Vulkan::BbDrawBisect::g_pair_capture_active.load(std::memory_order_relaxed);
                auto render_pair_status_badge = [&]() {
                    if (pair_busy) {
                        ImGui::SameLine();
                        ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.35f, 1.0f), "%s",
                                           BbSettings::MenuText("Capturing Pair+RT...",
                                                                "Снимаю пару+RT..."));
                    } else if (ImGui::GetTime() < pair_copied_until) {
                        ImGui::SameLine();
                        if (pair_copied_matched) {
                            ImGui::TextColored(
                                ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s (%s%s%s)",
                                BbSettings::MenuText("Pair Copied!", "Пара скопирована!"),
                                pair_copied_score >= 3u
                                    ? "exact"
                                    : (pair_copied_score == 2u ? "idx+tex" : "idx"),
                                pair_copied_shadow_matched ? "+sh" : "",
                                pair_copied_rt_cmp ? "+RT" : "");
                        } else {
                            ImGui::TextColored(
                                ImVec4(1.0f, 0.55f, 0.35f, 1.0f), "%s",
                                BbSettings::MenuText("Pair Copied (counterpart miss)",
                                                     "Пара скопирована (пара не найдена)"));
                        }
                    }
                };
                const bool is_uni_single = is_unified_all_active && (dmin >= 1 && dmin == dmax);
                const bool is_uni_multi = is_unified_all_active && (dmin >= 1 && dmax > dmin);
                const auto uni_sel =
                    is_uni_single
                        ? BbUnifiedBisect::ClassifyUnifiedOrdinal(dmin, n_leg, n_smdi, n_skmdi)
                        : BbUnifiedBisect::UnifiedOrdinalTarget{};
                const bool show_static_inspector =
                    is_static_mdi ||
                    (is_uni_single &&
                     uni_sel.kind == BbUnifiedBisect::UnifiedBackendKind::StaticMdi);
                const bool show_skin_inspector =
                    is_skin_mdi ||
                    (is_uni_single &&
                     uni_sel.kind == BbUnifiedBisect::UnifiedBackendKind::SkinnedMdi);
                const bool show_legacy_inspector =
                    is_legacy ||
                    (is_uni_single && uni_sel.kind == BbUnifiedBisect::UnifiedBackendKind::Legacy);
                const int leg_insp_ord =
                    (is_uni_single && uni_sel.kind == BbUnifiedBisect::UnifiedBackendKind::Legacy)
                        ? uni_sel.local_ordinal
                        : dmin;
                const int leg_insp_tot = is_uni_single ? n_leg : total;

                if (is_uni_single) {
                    const char* bname =
                        (uni_sel.kind == BbUnifiedBisect::UnifiedBackendKind::StaticMdi)
                            ? "Static World MDI"
                            : ((uni_sel.kind == BbUnifiedBisect::UnifiedBackendKind::SkinnedMdi)
                                   ? "Skinned G-Buffer MDI"
                                   : "Legacy Draw");
                    const int btot =
                        (uni_sel.kind == BbUnifiedBisect::UnifiedBackendKind::StaticMdi)
                            ? n_smdi
                            : ((uni_sel.kind == BbUnifiedBisect::UnifiedBackendKind::SkinnedMdi)
                                   ? n_skmdi
                                   : n_leg);
                    ImGui::TextColored(ImVec4(0.55f, 0.90f, 1.0f, 1.0f),
                                       "Unified #%d/%d -> [%s #%d/%d]", dmin, total, bname,
                                       uni_sel.local_ordinal, btot);
                }

                if (is_uni_multi) {
                    ImGui::TextDisabled(
                        "ALL DRAWS Range #%d..#%d -> Legacy: %d..%d | Static MDI: %d..%d | Skin MDI: %d..%d",
                        dmin, dmax, synced_uni_split.leg_min, synced_uni_split.leg_max,
                        synced_uni_split.smdi_min, synced_uni_split.smdi_max,
                        synced_uni_split.skmdi_min, synced_uni_split.skmdi_max);
                    auto format_unified_range_report = [&]() {
                        std::string out = build_bisect_context_header();
                        out.reserve(out.size() + 2048u);
                        char line[512];
                        std::snprintf(
                            line, sizeof(line),
                            "[AllDrawsBisectRange] #%d..#%d (total=%d: Legacy=%d StaticMDI=%d SkinMDI=%d)\n",
                            dmin, dmax, total, n_leg, n_smdi, n_skmdi);
                        out += line;
                        if (synced_uni_split.leg_min >= 1) {
                            const auto lrange = Vulkan::BbDrawBisect::SnapshotLegacyRangeGlobal();
                            static constexpr const char* kCullNames[4] = {
                                "None", "Front", "Back", "Front+Back"};
                            std::snprintf(line, sizeof(line),
                                          "[LegacySlice] #%d..#%d (captured=%zu)\n",
                                          synced_uni_split.leg_min, synced_uni_split.leg_max,
                                          lrange.draws.size());
                            out += line;
                            for (const auto& d : lrange.draws) {
                                std::snprintf(
                                    line, sizeof(line),
                                    "  #%u idx=%u inst=%u | %ux%u [%u MRT] cull=%s | VS=%016llx PS=%016llx\n",
                                    d.ordinal, d.idx_cnt, d.inst_cnt, unsigned(d.w), unsigned(d.h),
                                    unsigned(d.mrt), kCullNames[d.cull & 3u],
                                    static_cast<unsigned long long>(d.vs),
                                    static_cast<unsigned long long>(d.ps));
                                out += line;
                            }
                        }
                        if (synced_uni_split.smdi_min >= 1) {
                            const auto brange =
                                Vulkan::StaticMeshRegistry::SnapshotGbufMdiBisectRangeGlobal();
                            std::snprintf(line, sizeof(line),
                                          "[StaticMdiSlice] #%d..#%d (captured=%zu)\n",
                                          synced_uni_split.smdi_min, synced_uni_split.smdi_max,
                                          brange.draws.size());
                            out += line;
                            for (const auto& d : brange.draws) {
                                std::snprintf(
                                    line, sizeof(line),
                                    "  #%u/%u inst=%u eslot=%u mesh=%u bkt=%u idx=%u mat=%u lset=%u\n",
                                    d.selected_ordinal, d.total_visible, d.inst_id, d.entity_slot,
                                    d.mesh_id, d.pso_bucket, d.index_count, d.mat_id,
                                    d.live_mat_id_u8);
                                out += line;
                            }
                        }
                        if (synced_uni_split.skmdi_min >= 1) {
                            const auto srange =
                                Vulkan::VkGpuSkinningPass::SnapshotSkinGbufBisectRangeGlobal();
                            std::snprintf(line, sizeof(line),
                                          "[SkinMdiSlice] #%d..#%d (captured=%zu)\n",
                                          synced_uni_split.skmdi_min, synced_uni_split.skmdi_max,
                                          srange.draws.size());
                            out += line;
                            for (const auto& d : srange.draws) {
                                std::snprintf(
                                    line, sizeof(line),
                                    "  #%u/%u model=0x%llx mesh=%u idx=%u mat=%u hash=0x%016llx %s %s\n",
                                    d.selected_ordinal, d.total_visible,
                                    static_cast<unsigned long long>(d.model_ins_ptr), d.mesh_idx,
                                    d.index_count, d.mat_id,
                                    static_cast<unsigned long long>(d.mat_key_hash),
                                    d.is_cutout ? "Cutout" : "Opaque",
                                    d.cull_none ? "TwoSided" : "CullBack");
                                out += line;
                            }
                        }
                        return out;
                    };
                    if (ImGui::Button(BbSettings::MenuText(
                            "Log Range to stderr##uni_all_rng",
                            "Записать диапазон в stderr##uni_all_rng"))) {
                        const std::string report = format_unified_range_report();
                        std::fprintf(stderr, "%s", report.c_str());
                        std::fflush(stderr);
                    }
                    ImGui::SameLine();
                    static double uni_all_rng_copied_until = 0.0;
                    if (ImGui::Button(BbSettings::MenuText(
                            "Copy Range##uni_all_rng", "Копировать диапазон##uni_all_rng"))) {
                        const std::string report = format_unified_range_report();
                        ImGui::SetClipboardText(report.c_str());
                        uni_all_rng_copied_until = ImGui::GetTime() + 1.5;
                    }
                    if (ImGui::GetTime() < uni_all_rng_copied_until) {
                        ImGui::SameLine();
                        ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                                           BbSettings::MenuText("Copied!", "Скопировано!"));
                    }
                } else if (show_static_inspector) {
                    const auto& binfo = static_binfo;
                    if (dmin >= 1 && dmin == dmax && binfo.valid) {
                        static constexpr const char* kLsetSrcNames[4] = {"dir", "ex", "k0", "miss"};
                        const char* src_str = kLsetSrcNames[binfo.lset_src & 3u];
                        const char* skip_str =
                            (binfo.is_pure_gbuf && binfo.in_rt_gbuf_tbl)
                                ? "pure+rt"
                                : (binfo.is_pure_gbuf ? "pure"
                                                      : (binfo.in_rt_gbuf_tbl ? "rt" : "none"));
                        static constexpr const char* kMatStateNames[4] = {"free", "live", "quar", "rsv"};
                        static constexpr const char* kViewMatchNames[3] = {"MISMATCH", "EQ", "NA"};
                        const char* mstate_str = kMatStateNames[binfo.mat_slot_state & 3u];
                        ImGui::Text("MDI #%u/%u: inst=%u eslot=%u mesh=%u bkt=%u idx=%u mat=%u "
                                    "lset=%u(st=%u src=%s ucnt=%u) skip=%s dol=(%u,%u)%s",
                                    binfo.selected_ordinal, binfo.total_visible, binfo.inst_id,
                                    binfo.entity_slot, binfo.mesh_id, binfo.pso_bucket,
                                    binfo.index_count, binfo.mat_id, binfo.live_mat_id_u8,
                                    binfo.static_mat_id_u8, src_str, binfo.lset_ucnt, skip_str,
                                    static_cast<unsigned>(binfo.dol1_slot),
                                    static_cast<unsigned>(binfo.dol2_slot),
                                    (binfo.pso_bucket == 4u) ? " [Cutout1L]" : "");
                        ImGui::TextColored(
                            binfo.mat_live ? ImVec4(0.65f, 0.90f, 0.72f, 1.0f)
                                           : ImVec4(1.0f, 0.35f, 0.35f, 1.0f),
                            "  State: mat(live=%u st=%s ref=%u dirty=%u hash=0x%08x flver=0x%x) "
                            "mesh(alive=%u ref=%u m_mat=%u cgen=%u/%u lod=%u)",
                            binfo.mat_live ? 1u : 0u, mstate_str, binfo.mat_ref_count,
                            binfo.mat_dirty ? 1u : 0u, binfo.mat_key_hash, binfo.flver_mat_flags,
                            binfo.mesh_alive ? 1u : 0u, binfo.mesh_ref_count, binfo.mesh_meta_mat_id,
                            binfo.mesh_chunk_gen, binfo.inst_chunk_gen,
                            static_cast<unsigned>(binfo.inst_lod));
                        ImGui::TextDisabled(
                            "  Geo  : vb=0x%llx(str=%u) ib=0x%llx(%s first=%u voff=%d) "
                            "alb=(%.2f,%.2f,%.2f,%.2f)",
                            static_cast<unsigned long long>(binfo.vb_va),
                            static_cast<unsigned>(binfo.vb_stride),
                            static_cast<unsigned long long>(binfo.ib_va),
                            binfo.is_u32_index ? "u32" : "u16", binfo.first_index,
                            binfo.vertex_offset, binfo.albedo_scale[0], binfo.albedo_scale[1],
                            binfo.albedo_scale[2], binfo.albedo_scale[3]);
                        if (binfo.pso_bucket == 4u) {
                            ImGui::TextDisabled("  Cutout: aref=%.3f dth=%.3f", binfo.alpha_cutoff,
                                                binfo.dither_scale);
                        }
                        static constexpr const char* kTexNames[9] = {
                            "Diff0", "Norm0", "Spec0", "Shin0", "Diff1",
                            "Norm1", "Spec1", "Shin1", "Mask",
                        };
                        auto show_tex_slot = [](u32 bkt, int ti) noexcept -> bool {
                            if (ti < 4) return true;
                            if (bkt == 2u) return ti == 4 || ti == 8;
                            if (bkt == 3u) return true;
                            return false;
                        };
                        for (int ti = 0; ti < 9; ++ti) {
                            if (!show_tex_slot(binfo.pso_bucket, ti)) {
                                continue;
                            }
                            const auto& t = binfo.mat_tex[ti];
                            const bool bad = (t.view_match == 0u ||
                                              (t.lookup_slot != 0xFFFFu && t.lookup_slot != t.slot));
                            ImGui::TextColored(
                                bad ? ImVec4(1.0f, 0.45f, 0.35f, 1.0f)
                                    : ImVec4(0.62f, 0.66f, 0.72f, 1.0f),
                                "  %-5s: slot=%-5u va=0x%012llx %ux%u fmt=%u srgb=%u rt=%u live=%u "
                                "lk=%u(d=%u) tc_n=%u leg=%s",
                                kTexNames[ti], static_cast<unsigned>(t.slot),
                                static_cast<unsigned long long>(t.guest_va), t.width, t.height,
                                t.vk_format, static_cast<unsigned>(t.is_srgb),
                                static_cast<unsigned>(t.is_gpu_rt), static_cast<unsigned>(t.live),
                                static_cast<unsigned>(t.lookup_slot),
                                static_cast<unsigned>(t.lookup_depth),
                                static_cast<unsigned>(t.cache_overlaps),
                                kViewMatchNames[t.view_match < 3u ? t.view_match : 2u]);
                        }
                        ImGui::TextDisabled(
                            "  DOL1 : slot=%-5u va=0x%012llx %ux%u fmt=%u srgb=%u rt=%u live=%u "
                            "lk=%u(d=%u) tc_n=%u leg=%s",
                            static_cast<unsigned>(binfo.dol1_tex.slot),
                            static_cast<unsigned long long>(binfo.dol1_tex.guest_va),
                            binfo.dol1_tex.width, binfo.dol1_tex.height, binfo.dol1_tex.vk_format,
                            static_cast<unsigned>(binfo.dol1_tex.is_srgb),
                            static_cast<unsigned>(binfo.dol1_tex.is_gpu_rt),
                            static_cast<unsigned>(binfo.dol1_tex.live),
                            static_cast<unsigned>(binfo.dol1_tex.lookup_slot),
                            static_cast<unsigned>(binfo.dol1_tex.lookup_depth),
                            static_cast<unsigned>(binfo.dol1_tex.cache_overlaps),
                            kViewMatchNames[binfo.dol1_tex.view_match < 3u
                                                ? binfo.dol1_tex.view_match
                                                : 2u]);
                        ImGui::TextDisabled(
                            "  DOL2 : slot=%-5u va=0x%012llx %ux%u fmt=%u srgb=%u rt=%u live=%u "
                            "lk=%u(d=%u) tc_n=%u leg=%s",
                            static_cast<unsigned>(binfo.dol2_tex.slot),
                            static_cast<unsigned long long>(binfo.dol2_tex.guest_va),
                            binfo.dol2_tex.width, binfo.dol2_tex.height, binfo.dol2_tex.vk_format,
                            static_cast<unsigned>(binfo.dol2_tex.is_srgb),
                            static_cast<unsigned>(binfo.dol2_tex.is_gpu_rt),
                            static_cast<unsigned>(binfo.dol2_tex.live),
                            static_cast<unsigned>(binfo.dol2_tex.lookup_slot),
                            static_cast<unsigned>(binfo.dol2_tex.lookup_depth),
                            static_cast<unsigned>(binfo.dol2_tex.cache_overlaps),
                            kViewMatchNames[binfo.dol2_tex.view_match < 3u
                                                ? binfo.dol2_tex.view_match
                                                : 2u]);
                        auto format_mdi_bisect_report = [&]() {
                            std::string out = build_bisect_context_header();
                            out.reserve(out.size() + 1536u);
                            char line[384];
                            std::snprintf(
                                line, sizeof(line),
                                "[GbufMdiBisect] #%u/%u inst=%u eslot=%u mesh=%u bkt=%u idx=%u mat=%u "
                                "lset=%u(st=%u src=%s ucnt=%u) skip=%s(pure=%u rt_tbl=%u) dol=(%u,%u)\n",
                                binfo.selected_ordinal, binfo.total_visible, binfo.inst_id,
                                binfo.entity_slot, binfo.mesh_id, binfo.pso_bucket, binfo.index_count,
                                binfo.mat_id, binfo.live_mat_id_u8, binfo.static_mat_id_u8, src_str,
                                binfo.lset_ucnt, skip_str, binfo.is_pure_gbuf ? 1u : 0u,
                                binfo.in_rt_gbuf_tbl ? 1u : 0u,
                                static_cast<unsigned>(binfo.dol1_slot),
                                static_cast<unsigned>(binfo.dol2_slot));
                            out += line;
                            std::snprintf(
                                line, sizeof(line),
                                "  [GbufMdiBisect] State mat(live=%u st=%s ref=%u dirty=%u hash=0x%08x "
                                "flver=0x%x) mesh(alive=%u ref=%u m_mat=%u cgen=%u/%u lod=%u fl=0x%x)\n",
                                binfo.mat_live ? 1u : 0u, mstate_str, binfo.mat_ref_count,
                                binfo.mat_dirty ? 1u : 0u, binfo.mat_key_hash, binfo.flver_mat_flags,
                                binfo.mesh_alive ? 1u : 0u, binfo.mesh_ref_count,
                                binfo.mesh_meta_mat_id, binfo.mesh_chunk_gen, binfo.inst_chunk_gen,
                                static_cast<unsigned>(binfo.inst_lod), binfo.inst_flags);
                            out += line;
                            std::snprintf(
                                line, sizeof(line),
                                "  [GbufMdiBisect] Geo vb=0x%llx(str=%u) ib=0x%llx(%s first=%u voff=%d) "
                                "alb=(%.3f,%.3f,%.3f,%.3f) spec=(%.3f,%.3f,%.3f,%.3f) "
                                "uv01=(%.2f,%.2f,%.2f,%.2f)\n",
                                static_cast<unsigned long long>(binfo.vb_va),
                                static_cast<unsigned>(binfo.vb_stride),
                                static_cast<unsigned long long>(binfo.ib_va),
                                binfo.is_u32_index ? "u32" : "u16", binfo.first_index,
                                binfo.vertex_offset, binfo.albedo_scale[0], binfo.albedo_scale[1],
                                binfo.albedo_scale[2], binfo.albedo_scale[3], binfo.spec_rough[0],
                                binfo.spec_rough[1], binfo.spec_rough[2], binfo.spec_rough[3],
                                binfo.uv_scale01[0], binfo.uv_scale01[1], binfo.uv_scale01[2],
                                binfo.uv_scale01[3]);
                            out += line;
                            if (binfo.pso_bucket == 4u) {
                                std::snprintf(line, sizeof(line),
                                              "  [GbufMdiBisect] Cutout aref=%.3f dth=%.3f\n",
                                              binfo.alpha_cutoff, binfo.dither_scale);
                                out += line;
                            }
                            for (int ti = 0; ti < 9; ++ti) {
                                if (!show_tex_slot(binfo.pso_bucket, ti)) {
                                    continue;
                                }
                                const auto& t = binfo.mat_tex[ti];
                                std::snprintf(
                                    line, sizeof(line),
                                    "  [GbufMdiBisect] %-5s slot=%u va=0x%llx %ux%u fmt=%u srgb=%u "
                                    "rt=%u live=%u lk=%u(d=%u) tc_n=%u leg=%s\n",
                                    kTexNames[ti], static_cast<unsigned>(t.slot),
                                    static_cast<unsigned long long>(t.guest_va), t.width, t.height,
                                    t.vk_format, static_cast<unsigned>(t.is_srgb),
                                    static_cast<unsigned>(t.is_gpu_rt),
                                    static_cast<unsigned>(t.live),
                                    static_cast<unsigned>(t.lookup_slot),
                                    static_cast<unsigned>(t.lookup_depth),
                                    static_cast<unsigned>(t.cache_overlaps),
                                    kViewMatchNames[t.view_match < 3u ? t.view_match : 2u]);
                                out += line;
                            }
                            std::snprintf(
                                line, sizeof(line),
                                "  [GbufMdiBisect] DOL1  slot=%u va=0x%llx %ux%u fmt=%u srgb=%u "
                                "rt=%u live=%u lk=%u(d=%u) tc_n=%u leg=%s\n"
                                "  [GbufMdiBisect] DOL2  slot=%u va=0x%llx %ux%u fmt=%u srgb=%u "
                                "rt=%u live=%u lk=%u(d=%u) tc_n=%u leg=%s",
                                static_cast<unsigned>(binfo.dol1_tex.slot),
                                static_cast<unsigned long long>(binfo.dol1_tex.guest_va),
                                binfo.dol1_tex.width, binfo.dol1_tex.height, binfo.dol1_tex.vk_format,
                                static_cast<unsigned>(binfo.dol1_tex.is_srgb),
                                static_cast<unsigned>(binfo.dol1_tex.is_gpu_rt),
                                static_cast<unsigned>(binfo.dol1_tex.live),
                                static_cast<unsigned>(binfo.dol1_tex.lookup_slot),
                                static_cast<unsigned>(binfo.dol1_tex.lookup_depth),
                                static_cast<unsigned>(binfo.dol1_tex.cache_overlaps),
                                kViewMatchNames[binfo.dol1_tex.view_match < 3u
                                                    ? binfo.dol1_tex.view_match
                                                    : 2u],
                                static_cast<unsigned>(binfo.dol2_tex.slot),
                                static_cast<unsigned long long>(binfo.dol2_tex.guest_va),
                                binfo.dol2_tex.width, binfo.dol2_tex.height, binfo.dol2_tex.vk_format,
                                static_cast<unsigned>(binfo.dol2_tex.is_srgb),
                                static_cast<unsigned>(binfo.dol2_tex.is_gpu_rt),
                                static_cast<unsigned>(binfo.dol2_tex.live),
                                static_cast<unsigned>(binfo.dol2_tex.lookup_slot),
                                static_cast<unsigned>(binfo.dol2_tex.lookup_depth),
                                static_cast<unsigned>(binfo.dol2_tex.cache_overlaps),
                                kViewMatchNames[binfo.dol2_tex.view_match < 3u
                                                    ? binfo.dol2_tex.view_match
                                                    : 2u]);
                            out += line;
                            return out;
                        };
                        if (ImGui::Button(BbSettings::MenuText("Log to stderr##gbuf_mdi",
                                                               "Записать в stderr##gbuf_mdi"))) {
                            const std::string report = format_mdi_bisect_report();
                            std::fprintf(stderr, "%s\n", report.c_str());
                            std::fflush(stderr);
                        }
                        ImGui::SameLine();
                        static double gbuf_mdi_copied_until = 0.0;
                        if (ImGui::Button(BbSettings::MenuText("Copy Selected##gbuf_mdi",
                                                               "Копировать выбранный##gbuf_mdi"))) {
                            const std::string report = format_mdi_bisect_report();
                            ImGui::SetClipboardText(report.c_str());
                            gbuf_mdi_copied_until = ImGui::GetTime() + 1.5;
                        }
                        if (ImGui::GetTime() < gbuf_mdi_copied_until) {
                            ImGui::SameLine();
                            ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                                               BbSettings::MenuText("Copied!", "Скопировано!"));
                        }
                        ImGui::SameLine();
                        ImGui::BeginDisabled(pair_busy);
                        if (ImGui::Button(BbSettings::MenuText(
                                "Copy Pair (MDI + Legacy + Shadow + RT)##gbuf_mdi_pair",
                                "Копировать пару (MDI + Legacy + Shadow + RT)##gbuf_mdi_pair"))) {
                            Vulkan::BbDrawBisect::StartPairCapture(
                                Vulkan::BbDrawBisect::PairTargetKind::StaticGbufMdi,
                                binfo.index_count, binfo.vb_va, binfo.ib_va,
                                binfo.mat_tex[0].guest_va, format_mdi_bisect_report());
                        }
                        ImGui::EndDisabled();
                        render_pair_status_badge();
                    } else if (dmin >= 1 && dmax > dmin) {
                        const auto brange =
                            Vulkan::StaticMeshRegistry::SnapshotGbufMdiBisectRangeGlobal();
                        if (!brange.draws.empty()) {
                            const unsigned span_cnt = static_cast<unsigned>((dmax - dmin) + 1);
                            if (brange.truncated) {
                                ImGui::TextDisabled(
                                    "Static MDI Range #%u..#%u (%u draws, showing first %zu / cap %u)",
                                    brange.range_min, brange.range_max, span_cnt, brange.draws.size(),
                                    static_cast<unsigned>(Vulkan::kMaxGbufMdiBisectRangeDraws));
                            } else {
                                ImGui::TextDisabled("Static MDI Range #%u..#%u (%zu draws)",
                                                    brange.range_min, brange.range_max,
                                                    brange.draws.size());
                            }
                            auto format_mdi_bisect_range_report = [&]() {
                                static constexpr const char* kLsetSrcNames[4] = {
                                    "dir", "ex", "k0", "miss"};
                                static constexpr const char* kTexNames[9] = {
                                    "Diff0", "Norm0", "Spec0", "Shin0", "Diff1",
                                    "Norm1", "Spec1", "Shin1", "Mask"};
                                auto show_tex_slot = [](u32 bkt, int ti) noexcept -> bool {
                                    if (ti < 4) return true;
                                    if (bkt == 2u) return ti == 4 || ti == 8;
                                    if (bkt == 3u) return true;
                                    return false;
                                };
                                std::string out = build_bisect_context_header();
                                out.reserve(out.size() + brange.draws.size() * 384u + 1024u);
                                char line[512];
                                std::snprintf(
                                    line, sizeof(line),
                                    "[GbufMdiBisectRange] #%u..#%u (captured=%zu/%u total_vis=%u%s)\n",
                                    brange.range_min, brange.range_max, brange.draws.size(), span_cnt,
                                    brange.total_visible,
                                    brange.truncated ? " TRUNCATED_TO_64" : "");
                                out += line;
                                std::vector<std::uint32_t> seen_mats;
                                seen_mats.reserve(brange.draws.size());
                                for (const auto& d : brange.draws) {
                                    const char* dsrc = kLsetSrcNames[d.lset_src & 3u];
                                    const char* dskip =
                                        (d.is_pure_gbuf && d.in_rt_gbuf_tbl)
                                            ? "pure+rt"
                                            : (d.is_pure_gbuf ? "pure"
                                                              : (d.in_rt_gbuf_tbl ? "rt" : "none"));
                                    std::snprintf(
                                        line, sizeof(line),
                                        "[GbufMdiBisect] #%u/%u inst=%u eslot=%u mesh=%u bkt=%u idx=%u "
                                        "mat=%u lset=%u(st=%u src=%s ucnt=%u) skip=%s "
                                        "DOL1(s=%u va=0x%llx %ux%u fmt=%u live=%u) "
                                        "DOL2(s=%u va=0x%llx %ux%u fmt=%u live=%u)\n",
                                        d.selected_ordinal, d.total_visible, d.inst_id, d.entity_slot,
                                        d.mesh_id, d.pso_bucket, d.index_count, d.mat_id,
                                        d.live_mat_id_u8, d.static_mat_id_u8, dsrc, d.lset_ucnt, dskip,
                                        static_cast<unsigned>(d.dol1_tex.slot),
                                        static_cast<unsigned long long>(d.dol1_tex.guest_va),
                                        d.dol1_tex.width, d.dol1_tex.height, d.dol1_tex.vk_format,
                                        static_cast<unsigned>(d.dol1_tex.live),
                                        static_cast<unsigned>(d.dol2_tex.slot),
                                        static_cast<unsigned long long>(d.dol2_tex.guest_va),
                                        d.dol2_tex.width, d.dol2_tex.height, d.dol2_tex.vk_format,
                                        static_cast<unsigned>(d.dol2_tex.live));
                                    out += line;
                                }
                                out += "[GbufMdiBisectRange] Unique Materials:\n";
                                for (const auto& d : brange.draws) {
                                    bool dup = false;
                                    for (std::uint32_t m : seen_mats) {
                                        if (m == d.mat_id) {
                                            dup = true;
                                            break;
                                        }
                                    }
                                    if (dup) {
                                        continue;
                                    }
                                    seen_mats.push_back(d.mat_id);
                                    if (d.pso_bucket == 4u) {
                                        std::snprintf(line, sizeof(line),
                                                      "  mat=%u (bkt=%u aref=%.3f dth=%.3f):\n",
                                                      d.mat_id, d.pso_bucket, d.alpha_cutoff,
                                                      d.dither_scale);
                                    } else {
                                        std::snprintf(line, sizeof(line), "  mat=%u (bkt=%u):\n",
                                                      d.mat_id, d.pso_bucket);
                                    }
                                    out += line;
                                    for (int ti = 0; ti < 9; ++ti) {
                                        if (!show_tex_slot(d.pso_bucket, ti)) {
                                            continue;
                                        }
                                        const auto& t = d.mat_tex[ti];
                                        std::snprintf(
                                            line, sizeof(line),
                                            "    %-5s slot=%u va=0x%llx %ux%u fmt=%u srgb=%u rt=%u live=%u\n",
                                            kTexNames[ti], static_cast<unsigned>(t.slot),
                                            static_cast<unsigned long long>(t.guest_va), t.width,
                                            t.height, t.vk_format, static_cast<unsigned>(t.is_srgb),
                                            static_cast<unsigned>(t.is_gpu_rt),
                                            static_cast<unsigned>(t.live));
                                        out += line;
                                    }
                                }
                                return out;
                            };
                            if (ImGui::Button(BbSettings::MenuText(
                                    "Log Range to stderr##gbuf_mdi_rng",
                                    "Записать диапазон в stderr##gbuf_mdi_rng"))) {
                                const std::string report = format_mdi_bisect_range_report();
                                std::fprintf(stderr, "%s", report.c_str());
                                std::fflush(stderr);
                            }
                            ImGui::SameLine();
                            static double gbuf_mdi_rng_copied_until = 0.0;
                            if (ImGui::Button(BbSettings::MenuText("Copy Range##gbuf_mdi_rng",
                                                                   "Копировать диапазон##gbuf_mdi_rng"))) {
                                const std::string report = format_mdi_bisect_range_report();
                                ImGui::SetClipboardText(report.c_str());
                                gbuf_mdi_rng_copied_until = ImGui::GetTime() + 1.5;
                            }
                            if (ImGui::GetTime() < gbuf_mdi_rng_copied_until) {
                                ImGui::SameLine();
                                ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                                                   BbSettings::MenuText("Copied!", "Скопировано!"));
                            }
                        }
                    }
                } else if (show_skin_inspector) {
                    const auto& sinfo = skin_binfo;
                    static constexpr const char* kSkinTexNames[4] = {"Diff0", "Norm0", "Spec0", "Shin0"};
                    if (dmin >= 1 && dmin == dmax && sinfo.valid) {
                        ImGui::TextColored(
                            ImVec4(0.85f, 0.92f, 1.0f, 1.0f),
                            "SkinMDI #%u/%u: idx=%u (first=%u) mat=%u hash=0x%016llx [%s | %s | st=0x%02x] lset=%u%s",
                            sinfo.selected_ordinal, sinfo.total_visible, sinfo.index_count,
                            sinfo.first_index, sinfo.mat_id,
                            static_cast<unsigned long long>(sinfo.mat_key_hash),
                            sinfo.is_cutout ? "Cutout" : "Opaque",
                            sinfo.cull_none ? "TwoSided" : "CullBack",
                            static_cast<unsigned>(sinfo.stencil_ref), sinfo.lset,
                            sinfo.in_current_frame ? "" : " [OFFSCREEN]");
                        ImGui::TextDisabled(
                            "  Model=0x%llx mesh=%u | Paint(slot=%u alb=%u spec=%u blood=%.3f%s)",
                            static_cast<unsigned long long>(sinfo.model_ins_ptr), sinfo.mesh_idx,
                            static_cast<unsigned>(sinfo.paint_slot_idx),
                            static_cast<unsigned>(sinfo.paint_alb_slot),
                            static_cast<unsigned>(sinfo.paint_spec_slot), sinfo.blood_amount,
                            sinfo.paint_bypassed ? " BYPASSED" : "");
                        if (sinfo.is_cutout) {
                            ImGui::TextDisabled("  Cutout: aref=%.3f dth=%.3f",
                                                sinfo.alpha_cutoff, sinfo.dither_scale);
                        }
                        for (int ti = 0; ti < 4; ++ti) {
                            const auto& t = sinfo.mat_tex[ti];
                            ImGui::TextDisabled("  %-5s: slot=%-5u va=0x%012llx %ux%u fmt=%u srgb=%u rt=%u live=%u",
                                                kSkinTexNames[ti], static_cast<unsigned>(t.slot),
                                                static_cast<unsigned long long>(t.guest_va),
                                                t.width, t.height, t.vk_format,
                                                static_cast<unsigned>(t.is_srgb),
                                                static_cast<unsigned>(t.is_gpu_rt),
                                                static_cast<unsigned>(t.live));
                        }
                        auto format_skin_bisect_report = [&]() {
                            std::string out = build_bisect_context_header();
                            out.reserve(out.size() + 1024u);
                            char line[640];
                            std::snprintf(
                                line, sizeof(line),
                                "[SkinGbufBisect] #%u/%u model=0x%llx mesh=%u idx=%u first=%u "
                                "mat=%u%s hash=0x%016llx %s %s st=0x%02x lset=%u "
                                "paint(slot=%u alb=%u spec=%u blood=%.3f bypassed=%u)%s\n",
                                sinfo.selected_ordinal, sinfo.total_visible,
                                static_cast<unsigned long long>(sinfo.model_ins_ptr),
                                sinfo.mesh_idx, sinfo.index_count, sinfo.first_index, sinfo.mat_id,
                                sinfo.mat_dirty_pending ? "(DIRTY)" : "",
                                static_cast<unsigned long long>(sinfo.mat_key_hash),
                                sinfo.is_cutout ? "Cutout" : "Opaque",
                                sinfo.cull_none ? "TwoSided" : "CullBack",
                                static_cast<unsigned>(sinfo.stencil_ref), sinfo.lset,
                                static_cast<unsigned>(sinfo.paint_slot_idx),
                                static_cast<unsigned>(sinfo.paint_alb_slot),
                                static_cast<unsigned>(sinfo.paint_spec_slot), sinfo.blood_amount,
                                static_cast<unsigned>(sinfo.paint_bypassed),
                                sinfo.in_current_frame ? "" : " OFFSCREEN");
                            out += line;
                            if (sinfo.is_cutout) {
                                std::snprintf(line, sizeof(line),
                                              "  [SkinGbufBisect] Cutout aref=%.3f dth=%.3f\n",
                                              sinfo.alpha_cutoff, sinfo.dither_scale);
                                out += line;
                            }
                            for (int ti = 0; ti < 4; ++ti) {
                                const auto& t = sinfo.mat_tex[ti];
                                const char* leg_str = (t.view_match == 1u)   ? "EQ"
                                                      : (t.view_match == 0u) ? "MISMATCH"
                                                                             : "na";
                                std::snprintf(
                                    line, sizeof(line),
                                    "  [SkinGbufBisect] %-5s slot=%u va=0x%llx %ux%u fmt=%u srgb=%u rt=%u live=%u lk=%u(d=%u) tc_n=%u leg=%s%s",
                                    kSkinTexNames[ti], static_cast<unsigned>(t.slot),
                                    static_cast<unsigned long long>(t.guest_va), t.width, t.height,
                                    t.vk_format, static_cast<unsigned>(t.is_srgb),
                                    static_cast<unsigned>(t.is_gpu_rt),
                                    static_cast<unsigned>(t.live),
                                    static_cast<unsigned>(t.lookup_slot),
                                    static_cast<unsigned>(t.lookup_depth),
                                    static_cast<unsigned>(t.cache_overlaps), leg_str,
                                    (ti < 3 || sinfo.has_shade) ? "\n" : "");
                                out += line;
                            }
                            if (sinfo.has_shade) {
                                std::snprintf(
                                    line, sizeof(line),
                                    "  [SkinGbufBisect] Shade alb=(%.3f,%.3f,%.3f) spec=(%.3f,%.3f,%.3f) "
                                    "gloss=%.4f gspec=%.4f apass=%.2f rt1z=%.4f ia=%.3f lset=%u "
                                    "mip_bias=%.2f smp=%u uvD=(%.2f,%.2f) uvN=(%.2f,%.2f) | eye=(%.3f,%.3f,%.3f)\n",
                                    sinfo.alb[0], sinfo.alb[1], sinfo.alb[2], sinfo.spec[0],
                                    sinfo.spec[1], sinfo.spec[2], sinfo.gloss_scale,
                                    sinfo.global_spec_scale, sinfo.alpha_pass, sinfo.rt1_z,
                                    sinfo.inst_alpha, sinfo.lset, sinfo.mip_bias,
                                    static_cast<unsigned>(sinfo.samp_slot), sinfo.uv_diff0[0],
                                    sinfo.uv_diff0[1], sinfo.uv_norm0[0], sinfo.uv_norm0[1],
                                    sinfo.eye_xyz[0], sinfo.eye_xyz[1], sinfo.eye_xyz[2]);
                                out += line;
                                std::snprintf(
                                    line, sizeof(line),
                                    "  [SkinGbufBisect] EnvSH env_w=(%.3f,%.3f,%.3f,%.3f) "
                                    "env0(sl=%u dim=%u va=0x%llx iv=0x%llx) env1(sl=%u dim=%u va=0x%llx iv=0x%llx)\n",
                                    sinfo.env_w[0], sinfo.env_w[1], sinfo.env_w[2], sinfo.env_w[3],
                                    static_cast<unsigned>(sinfo.env0_slot),
                                    static_cast<unsigned>(sinfo.env0_dim),
                                    static_cast<unsigned long long>(sinfo.env0_va),
                                    static_cast<unsigned long long>(sinfo.env0_view_handle),
                                    static_cast<unsigned>(sinfo.env1_slot),
                                    static_cast<unsigned>(sinfo.env1_dim),
                                    static_cast<unsigned long long>(sinfo.env1_va),
                                    static_cast<unsigned long long>(sinfo.env1_view_handle));
                                out += line;
                                std::snprintf(
                                    line, sizeof(line),
                                    "  [SkinGbufBisect] SH    shR=(%.3f,%.3f,%.3f,%.3f) "
                                    "shG=(%.3f,%.3f,%.3f,%.3f) shB=(%.3f,%.3f,%.3f,%.3f)",
                                    sinfo.sh_r[0], sinfo.sh_r[1], sinfo.sh_r[2], sinfo.sh_r[3],
                                    sinfo.sh_g[0], sinfo.sh_g[1], sinfo.sh_g[2], sinfo.sh_g[3],
                                    sinfo.sh_b[0], sinfo.sh_b[1], sinfo.sh_b[2], sinfo.sh_b[3]);
                                out += line;
                            }
                            return out;
                        };
                        if (ImGui::Button(BbSettings::MenuText("Log to stderr##skin_mdi",
                                                               "Записать в stderr##skin_mdi"))) {
                            const std::string report = format_skin_bisect_report();
                            std::fprintf(stderr, "%s\n", report.c_str());
                            std::fflush(stderr);
                        }
                        ImGui::SameLine();
                        static double skin_mdi_copied_until = 0.0;
                        if (ImGui::Button(BbSettings::MenuText("Copy Selected##skin_mdi",
                                                               "Копировать выбранный##skin_mdi"))) {
                            const std::string report = format_skin_bisect_report();
                            ImGui::SetClipboardText(report.c_str());
                            skin_mdi_copied_until = ImGui::GetTime() + 1.5;
                        }
                        if (ImGui::GetTime() < skin_mdi_copied_until) {
                            ImGui::SameLine();
                            ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                                               BbSettings::MenuText("Copied!", "Скопировано!"));
                        }
                        ImGui::SameLine();
                        ImGui::BeginDisabled(pair_busy);
                        if (ImGui::Button(BbSettings::MenuText(
                                "Copy Pair (MDI + Legacy + Shadow + RT)##skin_mdi_pair",
                                "Копировать пару (MDI + Legacy + Shadow + RT)##skin_mdi_pair"))) {
                            Vulkan::BbDrawBisect::StartPairCapture(
                                Vulkan::BbDrawBisect::PairTargetKind::SkinnedGbufMdi,
                                sinfo.index_count, 0u, 0u, sinfo.mat_tex[0].guest_va,
                                format_skin_bisect_report());
                        }
                        ImGui::EndDisabled();
                        render_pair_status_badge();
                    } else if (dmin >= 1 && dmax > dmin) {
                        const auto srange =
                            Vulkan::VkGpuSkinningPass::SnapshotSkinGbufBisectRangeGlobal();
                        if (!srange.draws.empty()) {
                            const unsigned span_cnt = static_cast<unsigned>((dmax - dmin) + 1);
                            if (srange.truncated) {
                                ImGui::TextDisabled(
                                    "Skinned MDI Range #%u..#%u (%u draws, showing first %zu / cap %u)",
                                    srange.range_min, srange.range_max, span_cnt, srange.draws.size(),
                                    static_cast<unsigned>(Vulkan::kMaxSkinGbufBisectRangeDraws));
                            } else {
                                ImGui::TextDisabled("Skinned MDI Range #%u..#%u (%zu draws)",
                                                    srange.range_min, srange.range_max,
                                                    srange.draws.size());
                            }
                            auto format_skin_range_report = [&]() {
                                std::string out = build_bisect_context_header();
                                out.reserve(out.size() + srange.draws.size() * 320u + 768u);
                                char line[512];
                                std::snprintf(
                                    line, sizeof(line),
                                    "[SkinGbufBisectRange] #%u..#%u (captured=%zu/%u total_vis=%u%s)\n",
                                    srange.range_min, srange.range_max, srange.draws.size(), span_cnt,
                                    srange.total_visible,
                                    srange.truncated ? " TRUNCATED_TO_32" : "");
                                out += line;
                                std::vector<std::uint64_t> seen_hashes;
                                seen_hashes.reserve(srange.draws.size());
                                for (const auto& d : srange.draws) {
                                    std::snprintf(
                                        line, sizeof(line),
                                        "[SkinGbufBisect] #%u/%u model=0x%llx mesh=%u idx=%u first=%u "
                                        "mat=%u hash=0x%016llx %s %s st=0x%02x lset=%u "
                                        "paint(slot=%u alb=%u spec=%u blood=%.3f bypassed=%u)%s\n",
                                        d.selected_ordinal, d.total_visible,
                                        static_cast<unsigned long long>(d.model_ins_ptr),
                                        d.mesh_idx, d.index_count, d.first_index, d.mat_id,
                                        static_cast<unsigned long long>(d.mat_key_hash),
                                        d.is_cutout ? "Cutout" : "Opaque",
                                        d.cull_none ? "TwoSided" : "CullBack",
                                        static_cast<unsigned>(d.stencil_ref), d.lset,
                                        static_cast<unsigned>(d.paint_slot_idx),
                                        static_cast<unsigned>(d.paint_alb_slot),
                                        static_cast<unsigned>(d.paint_spec_slot), d.blood_amount,
                                        static_cast<unsigned>(d.paint_bypassed),
                                        d.in_current_frame ? "" : " OFFSCREEN");
                                    out += line;
                                }
                                out += "[SkinGbufBisectRange] Unique Materials:\n";
                                for (const auto& d : srange.draws) {
                                    bool dup = false;
                                    for (std::uint64_t h : seen_hashes) {
                                        if (h == d.mat_key_hash) {
                                            dup = true;
                                            break;
                                        }
                                    }
                                    if (dup) {
                                        continue;
                                    }
                                    seen_hashes.push_back(d.mat_key_hash);
                                    if (d.is_cutout) {
                                        std::snprintf(
                                            line, sizeof(line),
                                            "  mat=%u hash=0x%016llx (Cutout aref=%.3f dth=%.3f):\n",
                                            d.mat_id,
                                            static_cast<unsigned long long>(d.mat_key_hash),
                                            d.alpha_cutoff, d.dither_scale);
                                    } else {
                                        std::snprintf(
                                            line, sizeof(line),
                                            "  mat=%u hash=0x%016llx (Opaque):\n", d.mat_id,
                                            static_cast<unsigned long long>(d.mat_key_hash));
                                    }
                                    out += line;
                                    for (int ti = 0; ti < 4; ++ti) {
                                        const auto& t = d.mat_tex[ti];
                                        std::snprintf(
                                            line, sizeof(line),
                                            "    %-5s slot=%u va=0x%llx %ux%u fmt=%u srgb=%u rt=%u live=%u\n",
                                            kSkinTexNames[ti], static_cast<unsigned>(t.slot),
                                            static_cast<unsigned long long>(t.guest_va), t.width,
                                            t.height, t.vk_format, static_cast<unsigned>(t.is_srgb),
                                            static_cast<unsigned>(t.is_gpu_rt),
                                            static_cast<unsigned>(t.live));
                                        out += line;
                                    }
                                }
                                return out;
                            };
                            if (ImGui::Button(BbSettings::MenuText(
                                    "Log Range to stderr##skin_mdi_rng",
                                    "Записать диапазон в stderr##skin_mdi_rng"))) {
                                const std::string report = format_skin_range_report();
                                std::fprintf(stderr, "%s", report.c_str());
                                std::fflush(stderr);
                            }
                            ImGui::SameLine();
                            static double skin_mdi_rng_copied_until = 0.0;
                            if (ImGui::Button(BbSettings::MenuText("Copy Range##skin_mdi_rng",
                                                                   "Копировать диапазон##skin_mdi_rng"))) {
                                const std::string report = format_skin_range_report();
                                ImGui::SetClipboardText(report.c_str());
                                skin_mdi_rng_copied_until = ImGui::GetTime() + 1.5;
                            }
                            if (ImGui::GetTime() < skin_mdi_rng_copied_until) {
                                ImGui::SameLine();
                                ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                                                   BbSettings::MenuText("Copied!", "Скопировано!"));
                            }
                        }
                    }
                } else if (show_legacy_inspector) {
                    const u32 sel_idx = s.dbg_sel_idx_cnt.load(std::memory_order_relaxed);
                    if (dmin >= 1 && dmin == dmax && sel_idx > 0u) {
                        static constexpr const char* kCullNames[4] = {"None", "Front", "Back", "Front+Back"};
                        static constexpr const char* kEqNames[3] = {"MISMATCH", "EQ", "NA"};
                        static constexpr const char* kCmpNames[8] = {
                            "Never", "Less", "Eq", "LEq", "Greater", "NEq", "GEq", "Always"};
                        const u64 sel_vs = s.dbg_sel_vs.load(std::memory_order_relaxed);
                        const u64 sel_ps = s.dbg_sel_ps.load(std::memory_order_relaxed);
                        const u32 sel_inst = s.dbg_sel_inst_cnt.load(std::memory_order_relaxed);
                        const u16 sel_w = s.dbg_sel_w.load(std::memory_order_relaxed);
                        const u16 sel_h = s.dbg_sel_h.load(std::memory_order_relaxed);
                        const u8 sel_mrt = s.dbg_sel_mrt.load(std::memory_order_relaxed);
                        const u8 sel_cull = s.dbg_sel_cull.load(std::memory_order_relaxed);
                        const u16 csm_h = s.dbg_sel_csm_hits.load(std::memory_order_relaxed);
                        const u16 loc_h = s.dbg_sel_local_hits.load(std::memory_order_relaxed);
                        const u16 loc_r = s.dbg_sel_local_max_res.load(std::memory_order_relaxed);
                        const u8 csm_c = s.dbg_sel_csm_cull.load(std::memory_order_relaxed);
                        const u8 loc_c = s.dbg_sel_local_cull.load(std::memory_order_relaxed);
                        const auto ldet = Vulkan::BbDrawBisect::SnapshotLegacyDrawDetail();
                        const bool has_det = ldet.valid && ldet.idx_cnt == sel_idx &&
                                             ldet.vs == sel_vs && ldet.ps == sel_ps;
                        const bool is_sel_shadow =
                            (filt == BbUnifiedBisect::kFilterShadowPasses) ||
                            (has_det && ldet.has_depth &&
                             ((ldet.mrt <= 1u && ldet.w == ldet.h &&
                               (ldet.w == 64u || ldet.w == 128u || ldet.w == 256u ||
                                ldet.w == 512u || ldet.w >= 1024u)) ||
                              (ldet.mrt == 0u && ldet.w >= 2048u && ldet.h >= 512u)));
                        ImGui::TextColored(
                            ImVec4(0.85f, 0.92f, 1.0f, 1.0f),
                            "%s #%d/%d: idx=%u (inst=%u) | %ux%u [%u MRT%s] | cull=%s",
                            is_sel_shadow ? "Shadow" : "Draw", leg_insp_ord, leg_insp_tot, sel_idx,
                            sel_inst, unsigned(sel_w), unsigned(sel_h), unsigned(sel_mrt),
                            (has_det && ldet.proxy_active) ? " proxy" : "",
                            kCullNames[sel_cull & 3u]);
                        if (has_det && (ldet.hs != 0u || ldet.ds != 0u || ldet.gs != 0u)) {
                            ImGui::TextColored(
                                ImVec4(1.0f, 0.80f, 0.40f, 1.0f),
                                "VS=%016llx PS=%016llx HS=%016llx DS=%016llx GS=%016llx",
                                static_cast<unsigned long long>(sel_vs),
                                static_cast<unsigned long long>(sel_ps),
                                static_cast<unsigned long long>(ldet.hs),
                                static_cast<unsigned long long>(ldet.ds),
                                static_cast<unsigned long long>(ldet.gs));
                        } else {
                            ImGui::TextDisabled("VS=%016llx  PS=%016llx",
                                                static_cast<unsigned long long>(sel_vs),
                                                static_cast<unsigned long long>(sel_ps));
                        }
                        if (has_det) {
                            ImGui::TextDisabled(
                                "State: depth(en=%u wr=%u %s) st(en=%u ref=0x%02x wm=0x%02x cm=0x%02x) "
                                "blend0=%u prim=%u",
                                ldet.depth_test ? 1u : 0u, ldet.depth_write ? 1u : 0u,
                                kCmpNames[ldet.depth_cmp & 7u], ldet.stencil_test ? 1u : 0u,
                                unsigned(ldet.stencil_ref), unsigned(ldet.stencil_wmask),
                                unsigned(ldet.stencil_cmask), ldet.blend0_enable ? 1u : 0u,
                                unsigned(ldet.prim_type));
                            if (ldet.vb_count > 0u || ldet.is_indexed) {
                                ImGui::TextDisabled(
                                    "Geo  : ib=0x%llx(%s voff=%u) VB0=0x%llx(str=%u)%s",
                                    static_cast<unsigned long long>(ldet.ib_va),
                                    ldet.is_indexed ? (ldet.ib_u32 ? "u32" : "u16") : "non-idx",
                                    ldet.vertex_offset,
                                    static_cast<unsigned long long>(ldet.vb_va[0]),
                                    ldet.vb_stride[0],
                                    (ldet.vb_count > 1u) ? " (+more VBs in Copy)" : "");
                            }
                            for (u32 ti = 0u; ti < ldet.tex_count; ++ti) {
                                const auto& t = ldet.tex[ti];
                                const bool bad = (t.bl_view_match == 0u);
                                ImGui::TextColored(
                                    bad ? ImVec4(1.0f, 0.45f, 0.35f, 1.0f)
                                        : ImVec4(0.62f, 0.66f, 0.72f, 1.0f),
                                    "  t#%-2u: va=0x%012llx %ux%u df=%u nf=%u srgb=%u m=%u | "
                                    "bl=%u(d=%u live=%u rt=%u) tc_n=%u eq=%s",
                                    unsigned(t.slot_idx),
                                    static_cast<unsigned long long>(t.guest_va), t.width, t.height,
                                    unsigned(t.data_fmt), unsigned(t.num_fmt),
                                    unsigned(t.is_srgb), unsigned(t.mip_count),
                                    unsigned(t.bl_slot), unsigned(t.bl_depth),
                                    unsigned(t.bl_live), unsigned(t.bl_rt),
                                    unsigned(t.tc_overlaps),
                                    kEqNames[t.bl_view_match < 3u ? t.bl_view_match : 2u]);
                            }
                        }
                        ImGui::TextColored(
                            (csm_h > 0u || loc_h > 0u) ? ImVec4(0.45f, 0.95f, 0.55f, 1.0f)
                                                       : ImVec4(1.0f, 0.55f, 0.35f, 1.0f),
                            "Shadow check (same idx=%u): CSM=%u (%s) | LocalShadow=%u (max %upx, %s)",
                            sel_idx, unsigned(csm_h), (csm_c < 4u) ? kCullNames[csm_c] : "-",
                            unsigned(loc_h), unsigned(loc_r), (loc_c < 4u) ? kCullNames[loc_c] : "-");
                        auto format_legacy_bisect_report = [&]() {
                            std::string out = build_bisect_context_header();
                            if (has_det) {
                                out += Vulkan::BbDrawBisect::FormatLegacyDrawReport(
                                    ldet, leg_insp_ord, csm_h, csm_c, loc_h, loc_r, loc_c, nullptr,
                                    is_sel_shadow ? "LegacyShadowBisect" : "LegacyDrawBisect");
                            } else {
                                Vulkan::BbDrawBisect::LegacyDrawDetail fallback{};
                                fallback.idx_cnt = sel_idx;
                                fallback.inst_cnt = sel_inst;
                                fallback.w = sel_w;
                                fallback.h = sel_h;
                                fallback.mrt = sel_mrt;
                                fallback.cull = sel_cull;
                                fallback.vs = sel_vs;
                                fallback.ps = sel_ps;
                                out += Vulkan::BbDrawBisect::FormatLegacyDrawReport(
                                    fallback, leg_insp_ord, csm_h, csm_c, loc_h, loc_r, loc_c,
                                    nullptr,
                                    is_sel_shadow ? "LegacyShadowBisect" : "LegacyDrawBisect");
                            }
                            return out;
                        };
                        if (ImGui::Button(BbSettings::MenuText("Log to stderr##legacy_bisect",
                                                               "Записать в stderr##legacy_bisect"))) {
                            const std::string report = format_legacy_bisect_report();
                            std::fprintf(stderr, "%s\n", report.c_str());
                            std::fflush(stderr);
                        }
                        ImGui::SameLine();
                        static double copied_until = 0.0;
                        if (ImGui::Button(BbSettings::MenuText("Copy Selected##legacy_bisect",
                                                               "Копировать выбранный##legacy_bisect"))) {
                            const std::string report = format_legacy_bisect_report();
                            ImGui::SetClipboardText(report.c_str());
                            copied_until = ImGui::GetTime() + 1.5;
                        }
                        if (ImGui::GetTime() < copied_until) {
                            ImGui::SameLine();
                            ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                                               BbSettings::MenuText("Copied!", "Скопировано!"));
                        }
                        ImGui::SameLine();
                        ImGui::BeginDisabled(pair_busy);
                        const char* pair_lbl =
                            is_sel_shadow
                                ? BbSettings::MenuText(
                                      "Copy Pair (Shadow + G-Buffer)##legacy_pair",
                                      "Копировать пару (Shadow + G-Buffer)##legacy_pair")
                                : BbSettings::MenuText(
                                      "Copy Pair (Legacy + Shadow)##legacy_pair",
                                      "Копировать пару (Legacy + Shadow)##legacy_pair");
                        if (ImGui::Button(pair_lbl)) {
                            const u64 vb0 = (has_det && ldet.vb_count > 0u) ? ldet.vb_va[0] : 0u;
                            const u64 ib0 = (has_det && ldet.is_indexed) ? ldet.ib_va : 0u;
                            const u64 tx0 = (has_det && ldet.tex_count > 0u) ? ldet.tex[0].guest_va : 0u;
                            Vulkan::BbDrawBisect::StartPairCapture(
                                is_sel_shadow ? Vulkan::BbDrawBisect::PairTargetKind::ShadowPass
                                              : Vulkan::BbDrawBisect::PairTargetKind::LegacyGbuf,
                                sel_idx, vb0, ib0, tx0, format_legacy_bisect_report());
                        }
                        ImGui::EndDisabled();
                        render_pair_status_badge();
                        bool hide_sel = Vulkan::BbDrawBisect::g_hide_selected.load(std::memory_order_relaxed);
                        if (ImGui::Checkbox(BbSettings::MenuText("Hide Selected", "Скрывать меш"), &hide_sel)) {
                            Vulkan::BbDrawBisect::g_hide_selected.store(hide_sel, std::memory_order_relaxed);
                        }
                        ImGui::SameLine();
                        bool two_sided =
                            Vulkan::BbDrawBisect::g_force_twosided_shadow.load(std::memory_order_relaxed);
                        if (ImGui::Checkbox(BbSettings::MenuText("Force Two-Sided Shadow",
                                                                 "Принуд. двусторонняя тень"),
                                            &two_sided)) {
                            Vulkan::BbDrawBisect::g_force_twosided_shadow.store(
                                two_sided, std::memory_order_relaxed);
                        }
                    } else if (dmin >= 1 && dmax > dmin) {
                        const auto lrange = Vulkan::BbDrawBisect::SnapshotLegacyRangeGlobal();
                        if (!lrange.draws.empty()) {
                            static constexpr const char* kCullNames[4] = {
                                "None", "Front", "Back", "Front+Back"};
                            const unsigned span_cnt = static_cast<unsigned>((dmax - dmin) + 1);
                            if (lrange.truncated) {
                                ImGui::TextDisabled(
                                    "Legacy Range #%u..#%u (%u draws, showing first %zu / cap %u)",
                                    lrange.range_min, lrange.range_max, span_cnt,
                                    lrange.draws.size(),
                                    static_cast<unsigned>(
                                        Vulkan::BbDrawBisect::kMaxLegacyBisectRangeDraws));
                            } else {
                                ImGui::TextDisabled("Legacy Range #%u..#%u (%zu draws)",
                                                    lrange.range_min, lrange.range_max,
                                                    lrange.draws.size());
                            }
                            auto format_legacy_range_report = [&]() {
                                std::string out = build_bisect_context_header();
                                out.reserve(out.size() + lrange.draws.size() * 128u + 256u);
                                char line[256];
                                std::snprintf(
                                    line, sizeof(line),
                                    "[LegacyDrawBisectRange] #%u..#%u (captured=%zu/%u total=%u%s)\n",
                                    lrange.range_min, lrange.range_max, lrange.draws.size(),
                                    span_cnt, lrange.total_visible,
                                    lrange.truncated ? " TRUNCATED_TO_64" : "");
                                out += line;
                                for (const auto& d : lrange.draws) {
                                    std::snprintf(
                                        line, sizeof(line),
                                        "  #%u idx=%u inst=%u | %ux%u [%u MRT] cull=%s | VS=%016llx PS=%016llx\n",
                                        d.ordinal, d.idx_cnt, d.inst_cnt, unsigned(d.w),
                                        unsigned(d.h), unsigned(d.mrt), kCullNames[d.cull & 3u],
                                        static_cast<unsigned long long>(d.vs),
                                        static_cast<unsigned long long>(d.ps));
                                    out += line;
                                }
                                return out;
                            };
                            if (ImGui::Button(BbSettings::MenuText(
                                    "Log Range to stderr##legacy_rng",
                                    "Записать диапазон в stderr##legacy_rng"))) {
                                const std::string report = format_legacy_range_report();
                                std::fprintf(stderr, "%s", report.c_str());
                                std::fflush(stderr);
                            }
                            ImGui::SameLine();
                            static double legacy_rng_copied_until = 0.0;
                            if (ImGui::Button(BbSettings::MenuText("Copy Range##legacy_rng",
                                                                   "Копировать диапазон##legacy_rng"))) {
                                const std::string report = format_legacy_range_report();
                                ImGui::SetClipboardText(report.c_str());
                                legacy_rng_copied_until = ImGui::GetTime() + 1.5;
                            }
                            if (ImGui::GetTime() < legacy_rng_copied_until) {
                                ImGui::SameLine();
                                ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                                                   BbSettings::MenuText("Copied!", "Скопировано!"));
                            }
                        }
                    }
                }
            }
        }
        ImGui::Spacing();
        ImGui::SeparatorText(BbSettings::MenuText("Shader / PostFX / Engine Bisectors (Dev)",
                                                  "Бисекция PostFX / Шейдеров / Модулей (Dev)"));
        {
            render_full_reset_button("eng_hdr");
            // (1) NativePostFX Live Sub-Pass Bisector (instant, 0 restarts, 0 crashes)
            const u32 npfx_mask_now = s.dbg_npfx_disable_mask.load(std::memory_order_relaxed);
            const int npfx_mcap_now = s.dbg_npfx_bloom_mip_cap.load(std::memory_order_relaxed);
            const int npfx_async_now = s.dbg_npfx_async_bloom.load(std::memory_order_relaxed);
            const int npfx_res_now = s.dbg_npfx_bloom_res.load(std::memory_order_relaxed);
            const bool npfx_any =
                (npfx_mask_now != 0u || npfx_mcap_now != 0 || npfx_async_now != 0 || npfx_res_now != 0);
            if (npfx_any) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.85f, 0.35f, 1.0f));
            }
            const bool open_npfx = ImGui::TreeNode(
                "npfx_bisect_node", "%s%s",
                BbSettings::MenuText("NativePostFX Sub-Pass Bisector (Live, 0 restarts)",
                                     "Бисекция подпроходов NativePostFX (Живая, без перезапуска)"),
                npfx_any ? " [ACTIVE]" : "");
            if (npfx_any) {
                ImGui::PopStyleColor();
            }
            if (open_npfx) {
                u32 mask = npfx_mask_now;
                if (ImGui::BeginTable("npfx_bisect_tbl", 2, ImGuiTableFlags_SizingStretchSame)) {
                    auto bit_cb = [&](const char* en, const char* ru, u32 bit) {
                        ImGui::TableNextColumn();
                        bool v = ((mask >> bit) & 1u) != 0u;
                        if (ImGui::Checkbox(BbSettings::MenuText(en, ru), &v)) {
                            if (v) mask |= (1u << bit);
                            else mask &= ~(1u << bit);
                            s.dbg_npfx_disable_mask.store(mask, std::memory_order_relaxed);
                        }
                    };
                    bit_cb("Skip Bloom", "Выкл Bloom", 0u);
                    bit_cb("Skip DoF", "Выкл DoF", 1u);
                    bit_cb("Skip Motion Blur", "Выкл Motion Blur", 2u);
                    bit_cb("Skip Auto-Exposure", "Выкл Auto-Exposure", 3u);
                    bit_cb("Skip 3D LUT", "Выкл 3D LUT", 4u);
                    bit_cb("Skip 3-in-1 Fusion", "Выкл 3-в-1 Fusion", 5u);
                    bit_cb("Skip Vignette", "Выкл Vignette", 6u);
                    bit_cb("Skip Chromatic Aberr.", "Выкл Хром. аберр.", 7u);
                    bit_cb("Skip True Black", "Выкл True Black", 8u);
                    bit_cb("Skip Fire Heat Haze", "Выкл Марево огня", 9u);
                    bit_cb("Sync Bloom: Raw HDR", "Sync Bloom: Raw HDR", 10u);
                    bit_cb("Disable Bloom LDS", "Выкл Bloom LDS", 11u);
                    ImGui::EndTable();
                }

                const float ctrl_w = std::min(300.0f, ImGui::GetContentRegionAvail().x * 0.52f);
                int mcap = std::clamp(npfx_mcap_now, 0, 8);
                ImGui::SetNextItemWidth(ctrl_w);
                if (ImGui::SliderInt(BbSettings::MenuText("Bloom Mip Cap (0=Auto, 2..8)",
                                                          "Лимит мипов Bloom (0=Авто, 2..8)"),
                                     &mcap, 0, 8)) {
                    if (mcap == 1) mcap = (npfx_mcap_now == 0) ? 2 : 0;
                    s.dbg_npfx_bloom_mip_cap.store(mcap, std::memory_order_relaxed);
                }
                const char* async_labels[] = {
                    BbSettings::MenuText("Auto (Win=Sync, Linux=Async)", "Авто (Win=Sync, Linux=Async)"),
                    BbSettings::MenuText("Force Sync (Graphics Queue)", "Принудительно Sync (Graphics)"),
                    BbSettings::MenuText("Force Async Compute", "Принудительно Async Compute"),
                };
                int aov = std::clamp(npfx_async_now, 0, 2);
                ImGui::SetNextItemWidth(ctrl_w);
                if (ImGui::Combo(BbSettings::MenuText("Bloom Queue Mode", "Очередь Bloom"),
                                 &aov, async_labels, 3)) {
                    s.dbg_npfx_async_bloom.store(aov, std::memory_order_relaxed);
                }
                const char* res_labels[] = {
                    BbSettings::MenuText("Auto (Half-Res)", "Авто (Half-Res)"),
                    BbSettings::MenuText("Force Quarter-Res (1/4)", "Принудительно Quarter-Res (1/4)"),
                    BbSettings::MenuText("Force Half-Res (1/2)", "Принудительно Half-Res (1/2)"),
                };
                int rov = std::clamp(npfx_res_now, 0, 2);
                ImGui::SetNextItemWidth(ctrl_w);
                if (ImGui::Combo(BbSettings::MenuText("Bloom Pyramid Res", "Разрешение Bloom"),
                                 &rov, res_labels, 3)) {
                    s.dbg_npfx_bloom_res.store(rov, std::memory_order_relaxed);
                }
                if (ImGui::Button(BbSettings::MenuText("Reset PostFX Bisect", "Сбросить PostFX"))) {
                    s.dbg_npfx_disable_mask.store(0u, std::memory_order_relaxed);
                    s.dbg_npfx_bloom_mip_cap.store(0, std::memory_order_relaxed);
                    s.dbg_npfx_async_bloom.store(0, std::memory_order_relaxed);
                    s.dbg_npfx_bloom_res.store(0, std::memory_order_relaxed);
                }
                ImGui::SameLine();
                static double npfx_copied_until = 0.0;
                if (ImGui::Button(BbSettings::MenuText("Copy##npfx", "Копировать##npfx"))) {
                    char clip[256];
                    std::snprintf(clip, sizeof(clip),
                                  "NativePostFX Bisect: disable_mask=0x%03x mip_cap=%d async=%d res=%d",
                                  mask, mcap, aov, rov);
                    ImGui::SetClipboardText(clip);
                    npfx_copied_until = ImGui::GetTime() + 1.5;
                }
                if (ImGui::GetTime() < npfx_copied_until) {
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                                       BbSettings::MenuText("Copied!", "Скопировано!"));
                }
                ImGui::TreePop();
            }

            // (2) Native Shaders Live Bisector (1..N, instant GPU-idle flush, 0 restarts)
            bool ns_live_en = true;
            u32 ns_live_min0 = 0xFFFFFFFFu, ns_live_max0 = 0xFFFFFFFFu;
            Shader::Backend::SPIRV::GetLiveNativeShaderBisect(ns_live_en, ns_live_min0, ns_live_max0);
            const u32 ns_pin_cnt = Shader::Backend::SPIRV::GetPinnedSkipCount();
            const int ns_total = static_cast<int>(Shader::Backend::SPIRV::NativeShaderRegistryCount());
            const bool ns_any = (!ns_live_en || ns_live_min0 != 0xFFFFFFFFu || ns_pin_cnt > 0u);
            if (ns_any) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.85f, 0.35f, 1.0f));
            }
            const bool open_ns = ImGui::TreeNode(
                "native_shader_bisect_node", "%s (%d)%s",
                BbSettings::MenuText("Native Shaders Bisector (Live, 0 restarts)",
                                     "Бисекция нативных шейдеров (Живая, без перезапуска)"),
                ns_total, ns_any ? " [ACTIVE]" : "");
            if (ns_any) {
                ImGui::PopStyleColor();
            }
            if (open_ns) {
                static bool ns_draft_inited = false;
                static u32 ns_last_reset_gen = 0u;
                static int ns_dmin = 0;
                static int ns_dmax = 0;
                const int live_min1 = (ns_live_min0 == 0xFFFFFFFFu) ? 0 : int(ns_live_min0) + 1;
                const int live_max1 = (ns_live_max0 == 0xFFFFFFFFu) ? 0 : int(ns_live_max0) + 1;
                if (!ns_draft_inited || ns_last_reset_gen != g_dev_bisect_reset_gen) {
                    ns_dmin = live_min1;
                    ns_dmax = live_max1;
                    ns_draft_inited = true;
                    ns_last_reset_gen = g_dev_bisect_reset_gen;
                }
                auto apply_ns = [&](bool en, int mn1, int mx1) {
                    if (mn1 <= 0 || mx1 <= 0 || ns_total <= 0) {
                        Shader::Backend::SPIRV::SetLiveNativeShaderBisect(en, 0xFFFFFFFFu, 0xFFFFFFFFu);
                        ns_dmin = 0;
                        ns_dmax = 0;
                    } else {
                        mn1 = std::clamp(mn1, 1, ns_total);
                        mx1 = std::clamp(mx1, mn1, ns_total);
                        Shader::Backend::SPIRV::SetLiveNativeShaderBisect(en, u32(mn1 - 1), u32(mx1 - 1));
                        ns_dmin = mn1;
                        ns_dmax = mx1;
                    }
                };
                bool en_cb = ns_live_en;
                if (ImGui::Checkbox(BbSettings::MenuText(
                                        "Enable Native GLSL Shaders (OFF = 100% PS4 GCN->SPIR-V)",
                                        "Вкл нативные GLSL шейдеры (ВЫКЛ = 100% PS4 SPIR-V)"),
                                    &en_cb)) {
                    apply_ns(en_cb, ns_dmin, ns_dmax);
                }
                ImGui::TextDisabled(
                    BbSettings::MenuText("Total: %d | Live Skip: %d..%d | Pins: %u (release slider to apply)",
                                         "Всего: %d | Активный пропуск: %d..%d | Пины: %u (отпусти ползунок)"),
                    ns_total, live_min1, live_max1, ns_pin_cnt);
                const int hi = std::max(ns_total, 1);
                ImGui::SetNextItemWidth(300.0f);
                if (ImGui::SliderInt(BbSettings::MenuText("Skip Shader Min##ns", "Пропуск От##ns"),
                                     &ns_dmin, 0, hi)) {
                    if (ns_dmin == 0) ns_dmax = 0;
                    else if (ns_dmax < ns_dmin) ns_dmax = ns_dmin;
                }
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    apply_ns(ns_live_en, ns_dmin, ns_dmax);
                }
                ImGui::SetNextItemWidth(300.0f);
                if (ImGui::SliderInt(BbSettings::MenuText("Skip Shader Max##ns", "Пропуск До##ns"),
                                     &ns_dmax, 0, hi)) {
                    if (ns_dmax == 0) ns_dmin = 0;
                    else if (ns_dmin == 0) ns_dmin = 1;
                    else if (ns_dmin > ns_dmax) ns_dmin = ns_dmax;
                }
                if (ImGui::IsItemDeactivatedAfterEdit()) {
                    apply_ns(ns_live_en, ns_dmin, ns_dmax);
                }
                // Row 1: Range & stepping buttons
                if (ImGui::Button("All (1..N)##ns") && ns_total > 0) apply_ns(ns_live_en, 1, ns_total);
                ImGui::SameLine();
                if (ImGui::Button("1st Half##ns") && ns_dmin >= 1 && ns_dmax > ns_dmin)
                    apply_ns(ns_live_en, ns_dmin, ns_dmin + (ns_dmax - ns_dmin) / 2);
                ImGui::SameLine();
                if (ImGui::Button("2nd Half##ns") && ns_dmin >= 1 && ns_dmax > ns_dmin)
                    apply_ns(ns_live_en, ns_dmin + (ns_dmax - ns_dmin) / 2 + 1, ns_dmax);
                ImGui::SameLine();
                if (ImGui::Button("-10##ns") && ns_dmin > 1) {
                    const int v = std::max(1, ns_dmin - 10);
                    apply_ns(ns_live_en, v, v);
                }
                ImGui::SameLine();
                if (ImGui::Button("-1##ns") && ns_dmin > 1) apply_ns(ns_live_en, ns_dmin - 1, ns_dmin - 1);
                ImGui::SameLine();
                if (ImGui::Button("+1##ns") && ns_dmin < hi) {
                    const int v = (ns_dmin <= 0) ? 1 : (ns_dmin + 1);
                    apply_ns(ns_live_en, v, v);
                }
                ImGui::SameLine();
                if (ImGui::Button("+10##ns") && ns_dmin < hi) {
                    const int v = (ns_dmin <= 0) ? 1 : std::min(hi, ns_dmin + 10);
                    apply_ns(ns_live_en, v, v);
                }
                ImGui::SameLine();
                if (ImGui::Button("Only Min##ns") && ns_dmin >= 1) apply_ns(ns_live_en, ns_dmin, ns_dmin);

                // Row 2: Multi-Pin, Reset, Copy
                if (ImGui::Button(BbSettings::MenuText("Pin Min##ns", "Закрепить Min##ns")) &&
                    ns_dmin >= 1 && ns_dmin <= ns_total) {
                    Shader::Backend::SPIRV::SetPinnedSkip(u32(ns_dmin - 1), true);
                }
                if (ns_dmin >= 1 && ns_dmax > ns_dmin && ns_dmax <= ns_total) {
                    ImGui::SameLine();
                    if (ImGui::Button(BbSettings::MenuText("Pin Range##ns", "Закрепить диапазон##ns"))) {
                        Shader::Backend::SPIRV::PinSkipRange(u32(ns_dmin - 1), u32(ns_dmax - 1));
                    }
                }
                ImGui::SameLine();
                {
                    char clr_lbl[64];
                    std::snprintf(clr_lbl, sizeof(clr_lbl), "%s (%u)##ns_clr",
                                  BbSettings::MenuText("Clear Pins", "Снять пины"), ns_pin_cnt);
                    if (ImGui::Button(clr_lbl) && ns_pin_cnt > 0u) {
                        Shader::Backend::SPIRV::ClearPinnedSkips();
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button("Reset##ns")) {
                    Shader::Backend::SPIRV::ClearPinnedSkips();
                    apply_ns(true, 0, 0);
                }
                static double ns_copied_until = 0.0;
                if ((ns_dmin >= 1 && ns_dmin <= ns_total) || ns_pin_cnt > 0u) {
                    ImGui::SameLine();
                    if (ImGui::Button(BbSettings::MenuText("Copy##ns", "Копировать##ns"))) {
                        std::string clip;
                        clip.reserve(512u);
                        char buf[384];
                        if (ns_dmin >= 1 && ns_dmin <= ns_total) {
                            u64 h1 = 0u;
                            const char* l1 = "";
                            (void)Shader::Backend::SPIRV::GetNativeShaderEntryInfo(u32(ns_dmin - 1),
                                                                                   h1, l1);
                            if (ns_dmax > ns_dmin && ns_dmax <= ns_total) {
                                u64 h2 = 0u;
                                const char* l2 = "";
                                (void)Shader::Backend::SPIRV::GetNativeShaderEntryInfo(
                                    u32(ns_dmax - 1), h2, l2);
                                std::snprintf(
                                    buf, sizeof(buf),
                                    "NativeShader Skip #%d..#%d (en=%d): #%d=%016llx (%s) .. #%d=%016llx (%s)",
                                    ns_dmin, ns_dmax, ns_live_en ? 1 : 0, ns_dmin,
                                    static_cast<unsigned long long>(h1), l1, ns_dmax,
                                    static_cast<unsigned long long>(h2), l2);
                            } else {
                                std::snprintf(buf, sizeof(buf),
                                              "NativeShader Skip #%d..#%d (en=%d): #%d=%016llx (%s)",
                                              ns_dmin, ns_dmin, ns_live_en ? 1 : 0, ns_dmin,
                                              static_cast<unsigned long long>(h1), l1);
                            }
                            clip += buf;
                        } else {
                            std::snprintf(buf, sizeof(buf), "NativeShader Skip (en=%d)",
                                          ns_live_en ? 1 : 0);
                            clip += buf;
                        }
                        if (ns_pin_cnt > 0u) {
                            std::snprintf(buf, sizeof(buf), " + Pins[%u]: ", ns_pin_cnt);
                            clip += buf;
                            bool first_p = true;
                            for (int i = 0; i < ns_total; ++i) {
                                if (!Shader::Backend::SPIRV::IsPinnedSkip(u32(i))) {
                                    continue;
                                }
                                u64 hp = 0u;
                                const char* lp = "";
                                (void)Shader::Backend::SPIRV::GetNativeShaderEntryInfo(u32(i), hp,
                                                                                       lp);
                                std::snprintf(buf, sizeof(buf), "%s#%d=%016llx %s",
                                              first_p ? "" : ", ", i + 1,
                                              static_cast<unsigned long long>(hp), lp);
                                clip += buf;
                                first_p = false;
                            }
                        }
                        ImGui::SetClipboardText(clip.c_str());
                        ns_copied_until = ImGui::GetTime() + 1.5;
                    }
                    if (ImGui::GetTime() < ns_copied_until) {
                        ImGui::SameLine();
                        ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                                           BbSettings::MenuText("Copied!", "Скопировано!"));
                    }
                }

                // Clickable pin chips for Native Shaders
                if (ns_pin_cnt > 0u) {
                    bool first_chip = true;
                    for (int i = 0; i < ns_total; ++i) {
                        if (!Shader::Backend::SPIRV::IsPinnedSkip(u32(i))) {
                            continue;
                        }
                        u64 hp = 0u;
                        const char* lp = "";
                        (void)Shader::Backend::SPIRV::GetNativeShaderEntryInfo(u32(i), hp, lp);
                        char clbl[112];
                        std::snprintf(clbl, sizeof(clbl), "x #%d %s##nsp%d", i + 1, lp, i);
                        if (render_pin_chip(clbl, first_chip)) {
                            Shader::Backend::SPIRV::TogglePinnedSkip(u32(i));
                        }
                    }
                }

                if (ns_dmin >= 1 && ns_dmin <= ns_total) {
                    u64 h1 = 0u, h2 = 0u;
                    const char* l1 = "";
                    const char* l2 = "";
                    (void)Shader::Backend::SPIRV::GetNativeShaderEntryInfo(u32(ns_dmin - 1), h1, l1);
                    ImGui::TextColored(ImVec4(0.85f, 0.92f, 1.0f, 1.0f),
                                       "#%d: %016llx  %s", ns_dmin,
                                       static_cast<unsigned long long>(h1), l1);
                    if (ns_dmax > ns_dmin && ns_dmax <= ns_total) {
                        (void)Shader::Backend::SPIRV::GetNativeShaderEntryInfo(u32(ns_dmax - 1), h2, l2);
                        ImGui::TextDisabled(".. #%d: %016llx  %s", ns_dmax,
                                            static_cast<unsigned long long>(h2), l2);
                    }
                }
                ImGui::TreePop();
            }

            // (3) CPU 1 GameEngine Live Bisector (1..194, instant Zydis flag table, 0 restarts)
            int ge_smin0 = -1, ge_smax0 = -1;
            BbGameEngine::GetLiveSkipRange(ge_smin0, ge_smax0);
            const std::size_t ge_pin_cnt = BbGameEngine::GetPinnedSkipCount();
            const u32 ge_dis_mods = BbGameEngine::GetLiveDisabledModuleMask();
            const auto ge_mode = BbGameEngine::GetMode();
            const int ge_total = static_cast<int>(BbGameEngine::EntryCount());
            const bool ge_any = (ge_mode != BbGameEngine::GameEngineMode::NativeOpt ||
                                 ge_smin0 >= 0 || ge_dis_mods != 0u || ge_pin_cnt > 0u);
            if (ge_any) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.85f, 0.35f, 1.0f));
            }
            const bool open_ge = ImGui::TreeNode(
                "ge_bisect_node", "%s (%d)%s",
                BbSettings::MenuText("CPU 1 GameEngine Bisector (Live, 0 restarts)",
                                     "Бисекция CPU 1 GameEngine (Живая, без перезапуска)"),
                ge_total, ge_any ? " [ACTIVE]" : "");
            if (ge_any) {
                ImGui::PopStyleColor();
            }
            if (open_ge) {
                const char* ge_modes[] = {"OFF (Stock eboot.bin)", "Mode 1 (1:1 Parity)",
                                          "Mode 2 (NativeOpt)"};
                int gm = static_cast<int>(ge_mode);
                ImGui::SetNextItemWidth(240.0f);
                if (ImGui::Combo(BbSettings::MenuText("GameEngine Mode", "Режим GameEngine"),
                                 &gm, ge_modes, 3)) {
                    BbGameEngine::SetMode(static_cast<BbGameEngine::GameEngineMode>(gm));
                }
                u32 dis = ge_dis_mods;
                const std::size_t n_mods = BbGameEngine::ModuleCount();
                for (std::size_t m = 0; m < n_mods; ++m) {
                    bool skip_m = ((dis >> m) & 1u) != 0u;
                    char lbl[64];
                    std::snprintf(lbl, sizeof(lbl), "Skip %s##gem%zu", BbGameEngine::ModuleName(m), m);
                    if (ImGui::Checkbox(lbl, &skip_m)) {
                        if (skip_m) dis |= (1u << m);
                        else dis &= ~(1u << m);
                        BbGameEngine::SetLiveDisabledModuleMask(dis);
                    }
                }
                int gmin1 = (ge_smin0 >= 0) ? (ge_smin0 + 1) : 0;
                int gmax1 = (ge_smax0 >= 0) ? (ge_smax0 + 1) : 0;
                const int ghi = std::max(ge_total, 1);
                bool ge_rng_ch = false;
                ImGui::SetNextItemWidth(300.0f);
                if (ImGui::SliderInt(BbSettings::MenuText("Skip Func Min##ge", "Пропуск От##ge"),
                                     &gmin1, 0, ghi)) {
                    if (gmin1 == 0) gmax1 = 0;
                    else if (gmax1 < gmin1) gmax1 = gmin1;
                    ge_rng_ch = true;
                }
                ImGui::SetNextItemWidth(300.0f);
                if (ImGui::SliderInt(BbSettings::MenuText("Skip Func Max##ge", "Пропуск До##ge"),
                                     &gmax1, 0, ghi)) {
                    if (gmax1 == 0) gmin1 = 0;
                    else if (gmin1 == 0) gmin1 = 1;
                    else if (gmin1 > gmax1) gmin1 = gmax1;
                    ge_rng_ch = true;
                }
                // Row 1: Range & stepping buttons
                if (ImGui::Button("All (1..N)##ge") && ge_total > 0) {
                    gmin1 = 1;
                    gmax1 = ge_total;
                    ge_rng_ch = true;
                }
                ImGui::SameLine();
                if (ImGui::Button("1st Half##ge") && gmin1 >= 1 && gmax1 > gmin1) {
                    gmax1 = gmin1 + (gmax1 - gmin1) / 2;
                    ge_rng_ch = true;
                }
                ImGui::SameLine();
                if (ImGui::Button("2nd Half##ge") && gmin1 >= 1 && gmax1 > gmin1) {
                    gmin1 = gmin1 + (gmax1 - gmin1) / 2 + 1;
                    ge_rng_ch = true;
                }
                ImGui::SameLine();
                if (ImGui::Button("-10##ge") && gmin1 > 1) {
                    gmin1 = std::max(1, gmin1 - 10);
                    gmax1 = gmin1;
                    ge_rng_ch = true;
                }
                ImGui::SameLine();
                if (ImGui::Button("-1##ge") && gmin1 > 1) {
                    --gmin1;
                    gmax1 = gmin1;
                    ge_rng_ch = true;
                }
                ImGui::SameLine();
                if (ImGui::Button("+1##ge") && gmin1 < ghi) {
                    gmin1 = (gmin1 <= 0) ? 1 : (gmin1 + 1);
                    gmax1 = gmin1;
                    ge_rng_ch = true;
                }
                ImGui::SameLine();
                if (ImGui::Button("+10##ge") && gmin1 < ghi) {
                    gmin1 = (gmin1 <= 0) ? 1 : std::min(ghi, gmin1 + 10);
                    gmax1 = gmin1;
                    ge_rng_ch = true;
                }
                ImGui::SameLine();
                if (ImGui::Button("Only Min##ge") && gmin1 >= 1) {
                    gmax1 = gmin1;
                    ge_rng_ch = true;
                }

                // Row 2: Multi-Pin, Reset, Copy
                if (ImGui::Button(BbSettings::MenuText("Pin Min##ge", "Закрепить Min##ge")) &&
                    gmin1 >= 1 && gmin1 <= ge_total) {
                    BbGameEngine::SetPinnedSkip(gmin1 - 1, true);
                }
                if (gmin1 >= 1 && gmax1 > gmin1 && gmax1 <= ge_total) {
                    ImGui::SameLine();
                    if (ImGui::Button(BbSettings::MenuText("Pin Range##ge", "Закрепить диапазон##ge"))) {
                        BbGameEngine::PinSkipRange(gmin1 - 1, gmax1 - 1);
                    }
                }
                ImGui::SameLine();
                {
                    char clr_lbl[64];
                    std::snprintf(clr_lbl, sizeof(clr_lbl), "%s (%zu)##ge_clr",
                                  BbSettings::MenuText("Clear Pins", "Снять пины"), ge_pin_cnt);
                    if (ImGui::Button(clr_lbl) && ge_pin_cnt > 0u) {
                        BbGameEngine::ClearPinnedSkips();
                    }
                }
                ImGui::SameLine();
                if (ImGui::Button("Reset##ge")) {
                    gmin1 = 0;
                    gmax1 = 0;
                    ge_rng_ch = true;
                    BbGameEngine::ClearPinnedSkips();
                    BbGameEngine::SetLiveDisabledModuleMask(0u);
                    BbGameEngine::SetMode(BbGameEngine::GameEngineMode::NativeOpt);
                }
                if (ge_rng_ch) {
                    if (gmin1 <= 0 || gmax1 <= 0) {
                        BbGameEngine::SetLiveSkipRange(-1, -1);
                    } else {
                        BbGameEngine::SetLiveSkipRange(gmin1 - 1, gmax1 - 1);
                    }
                }
                const auto* ge_entries = BbGameEngine::GetEntries();
                static double ge_copied_until = 0.0;
                if (ge_entries && ((gmin1 >= 1 && gmin1 <= ge_total) || ge_pin_cnt > 0u)) {
                    ImGui::SameLine();
                    if (ImGui::Button(BbSettings::MenuText("Copy##ge", "Копировать##ge"))) {
                        std::string clip;
                        clip.reserve(512u);
                        char buf[384];
                        if (gmin1 >= 1 && gmin1 <= ge_total) {
                            const auto& e1 = ge_entries[gmin1 - 1];
                            std::snprintf(
                                buf, sizeof(buf),
                                "GameEngine Skip #%d..#%d (mode=%d dis_mods=0x%x): #%d=0x%llx %s [%s]",
                                gmin1, gmax1, static_cast<int>(BbGameEngine::GetMode()),
                                BbGameEngine::GetLiveDisabledModuleMask(), gmin1,
                                static_cast<unsigned long long>(e1.vma), e1.name, e1.module_name);
                            clip += buf;
                        } else {
                            std::snprintf(buf, sizeof(buf),
                                          "GameEngine Skip (mode=%d dis_mods=0x%x)",
                                          static_cast<int>(BbGameEngine::GetMode()),
                                          BbGameEngine::GetLiveDisabledModuleMask());
                            clip += buf;
                        }
                        if (ge_pin_cnt > 0u) {
                            std::snprintf(buf, sizeof(buf), " + Pins[%zu]: ", ge_pin_cnt);
                            clip += buf;
                            bool first_p = true;
                            for (int i = 0; i < ge_total; ++i) {
                                if (!BbGameEngine::IsPinnedSkip(i)) {
                                    continue;
                                }
                                const auto& ep = ge_entries[i];
                                std::snprintf(buf, sizeof(buf), "%s#%d=0x%llx %s",
                                              first_p ? "" : ", ", i + 1,
                                              static_cast<unsigned long long>(ep.vma), ep.name);
                                clip += buf;
                                first_p = false;
                            }
                        }
                        ImGui::SetClipboardText(clip.c_str());
                        ge_copied_until = ImGui::GetTime() + 1.5;
                    }
                    if (ImGui::GetTime() < ge_copied_until) {
                        ImGui::SameLine();
                        ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                                           BbSettings::MenuText("Copied!", "Скопировано!"));
                    }
                }

                // Clickable pin chips for CPU 1 GameEngine
                if (ge_entries && ge_pin_cnt > 0u) {
                    bool first_chip = true;
                    for (int i = 0; i < ge_total; ++i) {
                        if (!BbGameEngine::IsPinnedSkip(i)) {
                            continue;
                        }
                        char clbl[112];
                        std::snprintf(clbl, sizeof(clbl), "x #%d %s##gep%d", i + 1,
                                      ge_entries[i].name, i);
                        if (render_pin_chip(clbl, first_chip)) {
                            BbGameEngine::TogglePinnedSkip(i);
                        }
                    }
                }

                if (ge_entries && gmin1 >= 1 && gmin1 <= ge_total) {
                    const auto& e1 = ge_entries[gmin1 - 1];
                    ImGui::TextColored(ImVec4(0.85f, 0.92f, 1.0f, 1.0f),
                                       "#%d: 0x%llx %s [%s]", gmin1,
                                       static_cast<unsigned long long>(e1.vma), e1.name,
                                       e1.module_name);
                    if (gmax1 > gmin1 && gmax1 <= ge_total) {
                        const auto& e2 = ge_entries[gmax1 - 1];
                        ImGui::TextDisabled(".. #%d: 0x%llx %s [%s]", gmax1,
                                            static_cast<unsigned long long>(e2.vma), e2.name,
                                            e2.module_name);
                    }
                }
                ImGui::TreePop();
            }

            // (4) GX Engine (dantelion_gx, 2,941 funcs / 8 modules, gx_bisect.cfg, applies on restart)
            const auto gx_active = BbGoldenEngine::GetActiveGxBisectConfig();
            const int gx_total = static_cast<int>(BbGoldenEngine::GetGxEntryCount());
            if (gx_active.enabled) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.85f, 0.35f, 1.0f));
            }
            const bool open_gx = ImGui::TreeNode(
                "gx_bisect_node", "%s (%d)%s",
                BbSettings::MenuText("GX Modules & Functions Bisector (Next Restart)",
                                     "Бисекция модулей и функций GX (после рестарта)"),
                gx_total, gx_active.enabled ? " [ACTIVE ON THIS BOOT]" : "");
            if (gx_active.enabled) {
                ImGui::PopStyleColor();
            }
            if (open_gx) {
                static bool gx_loaded = false;
                static u32 gx_last_reset_gen = 0u;
                static BbGoldenEngine::GxBisectConfig gx_draft{};
                static double gx_saved_until = 0.0;
                if (!gx_loaded || gx_last_reset_gen != g_dev_bisect_reset_gen) {
                    gx_draft = BbGoldenEngine::LoadGxBisectConfig();
                    gx_loaded = true;
                    gx_last_reset_gen = g_dev_bisect_reset_gen;
                }
                if (gx_active.enabled) {
                    ImGui::TextColored(
                        ImVec4(1.0f, 0.85f, 0.35f, 1.0f),
                        "Boot active: all_off=%d dis_mods=0x%x skip=%u..%u",
                        gx_active.all_off ? 1 : 0, gx_active.disabled_mod_mask,
                        gx_active.skip_min_idx, gx_active.skip_max_idx);
                }
                ImGui::TextDisabled(
                    BbSettings::MenuText("Config: %s (delete file if a bisect crashes on boot)",
                                         "Файл: %s (удали файл, если бисекция крашит запуск)"),
                    BbGoldenEngine::GetGxBisectConfigPath().c_str());
                ImGui::Checkbox(BbSettings::MenuText("Disable ALL GX Modules (Stock eboot.bin)",
                                                     "Выкл ВСЕ модули GX (оригинальный eboot.bin)"),
                                &gx_draft.all_off);
                const std::size_t n_gx_mods = BbGoldenEngine::GetGxModuleCount();
                for (std::size_t m = 0; m < n_gx_mods; ++m) {
                    bool skip_m = ((gx_draft.disabled_mod_mask >> m) & 1u) != 0u;
                    char lbl[64];
                    std::snprintf(lbl, sizeof(lbl), "Skip %s##gxm%zu",
                                  BbGoldenEngine::GetGxModuleName(m), m);
                    if (ImGui::Checkbox(lbl, &skip_m)) {
                        if (skip_m) gx_draft.disabled_mod_mask |= (1u << m);
                        else gx_draft.disabled_mod_mask &= ~(1u << m);
                    }
                }
                int xmin = static_cast<int>(gx_draft.skip_min_idx);
                int xmax = static_cast<int>(gx_draft.skip_max_idx);
                const int xhi = std::max(gx_total, 1);
                ImGui::SetNextItemWidth(300.0f);
                if (ImGui::SliderInt(BbSettings::MenuText("Skip GX Min##gx", "Пропуск GX От##gx"),
                                     &xmin, 0, xhi)) {
                    if (xmin == 0) xmax = 0;
                    else if (xmax < xmin) xmax = xmin;
                }
                ImGui::SetNextItemWidth(300.0f);
                if (ImGui::SliderInt(BbSettings::MenuText("Skip GX Max##gx", "Пропуск GX До##gx"),
                                     &xmax, 0, xhi)) {
                    if (xmax == 0) xmin = 0;
                    else if (xmin == 0) xmin = 1;
                    else if (xmin > xmax) xmin = xmax;
                }
                if (ImGui::Button("All (1..N)##gx") && gx_total > 0) {
                    xmin = 1;
                    xmax = gx_total;
                }
                ImGui::SameLine();
                if (ImGui::Button("1st Half##gx") && xmin >= 1 && xmax > xmin)
                    xmax = xmin + (xmax - xmin) / 2;
                ImGui::SameLine();
                if (ImGui::Button("2nd Half##gx") && xmin >= 1 && xmax > xmin)
                    xmin = xmin + (xmax - xmin) / 2 + 1;
                ImGui::SameLine();
                if (ImGui::Button("-10##gx") && xmin > 1) {
                    xmin = std::max(1, xmin - 10);
                    xmax = xmin;
                }
                ImGui::SameLine();
                if (ImGui::Button("-1##gx") && xmin > 1) {
                    --xmin;
                    xmax = xmin;
                }
                ImGui::SameLine();
                if (ImGui::Button("+1##gx") && xmin < xhi) {
                    xmin = (xmin <= 0) ? 1 : (xmin + 1);
                    xmax = xmin;
                }
                ImGui::SameLine();
                if (ImGui::Button("+10##gx") && xmin < xhi) {
                    xmin = (xmin <= 0) ? 1 : std::min(xhi, xmin + 10);
                    xmax = xmin;
                }
                ImGui::SameLine();
                if (ImGui::Button("Only Min##gx") && xmin >= 1) xmax = xmin;
                gx_draft.skip_min_idx = static_cast<u32>(std::max(0, xmin));
                gx_draft.skip_max_idx = static_cast<u32>(std::max(0, xmax));

                if (xmin >= 1 && xmin <= gx_total) {
                    u64 v1 = 0u, v2 = 0u;
                    u32 sz1 = 0u, sz2 = 0u;
                    const char* n1 = "";
                    const char* m1 = "";
                    const char* n2 = "";
                    const char* m2 = "";
                    BbGoldenEngine::GetGxEntryInfo(std::size_t(xmin - 1), v1, sz1, n1, m1);
                    ImGui::TextColored(ImVec4(0.85f, 0.92f, 1.0f, 1.0f),
                                       "#%d: 0x%llx %s (%u B) [%s]", xmin,
                                       static_cast<unsigned long long>(v1), n1, sz1, m1);
                    if (xmax > xmin && xmax <= gx_total) {
                        BbGoldenEngine::GetGxEntryInfo(std::size_t(xmax - 1), v2, sz2, n2, m2);
                        ImGui::TextDisabled(".. #%d: 0x%llx %s [%s]", xmax,
                                            static_cast<unsigned long long>(v2), n2, m2);
                    }
                }
                if (ImGui::Button(BbSettings::MenuText("Save (Apply on Next Restart)",
                                                       "Сохранить (применится после рестарта)"))) {
                    gx_draft.enabled = (gx_draft.all_off || gx_draft.disabled_mod_mask != 0u ||
                                        gx_draft.skip_min_idx >= 1u);
                    BbGoldenEngine::SaveGxBisectConfig(gx_draft);
                    gx_saved_until = ImGui::GetTime() + 2.5;
                }
                ImGui::SameLine();
                if (ImGui::Button(BbSettings::MenuText("Reset & Delete File##gx",
                                                       "Сбросить и удалить файл##gx"))) {
                    gx_draft = {};
                    BbGoldenEngine::ClearGxBisectConfig();
                    gx_saved_until = ImGui::GetTime() + 2.5;
                }
                ImGui::SameLine();
                static double gx_copied_until = 0.0;
                if (ImGui::Button(BbSettings::MenuText("Copy##gx", "Копировать##gx"))) {
                    char clip[384];
                    u64 v1 = 0u;
                    u32 sz1 = 0u;
                    const char* n1 = "";
                    const char* m1 = "";
                    if (xmin >= 1 && xmin <= gx_total) {
                        BbGoldenEngine::GetGxEntryInfo(std::size_t(xmin - 1), v1, sz1, n1, m1);
                    }
                    std::snprintf(clip, sizeof(clip),
                                  "GX Bisect: all_off=%d dis_mods=0x%x skip=%d..%d (#%d=0x%llx %s [%s])",
                                  gx_draft.all_off ? 1 : 0, gx_draft.disabled_mod_mask, xmin, xmax,
                                  xmin, static_cast<unsigned long long>(v1), n1, m1);
                    ImGui::SetClipboardText(clip);
                    gx_copied_until = ImGui::GetTime() + 1.5;
                }
                if (ImGui::GetTime() < gx_saved_until) {
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                                       BbSettings::MenuText("Saved! Restart game.",
                                                            "Сохранено! Перезапусти игру."));
                } else if (ImGui::GetTime() < gx_copied_until) {
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                                       BbSettings::MenuText("Copied!", "Скопировано!"));
                }
                ImGui::TreePop();
            }
        }
        ImGui::Spacing();
        ImGui::SeparatorText(BbSettings::MenuText("Point Light Inspector (Dev)",
                                                  "Инспектор источников света (Dev)"));
        {
            bool li_on = s.dbg_light_inspect.load(std::memory_order_relaxed);
            if (ImGui::Checkbox(BbSettings::MenuText("Enable Light Inspector (nearest point lights)",
                                                     "Включить инспектор ближайших источников света"),
                                &li_on)) {
                s.dbg_light_inspect.store(li_on, std::memory_order_relaxed);
                if (!li_on) {
                    s.dbg_light_mute_all.store(false, std::memory_order_relaxed);
                    BbGuestHooks::ClearMutedLightKeys();
                }
            }
            if (li_on) {
                BbGuestHooks::PointLightInspectEntry entries[16]{};
                const size_t n = BbGuestHooks::GetPointLightInspectSnapshot(entries, 16);
                bool mute_all = s.dbg_light_mute_all.load(std::memory_order_relaxed);
                std::array<u64, BbGuestHooks::kMaxMutedLightKeys> ui_muted_keys{};
                size_t ui_muted_n = BbGuestHooks::SnapshotMutedLightKeys(ui_muted_keys.data(),
                                                                         ui_muted_keys.size());
                const bool pushed_mute_all_col = mute_all;
                if (pushed_mute_all_col) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.65f, 0.18f, 0.18f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.80f, 0.24f, 0.24f, 1.0f));
                    ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(0.55f, 0.14f, 0.14f, 1.0f));
                }
                if (ImGui::Button(BbSettings::MenuText("Mute All##li", "Заглушить все##li"))) {
                    mute_all = !mute_all;
                    s.dbg_light_mute_all.store(mute_all, std::memory_order_relaxed);
                }
                if (pushed_mute_all_col) {
                    ImGui::PopStyleColor(3);
                }
                ImGui::SameLine();
                if (ImGui::Button(BbSettings::MenuText("Unmute All / Reset##li",
                                                       "Включить все / Сброс##li"))) {
                    mute_all = false;
                    s.dbg_light_mute_all.store(false, std::memory_order_relaxed);
                    BbGuestHooks::ClearMutedLightKeys();
                    ui_muted_n = 0u;
                }
                ImGui::SameLine();
                static double li_copied_until = 0.0;
                if (ImGui::Button(BbSettings::MenuText("Copy List", "Копировать список")) && n > 0) {
                    std::string clip;
                    for (size_t i = 0; i < n; ++i) {
                        const auto& e = entries[i];
                        char row[200];
                        std::snprintf(
                            row, sizeof(row),
                            "#%zu [%s] d=%.2fm (hd=%.2f dy=%+.2f) r=%.1fm pos=(%.2f,%.2f,%.2f) rgb=(%.2f,%.2f,%.2f) luma=%.2f %s\n",
                            i + 1, e.status, e.d_player, e.horiz_d, e.dy, e.radius, e.pos[0],
                            e.pos[1], e.pos[2], e.rgb[0], e.rgb[1], e.rgb[2], e.luma,
                            e.is_warm ? "WARM" : "COOL");
                        clip += row;
                    }
                    ImGui::SetClipboardText(clip.c_str());
                    li_copied_until = ImGui::GetTime() + 1.5;
                }
                if (mute_all) {
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(1.0f, 0.40f, 0.40f, 1.0f), "%s",
                                       BbSettings::MenuText("(ALL muted)", "(ВСЕ заглушены)"));
                } else if (ui_muted_n > 0u) {
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.35f, 1.0f),
                                       BbSettings::MenuText("(%zu muted)", "(заглушено: %zu)"),
                                       ui_muted_n);
                }
                if (ImGui::GetTime() < li_copied_until) {
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                                       BbSettings::MenuText("Copied!", "Скопировано!"));
                }
                if (n == 0) {
                    ImGui::TextDisabled("%s", BbSettings::MenuText("No nearby point lights.",
                                                                   "Нет ближайших точечных источников."));
                }
                auto is_key_in_ui_muted = [&](u64 key) noexcept -> bool {
                    for (size_t k = 0; k < ui_muted_n; ++k) {
                        if (ui_muted_keys[k] == key) {
                            return true;
                        }
                    }
                    return false;
                };
                for (size_t i = 0; i < n; ++i) {
                    const auto& e = entries[i];
                    ImGui::PushID(int(i));
                    const bool key_muted = is_key_in_ui_muted(e.key);
                    const bool is_muted = mute_all || key_muted;
                    ImGui::BeginDisabled(mute_all);
                    if (ImGui::SmallButton(mute_all ? "Muted" : (key_muted ? "Unmute" : "Mute"))) {
                        BbGuestHooks::ToggleMutedLightKey(e.key);
                        ui_muted_n = BbGuestHooks::SnapshotMutedLightKeys(ui_muted_keys.data(),
                                                                          ui_muted_keys.size());
                    }
                    ImGui::EndDisabled();
                    if (mute_all && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                        ImGui::SetTooltip("%s", BbSettings::MenuText(
                                                    "Mute All is active — disable Mute All to toggle individual lights.",
                                                    "Активен режим «Заглушить все» — отключи его для выбора отдельных огней."));
                    }
                    ImGui::SameLine();
                    const float cmax = std::max({e.rgb[0], e.rgb[1], e.rgb[2], 0.001f});
                    const ImVec4 swatch(std::clamp(e.rgb[0] / cmax, 0.0f, 1.0f),
                                        std::clamp(e.rgb[1] / cmax, 0.0f, 1.0f),
                                        std::clamp(e.rgb[2] / cmax, 0.0f, 1.0f), 1.0f);
                    ImGui::ColorButton("##c", swatch, ImGuiColorEditFlags_NoTooltip, ImVec2(12, 12));
                    ImGui::SameLine();
                    const ImVec4 txt_col =
                        is_muted     ? ImVec4(1.0f, 0.40f, 0.40f, 1.0f)
                        : e.kind == 0 ? ImVec4(0.55f, 0.90f, 1.0f, 1.0f)
                        : e.kind == 1 ? ImVec4(0.45f, 0.95f, 0.55f, 1.0f)
                                      : ImVec4(0.75f, 0.75f, 0.75f, 1.0f);
                    ImGui::TextColored(
                        txt_col,
                        "#%zu [%-13s] d=%.1fm (hd=%.1f dy=%+.1f) r=%.1f L=%.2f %s",
                        i + 1, e.status, e.d_player, e.horiz_d, e.dy, e.radius, e.luma,
                        e.is_warm ? "W" : "C");
                    ImGui::PopID();
                }
            }
        }
        ImGui::Unindent(12.0f);
    }

}

} // namespace

// Shared Settings tab body rendered by both Classic (ImGui) and Native (Grimoire) God Menu themes.
void DrawSettingsTabBody(bool& keep_open) {
    auto& s = BbSettings::Get();
    ToyPadSection();
    DrawDisplayAndFrameRateSection(s);
    DrawAntiAliasingAndUpscalerSection(s);
    DrawGraphicsAndQualitySection(s);
    DrawEffectsAndLightingSection(s);
    DrawAudioAndControlsSection(s);
    DrawWorldAndAtmosphereSection(s);
    DrawHudTelemetryAndOtherSection(s);
    DrawDeveloperDebugSection(s);
    ImGui::Spacing();
    if (ImGui::Button(BbSettings::MenuText("Close", "Закрыть"))) {
        keep_open = false;
    }
    // Issues #74, #116: leaving the game from the pad (this menu opens with L3+R3). A second
    // press confirms; the window thread then closes like the window's own close button.
    static bool quit_armed;
    ImGui::SameLine();
    if (ImGui::Button(quit_armed ? BbSettings::MenuText("Press again to quit", "Нажмите ещё раз для выхода")
                                 : BbSettings::MenuText("Quit game", "Выйти из игры"))) {
        if (quit_armed) {
            if (dirty) {
                dirty = false;
                BbSettings::Save();
            }
            SDL_Event quit{};
            quit.type = SDL_EVENT_QUIT;
            SDL_PushEvent(&quit);
        }
        quit_armed = !quit_armed;
    }
    if (quit_armed && !ImGui::IsItemFocused() && !ImGui::IsItemHovered()) {
        quit_armed = false;
    }
    ImGui::TextDisabled("%s", BbSettings::MenuText("Settings are saved to bbport.ini",
                                             "Настройки сохраняются в bbport.ini"));
}

} // namespace BbOverlay::Detail

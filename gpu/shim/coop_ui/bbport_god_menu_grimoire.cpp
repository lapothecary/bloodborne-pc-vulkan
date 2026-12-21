// SPDX-License-Identifier: GPL-2.0-or-later
// Native Bloodborne Open Grimoire Book God Menu (bbport_god_menu_grimoire.h).
#include "bbport_god_menu_grimoire.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <SDL3/SDL.h>

#include "../bbport_cheats.h"
#include "../bbport_coop_hud.h"
#include "../bbport_gem_studio.h"
#include "../bbport_item_spawner.h"
#include "../bbport_lamp_bonfire.h"
#include "../bbport_respec.h"
#include "../bbport_settings.h"
#include "../bbport_ui_sfx.h"
#include "bbport_grimoire_art.h"
#include "imgui.h"
#include "imgui_internal.h"

namespace BbGodMenuGrimoire {
namespace {

using BbGrimoireArt::ColBright;
using BbGrimoireArt::ColCrimson;
using BbGrimoireArt::ColDim;
using BbGrimoireArt::ColGold;
using BbGrimoireArt::ColOnlineDot;
using BbGrimoireArt::ColPlain;
using BbGrimoireArt::ColReady;
using BbGrimoireArt::ColRgba;
using BbGrimoireArt::DrawButtonVisual;
using BbGrimoireArt::DrawInsetPill;
using BbGrimoireArt::DrawMetallicSlider;
using BbGrimoireArt::DrawNineSlice;
using BbGrimoireArt::DrawOpenGrimoireCanvas;
using BbGrimoireArt::DrawOrnateDivider;
using BbGrimoireArt::DrawPiece;
using BbGrimoireArt::DrawRowSelectedAligned;
using BbGrimoireArt::DrawRuledJournalBox;
using BbGrimoireArt::DrawTitleUnderline;
using BbGrimoireArt::FitText;
using BbGrimoireArt::GrimoireLayout;
using BbGrimoireArt::Piece;

enum TabId : int {
    TabSettings = 0,
    TabChalices = 1,
    TabItems    = 2,
    TabGems     = 3,
    TabRespec   = 4,
    TabTravel   = 5,
    TabCheats   = 6,
    TabCoop     = 7,
    TabCount    = 8,
};

struct State {
    int active_tab = TabSettings;
    std::chrono::steady_clock::time_point opened_at{};
    bool open_anim_valid = false;
    ImGuiID last_hovered_id = 0;

    // Respec tab state
    BbRespec::Mode respec_mode = BbRespec::Mode::HonestEchoes;
    int respec_origin = 0;
    std::array<std::int32_t, BbRespec::StatCount> respec_stats = {10, 10, 10, 10, 10, 10};
    bool respec_initialized = false;
    std::uint64_t respec_synced_gen = 0;

    // Travel tab state
    int travel_headstone = -1; // -1 = All, 0..4 = Headstone
    bool travel_lit_only = false;
    char travel_search[128] = {};
    char travel_coord_paste[256] = {};
    int travel_coord_map_idx = 0;
    float travel_coord_x = 0.0f;
    float travel_coord_y = 0.0f;
    float travel_coord_z = 0.0f;
    float travel_coord_yaw = 0.0f;
    float travel_coord_pitch = 0.0f;
    float travel_coord_rot = 0.0f;
    bool travel_coord_set_cam = false;
    bool travel_coord_set_rot = false;
    bool travel_coord_init = false;

    // Cheats tab state
    int insight_slider = 0;
    bool insight_synced = false;

    // Blood Gems tab state
    BbGemStudio::GemSpec gem_spec{};
    bool gem_initialized = false;
    int gem_selected_preset = -1;

    // Item Spawner tab state (Matrix Grid / List + Icons)
    char item_search[128] = {};
    int item_cat = 0;          // 0=Weapons, 1=Armor, 2=Consumables, 3=Materials, 4=Chalices, 5=Runes, 6=KeyItems, 7=All
    std::uint32_t item_selected_id = 0;
    int item_weapon_lvl = 0;
    int item_qty = 10;
    int item_custom_echoes = 50000;
};

State g{};

const char* T(const char* en, const char* ru) {
    return BbSettings::MenuText(en, ru);
}

float FontRatio(float layout_scale) {
    const float main_scale = std::max(ImGui::GetStyle().FontScaleMain, 0.5f);
    return layout_scale / main_scale;
}

// Converts an SDR sRGB ImVec4 to Rec.2020 ST.2084 PQ when HDR10 swapchain is active,
// matching BbOverlay::Render() so pushed Grimoire styles never turn neon in HDR10.
ImVec4 HdrAwareColor(ImVec4 c) {
    const auto& cfg = BbSettings::Get();
    if (!cfg.hdr_swapchain_active.load(std::memory_order_relaxed)) {
        return c;
    }
    const float pw = std::clamp(cfg.hdr_paper_white.load(std::memory_order_relaxed), 80.0f, 500.0f);
    auto srgb_to_lin = [](float x) -> float {
        x = std::clamp(x, 0.0f, 1.0f);
        return x <= 0.04045f ? x / 12.92f : std::pow((x + 0.055f) / 1.055f, 2.4f);
    };
    auto nits_to_pq = [](float nits) -> float {
        const float y = std::clamp(nits / 10000.0f, 0.0f, 1.0f);
        constexpr float m1 = 0.1593017578125f;
        constexpr float m2 = 78.84375f;
        constexpr float c1 = 0.8359375f;
        constexpr float c2 = 18.8515625f;
        constexpr float c3 = 18.6875f;
        const float ym1 = std::pow(y, m1);
        return std::pow((c1 + c2 * ym1) / (1.0f + c3 * ym1), m2);
    };
    const float lr = srgb_to_lin(c.x);
    const float lg = srgb_to_lin(c.y);
    const float lb = srgb_to_lin(c.z);
    const float r2020 = std::max(0.0f, 0.6274039f * lr + 0.3292830f * lg + 0.0433131f * lb);
    const float g2020 = std::max(0.0f, 0.0690973f * lr + 0.9195404f * lg + 0.0113623f * lb);
    const float b2020 = std::max(0.0f, 0.0163914f * lr + 0.0880133f * lg + 0.8955953f * lb);
    return ImVec4(nits_to_pq(r2020 * pw), nits_to_pq(g2020 * pw), nits_to_pq(b2020 * pw), c.w);
}

// Scoped Bloodborne Grimoire ImGui palette for rich ImGui-backed tabs (Settings, Chalices, Items, Co-op)
// and styled popup dropdowns.
struct ScopedGrimoireStyle {
    int pushed_colors = 0;
    int pushed_vars = 0;

    void PushColor(ImGuiCol idx, ImVec4 col) {
        ImGui::PushStyleColor(idx, HdrAwareColor(col));
        ++pushed_colors;
    }

    explicit ScopedGrimoireStyle(float scale) {
        PushColor(ImGuiCol_Text,                ImVec4(0.90f, 0.87f, 0.81f, 1.00f));
        PushColor(ImGuiCol_TextDisabled,        ImVec4(0.58f, 0.56f, 0.52f, 0.90f));
        PushColor(ImGuiCol_WindowBg,            ImVec4(0.05f, 0.055f, 0.07f, 0.00f));
        PushColor(ImGuiCol_ChildBg,             ImVec4(0.045f, 0.05f, 0.065f, 0.48f));
        PushColor(ImGuiCol_PopupBg,             ImVec4(0.06f, 0.065f, 0.085f, 0.97f));
        PushColor(ImGuiCol_Border,              ImVec4(0.52f, 0.47f, 0.38f, 0.58f));
        PushColor(ImGuiCol_BorderShadow,        ImVec4(0.00f, 0.00f, 0.00f, 0.00f));
        PushColor(ImGuiCol_FrameBg,             ImVec4(0.09f, 0.095f, 0.115f, 0.86f));
        PushColor(ImGuiCol_FrameBgHovered,      ImVec4(0.14f, 0.16f, 0.21f, 0.94f));
        PushColor(ImGuiCol_FrameBgActive,       ImVec4(0.18f, 0.21f, 0.28f, 0.98f));
        PushColor(ImGuiCol_Button,              ImVec4(0.13f, 0.125f, 0.115f, 0.90f));
        PushColor(ImGuiCol_ButtonHovered,       ImVec4(0.24f, 0.21f, 0.15f, 0.96f));
        PushColor(ImGuiCol_ButtonActive,        ImVec4(0.32f, 0.26f, 0.16f, 1.00f));
        PushColor(ImGuiCol_Header,              ImVec4(0.18f, 0.17f, 0.14f, 0.86f));
        PushColor(ImGuiCol_HeaderHovered,       ImVec4(0.28f, 0.24f, 0.16f, 0.94f));
        PushColor(ImGuiCol_HeaderActive,        ImVec4(0.36f, 0.30f, 0.18f, 0.98f));
        PushColor(ImGuiCol_CheckMark,           ImVec4(0.95f, 0.85f, 0.58f, 1.00f));
        PushColor(ImGuiCol_SliderGrab,          ImVec4(0.84f, 0.74f, 0.48f, 0.95f));
        PushColor(ImGuiCol_SliderGrabActive,    ImVec4(0.97f, 0.88f, 0.64f, 1.00f));
        PushColor(ImGuiCol_Separator,           ImVec4(0.62f, 0.56f, 0.44f, 0.55f));
        PushColor(ImGuiCol_SeparatorHovered,    ImVec4(0.85f, 0.75f, 0.54f, 0.80f));
        PushColor(ImGuiCol_ScrollbarBg,         ImVec4(0.04f, 0.045f, 0.055f, 0.55f));
        PushColor(ImGuiCol_ScrollbarGrab,       ImVec4(0.45f, 0.40f, 0.31f, 0.72f));
        PushColor(ImGuiCol_ScrollbarGrabHovered,ImVec4(0.66f, 0.58f, 0.42f, 0.88f));
        PushColor(ImGuiCol_ScrollbarGrabActive, ImVec4(0.86f, 0.75f, 0.52f, 0.96f));
        PushColor(ImGuiCol_TableHeaderBg,       ImVec4(0.11f, 0.105f, 0.095f, 0.92f));
        PushColor(ImGuiCol_TableBorderStrong,   ImVec4(0.52f, 0.47f, 0.38f, 0.55f));
        PushColor(ImGuiCol_TableBorderLight,    ImVec4(0.45f, 0.42f, 0.36f, 0.26f));
        PushColor(ImGuiCol_TableRowBg,          ImVec4(0.06f, 0.065f, 0.08f, 0.32f));
        PushColor(ImGuiCol_TableRowBgAlt,       ImVec4(0.09f, 0.095f, 0.11f, 0.42f));
        PushColor(ImGuiCol_NavCursor,           ImVec4(0.92f, 0.82f, 0.56f, 0.92f));

        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 1.5f * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_ChildBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_GrabRounding, 1.5f * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_ScrollbarRounding, 2.0f * scale);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * scale, 5.0f * scale));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(8.0f * scale, 6.0f * scale));
        pushed_vars = 8;
    }

    ~ScopedGrimoireStyle() {
        ImGui::PopStyleVar(pushed_vars);
        ImGui::PopStyleColor(pushed_colors);
    }
};

bool HitBox(const char* id, ImVec2 p0, ImVec2 p1, bool& hovered_out, bool enabled = true,
            BbUiSfx::Sound click_sfx = BbUiSfx::Sound::Select) {
    ImGui::SetCursorScreenPos(p0);
    const ImVec2 sz(std::max(1.0f, p1.x - p0.x), std::max(1.0f, p1.y - p0.y));
    const bool clicked = ImGui::InvisibleButton(id, sz);
    const ImGuiID item_id = ImGui::GetItemID();
    hovered_out = enabled && ImGui::IsItemHovered();
    if (hovered_out && item_id != g.last_hovered_id) {
        g.last_hovered_id = item_id;
        BbUiSfx::Play(BbUiSfx::Sound::Hover);
    }
    if (clicked && enabled) {
        if (click_sfx != BbUiSfx::Sound::Count) {
            BbUiSfx::Play(click_sfx);
        }
        return true;
    }
    return false;
}

// Interactive metallic Bloodborne slider (click or drag directly along the groove).
bool InteractiveMetallicSliderInt(const char* id, ImDrawList* draw, ImVec2 p0, float width,
                                  int& value, int min_v, int max_v, float scale, bool enabled = true) {
    const float hit_h = 26.0f * scale;
    const float bar_h = 10.0f * scale;
    const float bar_y = p0.y + (hit_h - bar_h) * 0.5f;
    const float span = float(std::max(1, max_v - min_v));
    const float frac = float(std::clamp(value, min_v, max_v) - min_v) / span;
    DrawMetallicSlider(draw, ImVec2(p0.x, bar_y), width, frac, scale);

    if (!enabled || max_v <= min_v) {
        return false;
    }
    ImGui::SetCursorScreenPos(p0);
    ImGui::InvisibleButton(id, ImVec2(std::max(4.0f, width), hit_h));
    bool changed = false;
    if (ImGui::IsItemActive() || (ImGui::IsItemHovered() && ImGui::IsMouseClicked(ImGuiMouseButton_Left))) {
        const float mx = ImGui::GetIO().MousePos.x;
        const float t = std::clamp((mx - p0.x) / std::max(1.0f, width), 0.0f, 1.0f);
        const int nv = min_v + int(std::lround(t * span));
        if (nv != value) {
            value = nv;
            changed = true;
        }
    }
    return changed;
}

void DrawTextAt(ImDrawList* draw, ImFont* font, float font_px, float scale, ImVec2 pos, ImU32 col,
                const char* text, float max_w = 0.0f, bool align_right = false, bool align_center = false) {
    if (!text || text[0] == '\0') {
        return;
    }
    const float fr = FontRatio(scale);
    ImGui::PushFont(font, font_px * fr);
    std::string fitted = max_w > 4.0f ? FitText(text, max_w) : std::string(text);
    const ImVec2 ts = ImGui::CalcTextSize(fitted.c_str());
    float x = pos.x;
    if (align_right) {
        x -= ts.x;
    } else if (align_center) {
        x -= ts.x * 0.5f;
    }
    draw->AddText(ImVec2(x, pos.y - ts.y * 0.5f), col, fitted.c_str());
    ImGui::PopFont();
}

void DrawSectionHeader(ImDrawList* draw, ImFont* font, float x0, float x1, float y, float scale,
                       const char* title, const char* right_badge = nullptr, ImU32 badge_col = 0) {
    DrawTextAt(draw, font, 23.0f, scale, ImVec2(x0 + 4.0f * scale, y), ColGold(1.0f), title,
               (x1 - x0) - (right_badge ? 230.0f * scale : 8.0f * scale));
    if (right_badge && right_badge[0] != '\0') {
        const float bw = 224.0f * scale;
        const float bh = 26.0f * scale;
        DrawInsetPill(draw, ImVec2(x1 - bw, y - bh * 0.5f), ImVec2(x1, y + bh * 0.5f),
                      right_badge, false, font, 12.0f, scale,
                      badge_col != 0 ? badge_col : ColOnlineDot(1.0f));
    }
    DrawTitleUnderline(draw, x0, x1, y + 18.0f * scale, scale, 0.74f);
}

std::string FormatIntWithCommas(std::int64_t val) {
    const bool neg = val < 0;
    std::uint64_t u = neg ? static_cast<std::uint64_t>(-val) : static_cast<std::uint64_t>(val);
    std::string digits = std::to_string(u);
    std::string out;
    out.reserve(digits.size() + digits.size() / 3 + 2);
    if (neg) out.push_back('-');
    const std::size_t n = digits.size();
    for (std::size_t i = 0; i < n; ++i) {
        if (i > 0 && (n - i) % 3 == 0) out.push_back(',');
        out.push_back(digits[i]);
    }
    return out;
}

// =============================================================================
// TAB 4: RESPEC (Native 2-Page Spread — Exact MENU_Icon_06001 Official Icons!)
// =============================================================================
void DrawRespecNative(ImDrawList* draw, const GrimoireLayout& l, ImFont* font, float y_top,
                      float y_bot, const Callbacks& cb) {
    const float s = l.scale;
    const bool is_ru = (BbSettings::Get().menu_language == BbSettings::MenuLanguage::Russian);
    const auto& catalog = BbRespec::GetCatalog();
    BbRespec::RequestSnapshotRefresh();
    const BbRespec::LiveSnapshot snap = BbRespec::GetSnapshot();

    if (snap.in_world && (!g.respec_initialized || g.respec_synced_gen != snap.generation)) {
        g.respec_origin = std::clamp(int(snap.origin), 0, int(BbRespec::kOriginCount) - 1);
        g.respec_stats = snap.stats;
        g.respec_initialized = true;
        g.respec_synced_gen = snap.generation;
    }

    const float lp_x0 = l.left_x0, lp_x1 = l.left_x1, lp_w = lp_x1 - lp_x0;
    const float rp_x0 = l.right_x0, rp_x1 = l.right_x1, rp_w = rp_x1 - rp_x0;

    // ---- LEFT PAGE: ORIGIN & 6 ATTRIBUTES ----
    DrawSectionHeader(draw, font, lp_x0, lp_x1, y_top + 10.0f * s, s,
                      T("Character Origin & Attributes", "Происхождение и характеристики"));

    if (!catalog.loaded || catalog.origins.size() < BbRespec::kOriginCount) {
        DrawTextAt(draw, font, 18.0f, s, ImVec2(lp_x0 + 8.0f * s, y_top + 70.0f * s), ColCrimson(),
                   T("Failed to load CharaInitParam from local dvdroot_ps4.",
                     "Не удалось загрузить CharaInitParam из локальных файлов игры."));
        return;
    }

    const bool editable = snap.hooks_ready && snap.in_world && !snap.online_blocked;
    const auto& cur_origin = catalog.origins[std::size_t(std::clamp(g.respec_origin, 0, 8))];

    // Mode Toggle Pills (Honest vs Free Edit)
    float y = y_top + 48.0f * s;
    DrawTextAt(draw, font, 13.0f, s, ImVec2(lp_x0 + 4.0f * s, y), ColGold(0.86f),
               T("RESPEC MODE", "РЕЖИМ РЕСПЕКА"));
    y += 14.0f * s;
    {
        const float gap = 12.0f * s;
        const float mw = (lp_w - gap) * 0.5f;
        const float mh = 40.0f * s;
        const bool honest = (g.respec_mode == BbRespec::Mode::HonestEchoes);

        bool hov0 = false;
        const ImVec2 p0(lp_x0, y), p1(lp_x0 + mw, y + mh);
        if (HitBox("##gr_respec_honest", p0, p1, hov0)) {
            g.respec_mode = BbRespec::Mode::HonestEchoes;
        }
        if (honest || hov0) {
            DrawRowSelectedAligned(draw, p0, p1, s, false, false, honest ? 1.0f : 0.72f);
        } else {
            DrawNineSlice(draw, Piece::RowNormal, p0, p1, 14.0f, 10.0f * s, 0.84f);
        }
        DrawTextAt(draw, font, 15.5f, s, ImVec2(p0.x + mw * 0.5f, p0.y + mh * 0.5f),
                   honest ? ColBright() : ColDim(),
                   T("Honest (Echoes Refund / Cost)", "Честный (возврат / доплата отголосков)"),
                   mw - 14.0f * s, false, true);

        bool hov1 = false;
        const ImVec2 q0(lp_x0 + mw + gap, y), q1(lp_x1, y + mh);
        if (HitBox("##gr_respec_free", q0, q1, hov1)) {
            g.respec_mode = BbRespec::Mode::FreeEdit;
        }
        if (!honest || hov1) {
            DrawRowSelectedAligned(draw, q0, q1, s, false, false, !honest ? 1.0f : 0.72f);
        } else {
            DrawNineSlice(draw, Piece::RowNormal, q0, q1, 14.0f, 10.0f * s, 0.84f);
        }
        DrawTextAt(draw, font, 15.5f, s, ImVec2(q0.x + mw * 0.5f, q0.y + mh * 0.5f),
                   !honest ? ColBright() : ColDim(),
                   T("Free Edit (Sandbox)", "Свободный (песочница)"),
                   mw - 14.0f * s, false, true);
        y += mh + 18.0f * s;
    }

    // Starting Origin Dropdown
    DrawTextAt(draw, font, 13.0f, s, ImVec2(lp_x0 + 4.0f * s, y), ColGold(0.86f),
               T("STARTING ORIGIN", "НАЧАЛЬНЫЙ КЛАСС"));
    y += 14.0f * s;
    {
        const float dh = 40.0f * s;
        const ImVec2 dp0(lp_x0, y), dp1(lp_x1, y + dh);
        char orig_label[224];
        std::snprintf(orig_label, sizeof(orig_label),
                      T("%s  (Base BL %d | %d/%d/%d/%d/%d/%d)",
                        "%s  (Баз. Ур. %d | %d/%d/%d/%d/%d/%d)"),
                      is_ru ? cur_origin.name_ru.c_str() : cur_origin.name_en.c_str(),
                      cur_origin.base_level, cur_origin.base_stats[0], cur_origin.base_stats[1],
                      cur_origin.base_stats[2], cur_origin.base_stats[3], cur_origin.base_stats[4],
                      cur_origin.base_stats[5]);
        bool hov_o = false;
        const bool open_o = HitBox("##gr_origin_btn", dp0, dp1, hov_o, editable);
        if (hov_o) {
            DrawRowSelectedAligned(draw, dp0, dp1, s, false);
        } else {
            DrawNineSlice(draw, Piece::RowNormal, dp0, dp1, 14.0f, 10.0f * s, 0.90f);
        }
        DrawTextAt(draw, font, 16.0f, s, ImVec2(dp0.x + 14.0f * s, dp0.y + dh * 0.5f),
                   hov_o ? ColBright() : ColPlain(), orig_label, lp_w - 40.0f * s);
        const float cx = dp1.x - 18.0f * s, cy = dp0.y + dh * 0.5f;
        draw->AddTriangleFilled(ImVec2(cx - 5.0f * s, cy - 3.0f * s),
                                ImVec2(cx + 5.0f * s, cy - 3.0f * s),
                                ImVec2(cx, cy + 4.0f * s), ColGold(0.92f));
        if (open_o) {
            ImGui::OpenPopup("##gr_origin_popup");
        }
        ImGui::SetNextWindowPos(ImVec2(dp0.x, dp1.y + 2.0f * s));
        ImGui::SetNextWindowSize(ImVec2(lp_w, 0.0f));
        {
            ScopedGrimoireStyle st(s);
            ImGui::PushFont(font, 16.0f * FontRatio(s));
            if (ImGui::BeginPopup("##gr_origin_popup")) {
                for (int i = 0; i < int(BbRespec::kOriginCount); ++i) {
                    const auto& oi = catalog.origins[std::size_t(i)];
                    char row_lbl[224];
                    std::snprintf(row_lbl, sizeof(row_lbl), "%s (BL %d | %d/%d/%d/%d/%d/%d)##o%d",
                                  is_ru ? oi.name_ru.c_str() : oi.name_en.c_str(),
                                  oi.base_level, oi.base_stats[0], oi.base_stats[1], oi.base_stats[2],
                                  oi.base_stats[3], oi.base_stats[4], oi.base_stats[5], i);
                    if (ImGui::Selectable(row_lbl, i == g.respec_origin)) {
                        g.respec_origin = i;
                        for (std::size_t k = 0; k < BbRespec::StatCount; ++k) {
                            g.respec_stats[k] = std::max(g.respec_stats[k], oi.base_stats[k]);
                        }
                        BbUiSfx::Play(BbUiSfx::Sound::Select);
                    }
                }
                ImGui::EndPopup();
            }
            ImGui::PopFont();
        }
        y += dh + 16.0f * s;
    }

    // 6 Attribute Rows with EXACT official MENU_Icon_06001 icons!
    struct StatRowDef {
        Piece icon;
        const char* en;
        const char* ru;
    };
    static constexpr StatRowDef kStats[BbRespec::StatCount] = {
        {Piece::StatVit, "Vitality",   "Живучесть"},
        {Piece::StatEnd, "Endurance",  "Выносливость"},
        {Piece::StatStr, "Strength",   "Сила"},
        {Piece::StatSkl, "Skill",      "Ловкость"},
        {Piece::StatBlt, "Bloodtinge", "Оттенок крови"},
        {Piece::StatArc, "Arcane",     "Тайна"},
    };

    const float util_h = 42.0f * s;
    const float avail_stats_h = (y_bot - util_h - 14.0f * s) - y;
    const float row_gap = 7.0f * s;
    const float row_h = std::clamp((avail_stats_h - 5.0f * row_gap) / 6.0f, 46.0f * s, 60.0f * s);

    for (std::size_t i = 0; i < BbRespec::StatCount; ++i) {
        const ImVec2 rp0(lp_x0, y), rp1(lp_x1, y + row_h);
        const ImVec2 mp = ImGui::GetIO().MousePos;
        const bool row_hov = editable && (mp.x >= rp0.x && mp.x <= rp1.x && mp.y >= rp0.y && mp.y <= rp1.y);
        if (row_hov) {
            DrawRowSelectedAligned(draw, rp0, rp1, s, false);
        } else {
            DrawNineSlice(draw, Piece::RowNormal, rp0, rp1, 14.0f, 10.0f * s, 0.82f);
        }

        const float ic_sz = std::min(36.0f * s, row_h - 14.0f * s);
        const ImVec2 ip0(rp0.x + 12.0f * s, rp0.y + (row_h - ic_sz) * 0.5f);
        DrawPiece(draw, kStats[i].icon, ip0, ImVec2(ip0.x + ic_sz, ip0.y + ic_sz), 0.98f);

        const float cy = rp0.y + row_h * 0.5f;
        DrawTextAt(draw, font, 19.0f, s, ImVec2(ip0.x + ic_sz + 12.0f * s, cy),
                   row_hov ? ColBright() : ColPlain(), T(kStats[i].en, kStats[i].ru), 132.0f * s);

        const int base_v = cur_origin.base_stats[i];
        int& cur_v = g.respec_stats[i];
        cur_v = std::clamp(cur_v, base_v, BbRespec::kMaxStatValue);

        char base_buf[16];
        std::snprintf(base_buf, sizeof(base_buf), "[%2d]", base_v);
        DrawTextAt(draw, font, 14.0f, s, ImVec2(rp0.x + 196.0f * s, cy), ColDim(0.90f), base_buf);

        // Clean borderless-halo inset buttons (-10, -, +, +10) — ZERO dark cutout inside focused row!
        const float bh = 28.0f * s;
        const float by0 = cy - bh * 0.5f;
        const float by1 = cy + bh * 0.5f;
        const float w10 = 40.0f * s;
        const float w1  = 28.0f * s;
        const float bgap = 5.0f * s;
        const float bx = rp0.x + 238.0f * s;

        auto step_btn = [&](const char* suf, float x0, float bw, const char* lbl, int delta) {
            char bid[48];
            std::snprintf(bid, sizeof(bid), "##gr_st_%zu_%s", i, suf);
            const ImVec2 bp0(x0, by0), bp1(x0 + bw, by1);
            bool bhov = false;
            const bool can_step = editable && ((delta < 0 && cur_v > base_v) ||
                                               (delta > 0 && cur_v < BbRespec::kMaxStatValue));
            if (HitBox(bid, bp0, bp1, bhov, can_step)) {
                cur_v = std::clamp(cur_v + delta, base_v, BbRespec::kMaxStatValue);
            }
            DrawInsetPill(draw, bp0, bp1, lbl, bhov || (row_hov && can_step), font,
                          (bw > 32.0f * s) ? 13.5f : 15.5f, s,
                          can_step ? (bhov ? ColBright() : ColPlain()) : ColDim(0.45f));
        };

        step_btn("m10", bx, w10, "-10", -10);
        step_btn("m1",  bx + w10 + bgap, w1, "-", -1);

        // Interactive Metallic Slider
        const float sl_x = bx + w10 + w1 + bgap * 2.0f + 8.0f * s;
        const float right_cluster = w1 + w10 + bgap + 52.0f * s + 54.0f * s;
        const float sl_w = std::max(80.0f * s, (rp1.x - right_cluster) - sl_x - 10.0f * s);
        char sid[32];
        std::snprintf(sid, sizeof(sid), "##gr_sl_%zu", i);
        InteractiveMetallicSliderInt(sid, draw, ImVec2(sl_x, cy - 13.0f * s), sl_w, cur_v, base_v,
                                     BbRespec::kMaxStatValue, s, editable);

        // Value readout
        char vbuf[16];
        std::snprintf(vbuf, sizeof(vbuf), "%d", cur_v);
        const float val_cx = sl_x + sl_w + 26.0f * s;
        DrawTextAt(draw, font, 20.0f, s, ImVec2(val_cx, cy), row_hov ? ColBright() : ColPlain(),
                   vbuf, 0.0f, false, true);

        const float px = val_cx + 24.0f * s;
        step_btn("p1",  px, w1, "+", +1);
        step_btn("p10", px + w1 + bgap, w10, "+10", +10);

        // Delta vs live stat
        const int diff = snap.in_world ? (cur_v - snap.stats[i]) : (cur_v - base_v);
        char dbuf[16];
        if (diff > 0) std::snprintf(dbuf, sizeof(dbuf), "+%d", diff);
        else if (diff < 0) std::snprintf(dbuf, sizeof(dbuf), "%d", diff);
        else std::snprintf(dbuf, sizeof(dbuf), "-");
        const ImU32 dcol = diff > 0 ? ColOnlineDot() : (diff < 0 ? ColCrimson() : ColDim(0.75f));
        DrawTextAt(draw, font, 15.5f, s, ImVec2(rp1.x - 12.0f * s, cy), dcol, dbuf, 0.0f, true);

        y += row_h + row_gap;
    }

    // Bottom Utility Buttons (Reset / Max All 99 / Revert)
    {
        const float by0 = y_bot - util_h;
        const float gap = 10.0f * s;
        const float bw = (lp_w - 2.0f * gap) / 3.0f;

        bool h0 = false, h1 = false, h2 = false;
        const ImVec2 u0(lp_x0, by0), u1(lp_x0 + bw, y_bot);
        if (HitBox("##gr_respec_reset", u0, u1, h0, editable)) {
            g.respec_stats = cur_origin.base_stats;
        }
        DrawButtonVisual(draw, u0, u1, T("Reset to Base", "Сброс к классу"), Piece::Count,
                         false, h0, editable, s, font, 16.0f);

        const ImVec2 v0(u1.x + gap, by0), v1(u1.x + gap + bw, y_bot);
        if (HitBox("##gr_respec_max99", v0, v1, h1, editable)) {
            g.respec_mode = BbRespec::Mode::FreeEdit;
            g.respec_stats.fill(BbRespec::kMaxStatValue);
        }
        DrawButtonVisual(draw, v0, v1, T("Max All (99)", "Всё по 99"), Piece::Count,
                         false, h1, editable, s, font, 16.0f);

        const ImVec2 w0(v1.x + gap, by0), w1(lp_x1, y_bot);
        if (HitBox("##gr_respec_revert", w0, w1, h2, editable)) {
            g.respec_origin = std::clamp(int(snap.origin), 0, int(BbRespec::kOriginCount) - 1);
            g.respec_stats = snap.stats;
        }
        DrawButtonVisual(draw, w0, w1, T("Revert", "Откатить"), Piece::Count,
                         false, h2, editable, s, font, 16.0f);
    }

    // ---- RIGHT PAGE: ORIGIN CARD, STATUS LEDGER & APPLY RESPEC ----
    DrawSectionHeader(draw, font, rp_x0, rp_x1, y_top + 10.0f * s, s,
                      T("Hunter Status & Respec Ledger", "Статус охотника и расчёт"));

    const BbRespec::RespecPlan plan = BbRespec::EvaluatePlan(
        catalog, g.respec_mode, snap.in_world ? snap.level : cur_origin.base_level,
        snap.in_world ? snap.echoes : 0, std::uint8_t(g.respec_origin), g.respec_stats);

    // Origin Lore Card
    float ry = y_top + 46.0f * s;
    const float card_h = 114.0f * s;
    DrawRuledJournalBox(draw, ImVec2(rp_x0, ry), ImVec2(rp_x1, ry + card_h), 0.0f);
    DrawNineSlice(draw, Piece::GothicCard, ImVec2(rp_x0, ry), ImVec2(rp_x1, ry + card_h),
                  28.0f, 22.0f * s, 0.26f);
    {
        const float s_sz = 72.0f * s;
        const ImVec2 sp0(rp_x0 + 18.0f * s, ry + (card_h - s_sz) * 0.5f);
        DrawPiece(draw, Piece::SlotSel, sp0, ImVec2(sp0.x + s_sz, sp0.y + s_sz), 0.96f);
        DrawPiece(draw, Piece::IconHunterSilhouette,
                  ImVec2(sp0.x + 7.0f * s, sp0.y + 7.0f * s),
                  ImVec2(sp0.x + s_sz - 7.0f * s, sp0.y + s_sz - 7.0f * s), 0.96f);

        const float tx = sp0.x + s_sz + 18.0f * s;
        const float max_tw = (rp_x1 - 18.0f * s) - tx;
        DrawTextAt(draw, font, 23.0f, s, ImVec2(tx, ry + 28.0f * s), ColBright(),
                   is_ru ? cur_origin.name_ru.c_str() : cur_origin.name_en.c_str(), max_tw);
        char sub_buf[128];
        std::snprintf(sub_buf, sizeof(sub_buf),
                      T("Base Blood Level %d  |  %s", "Базовый уровень %d  |  %s"),
                      cur_origin.base_level,
                      g.respec_mode == BbRespec::Mode::FreeEdit
                          ? T("Sandbox Free Edit", "Свободный режим")
                          : T("Honest Echoes Curve", "Честная кривая отголосков"));
        DrawTextAt(draw, font, 14.5f, s, ImVec2(tx, ry + 56.0f * s), ColGold(0.95f), sub_buf, max_tw);
        const std::string& desc = is_ru ? cur_origin.desc_ru : cur_origin.desc_en;
        DrawTextAt(draw, font, 14.0f, s, ImVec2(tx, ry + 84.0f * s), ColDim(0.92f),
                   desc.empty() ? T("A hunter of Yharnam.", "Охотник Ярнама.") : desc.c_str(), max_tw);
    }
    ry += card_h + 18.0f * s;

    // Ruled Derived Status Comparison Table (Official MENU_Icon_06001 icons!)
    const float lrow_h = 54.0f * s;
    const float ledger_h = lrow_h * 5.0f;
    DrawRuledJournalBox(draw, ImVec2(rp_x0, ry), ImVec2(rp_x1, ry + ledger_h), lrow_h);
    DrawNineSlice(draw, Piece::GothicCard, ImVec2(rp_x0, ry), ImVec2(rp_x1, ry + ledger_h),
                  28.0f, 22.0f * s, 0.22f);

    const int cur_bl = snap.in_world ? snap.level : cur_origin.base_level;
    const int cur_hp = snap.in_world ? snap.base_max_hp
                                     : BbRespec::ComputeBaseMaxHp(cur_origin.base_stats[0], catalog.hp_graph);
    const int cur_st = snap.in_world ? snap.base_max_stamina
                                     : BbRespec::ComputeBaseMaxStamina(cur_origin.base_stats[1]);
    const std::int64_t cur_ec = snap.in_world ? snap.echoes : 0;
    const std::int64_t new_ec =
        (g.respec_mode == BbRespec::Mode::FreeEdit) ? cur_ec : std::max<std::int64_t>(0, cur_ec + plan.echo_delta);

    struct LedgerItem {
        Piece icon;
        std::string label;
        std::string old_s;
        std::string new_s;
        std::string diff_s;
        ImU32 dcol;
    };
    std::array<LedgerItem, 5> rows{};
    rows[0] = {Piece::StatBl, T("Blood Level", "Уровень"),
               std::to_string(cur_bl), std::to_string(plan.new_level),
               plan.new_level == cur_bl ? std::string(T("Same", "Тот же"))
                                        : (plan.new_level > cur_bl ? ("+" + std::to_string(plan.new_level - cur_bl) + " BL")
                                                                   : (std::to_string(plan.new_level - cur_bl) + " BL")),
               plan.new_level == cur_bl ? ColDim() : ColRgba(162, 196, 232, 255)};
    rows[1] = {Piece::StatHp, T("Base Max HP", "Базовое ОЗ"),
               std::to_string(cur_hp), std::to_string(plan.preview_base_hp),
               plan.preview_base_hp == cur_hp ? std::string(T("Unchanged", "Без изм."))
                                              : ((plan.preview_base_hp > cur_hp ? "+" : "") +
                                                 std::to_string(plan.preview_base_hp - cur_hp)),
               plan.preview_base_hp > cur_hp ? ColOnlineDot()
                                             : (plan.preview_base_hp < cur_hp ? ColCrimson() : ColDim())};
    rows[2] = {Piece::StatStam, T("Base Max Stamina", "Выносливость"),
               std::to_string(cur_st), std::to_string(plan.preview_base_stamina),
               plan.preview_base_stamina == cur_st ? std::string(T("Unchanged", "Без изм."))
                                                   : ((plan.preview_base_stamina > cur_st ? "+" : "") +
                                                      std::to_string(plan.preview_base_stamina - cur_st)),
               plan.preview_base_stamina > cur_st ? ColOnlineDot()
                                                  : (plan.preview_base_stamina < cur_st ? ColCrimson() : ColDim())};
    rows[3] = {Piece::StatEchoes, T("Blood Echoes", "Отголоски крови"),
               FormatIntWithCommas(cur_ec), FormatIntWithCommas(new_ec),
               g.respec_mode == BbRespec::Mode::FreeEdit
                   ? std::string(T("0 Cost (Free)", "Бесплатно"))
                   : (plan.echo_delta > 0 ? ("+" + FormatIntWithCommas(plan.echo_delta))
                                          : (plan.echo_delta < 0 ? FormatIntWithCommas(plan.echo_delta)
                                                                 : std::string("0"))),
               g.respec_mode == BbRespec::Mode::FreeEdit
                   ? ColGold()
                   : (plan.echo_delta > 0 ? ColOnlineDot() : (plan.echo_delta < 0 ? ColCrimson() : ColDim()))};
    rows[4] = {Piece::StatEchoes, T("Respec Status", "Статус респека"),
               snap.online_blocked ? T("Online Co-op", "Онлайн") : (snap.in_world ? T("Offline", "Офлайн") : T("Title", "Меню")),
               plan.valid ? T("Ready", "Готово") : T("Blocked", "Недоступно"),
               !snap.in_world ? T("Load a Save", "Загрузите игру")
                              : (snap.online_blocked ? T("Offline Only", "Только офлайн")
                                                     : (plan.valid ? T("Valid", "Корректно")
                                                                   : (is_ru ? plan.error_ru : plan.error_en))),
               (editable && plan.valid) ? ColOnlineDot() : ColCrimson()};

    for (std::size_t i = 0; i < rows.size(); ++i) {
        const float rcy = ry + (float(i) + 0.5f) * lrow_h;
        const float ic_sz = 30.0f * s;
        DrawPiece(draw, rows[i].icon, ImVec2(rp_x0 + 16.0f * s, rcy - ic_sz * 0.5f),
                  ImVec2(rp_x0 + 16.0f * s + ic_sz, rcy + ic_sz * 0.5f), 0.98f);
        DrawTextAt(draw, font, 18.0f, s, ImVec2(rp_x0 + 58.0f * s, rcy), ColPlain(), rows[i].label.c_str(), 210.0f * s);
        DrawTextAt(draw, font, 17.0f, s, ImVec2(rp_x0 + 420.0f * s, rcy), ColDim(), rows[i].old_s.c_str(), 0.0f, true);
        DrawTextAt(draw, font, 16.0f, s, ImVec2(rp_x0 + 444.0f * s, rcy), ColGold(), "->", 0.0f, false, true);
        DrawTextAt(draw, font, 18.0f, s, ImVec2(rp_x0 + 468.0f * s, rcy),
                   rows[i].dcol != ColDim() ? ColBright() : ColPlain(), rows[i].new_s.c_str(), 125.0f * s);
        DrawTextAt(draw, font, 15.0f, s, ImVec2(rp_x1 - 16.0f * s, rcy), rows[i].dcol, rows[i].diff_s.c_str(),
                   175.0f * s, true);
    }
    ry += ledger_h + 26.0f * s;

    // Strictly 1:1 unstretched ornate divider
    DrawOrnateDivider(draw, rp_x0, rp_x1, ry, s, false, 0.88f);
    ry += 30.0f * s;

    // Grand Gold-Halo APPLY RESPEC CTA
    const bool can_apply = editable && plan.valid;
    const float cta_w = std::min(520.0f * s, rp_w - 40.0f * s);
    const float cta_h = 54.0f * s;
    const ImVec2 cp0(rp_x0 + (rp_w - cta_w) * 0.5f, ry);
    const ImVec2 cp1(cp0.x + cta_w, cp0.y + cta_h);
    bool hov_apply = false;
    if (HitBox("##gr_apply_respec", cp0, cp1, hov_apply, can_apply, BbUiSfx::Sound::Confirm)) {
        if (BbRespec::QueueApplyRespec(g.respec_mode, std::uint8_t(g.respec_origin), g.respec_stats)) {
            if (cb.show_toast) {
                cb.show_toast(T("Respec applied", "Респек применён"), 2.5f);
            }
        }
    }
    if (can_apply) {
        DrawRowSelectedAligned(draw, cp0, cp1, s, true, false, hov_apply ? 1.0f : 0.94f);
    } else {
        DrawNineSlice(draw, Piece::RowNormal, cp0, cp1, 14.0f, 10.0f * s, 0.48f);
    }
    DrawTextAt(draw, font, 22.0f, s, ImVec2(cp0.x + cta_w * 0.5f, cp0.y + cta_h * 0.5f),
               can_apply ? ColBright() : ColDim(0.65f),
               T("APPLY RESPEC", "ПРИМЕНИТЬ РЕСПЕК"), cta_w - 20.0f * s, false, true);

    const std::string& msg = is_ru ? snap.last_message_ru : snap.last_message_en;
    if (!msg.empty()) {
        DrawTextAt(draw, font, 15.5f, s, ImVec2(rp_x0 + rp_w * 0.5f, cp1.y + 24.0f * s),
                   snap.last_error ? ColCrimson() : ColOnlineDot(), msg.c_str(), rp_w - 16.0f * s, false, true);
    } else {
        DrawTextAt(draw, font, 14.0f, s, ImVec2(rp_x0 + rp_w * 0.5f, cp1.y + 24.0f * s), ColDim(0.85f),
                   T("Recalculates HP, Stamina, scaling & defenses natively via game engine.",
                     "Пересчитывает ОЗ, выносливость, скейлинг и защиту нативно через движок."),
                   rp_w - 16.0f * s, false, true);
    }
}

// =============================================================================
// TAB 5: CHEATS (Native 2-Page Spread — Lit/Unlit Lantern Toggles!)
// =============================================================================
// TAB 5: TRAVEL (Instant Loading-Screen Warp to Hunter's Dream & All 44 Lamps)
// =============================================================================
void DrawTravelNative(ImDrawList* draw, const GrimoireLayout& l, ImFont* font, float y_top,
                      float y_bot, const Callbacks& cb) {
    const float s = l.scale;
    const bool is_ru = (BbSettings::Get().menu_language == BbSettings::MenuLanguage::Russian);
    BbCheats::RequestStatusRefresh();
    const BbCheats::Status st = BbCheats::GetStatus();
    const bool can_warp = st.hooks_ready && st.in_world && !st.online_blocked;

    const float lp_x0 = l.left_x0, lp_x1 = l.left_x1;
    const float rp_x0 = l.right_x0, rp_x1 = l.right_x1, rp_w = rp_x1 - rp_x0;

    auto trigger_warp = [&](std::int32_t bonfire_id, const char* name_en, const char* name_ru) {
        if (!can_warp) {
            return;
        }
        if (BbCheats::QueueWarpToLamp(bonfire_id)) {
            BbUiSfx::Play(BbUiSfx::Sound::Confirm);
            if (cb.show_toast) {
                char toast[192];
                std::snprintf(toast, sizeof(toast),
                              T("Warping to %s...", "Перемещение: %s..."),
                              is_ru ? name_ru : name_en);
                cb.show_toast(toast, 2.5f);
            }
            if (cb.close_menu) {
                cb.close_menu();
            }
        }
    };

    // Count lit lamps per headstone from genuine save-file EventFlags.
    int total_lit = 0;
    std::array<int, 5> hs_lit{};
    std::array<int, 5> hs_total{};
    for (std::size_t i = 0; i < BbLampBonfire::kLamps.size(); ++i) {
        const std::size_t hs = BbLampBonfire::kLamps[i].headstone;
        if (hs < hs_total.size()) {
            ++hs_total[hs];
            if ((st.unlocked_lamp_mask & (1ull << i)) != 0ull) {
                ++hs_lit[hs];
                ++total_lit;
            }
        }
    }

    // ---- LEFT PAGE: EMERGENCY HUNTER'S DREAM + HEADSTONE CATEGORIES ----
    const char* badge = st.online_blocked
                            ? T("BLOCKED IN ONLINE CO-OP", "ОТКЛЮЧЕНО В ОНЛАЙНЕ")
                            : (!st.in_world ? T("LOAD A SAVE TO ENABLE", "ЗАГРУЗИТЕ СОХРАНЕНИЕ")
                                            : T("INSTANT WARP - OFFLINE", "МГНОВЕННЫЙ ПЕРЕХОД"));
    DrawSectionHeader(draw, font, lp_x0, lp_x1, y_top + 10.0f * s, s,
                      T("Awakening Headstones", "Надгробия пробуждения"), badge,
                      can_warp ? ColOnlineDot() : ColCrimson());

    float y = y_top + 48.0f * s;

    // 1-Click Emergency Return to Hunter's Dream Card
    {
        const float dream_h = 62.0f * s;
        const ImVec2 dp0(lp_x0, y), dp1(lp_x1, y + dream_h);
        bool hov_d = false;
        if (HitBox("##gr_travel_dream", dp0, dp1, hov_d, can_warp, BbUiSfx::Sound::Confirm)) {
            trigger_warp(BbLampBonfire::kDreamDefaultBonfireId, "Hunter's Dream", "Сон Охотника");
        }
        if (hov_d) {
            DrawRowSelectedAligned(draw, dp0, dp1, s, true);
        } else {
            DrawNineSlice(draw, Piece::RowNormal, dp0, dp1, 14.0f, 10.0f * s, can_warp ? 0.94f : 0.48f);
            draw->AddRect(ImVec2(dp0.x + 1.0f, dp0.y + 1.0f), ImVec2(dp1.x - 1.0f, dp1.y - 1.0f),
                          ColRgba(218, 192, 136, can_warp ? 132 : 45), 0.0f, 0, 1.0f);
        }
        const float ic_sz = 38.0f * s;
        DrawPiece(draw, Piece::IconHuntersMark,
                  ImVec2(dp0.x + 12.0f * s, dp0.y + (dream_h - ic_sz) * 0.5f),
                  ImVec2(dp0.x + 12.0f * s + ic_sz, dp0.y + (dream_h + ic_sz) * 0.5f),
                  can_warp ? 0.98f : 0.45f);
        const float tx = dp0.x + 12.0f * s + ic_sz + 12.0f * s;
        const float max_tw = (dp1.x - 114.0f * s) - tx;
        DrawTextAt(draw, font, 19.0f, s, ImVec2(tx, dp0.y + dream_h * 0.34f),
                   can_warp ? (hov_d ? ColBright() : ColGold()) : ColDim(0.65f),
                   T("Hunter's Dream", "Сон Охотника"), max_tw);
        DrawTextAt(draw, font, 13.0f, s, ImVec2(tx, dp0.y + dream_h * 0.72f),
                   ColDim(0.92f),
                   T("Instant 1-click escape (unstuck / safe hub)",
                     "Аварийный выход в 1 клик (если застряли)"), max_tw);
        DrawInsetPill(draw, ImVec2(dp1.x - 102.0f * s, dp0.y + (dream_h - 30.0f * s) * 0.5f),
                      ImVec2(dp1.x - 12.0f * s, dp0.y + (dream_h + 30.0f * s) * 0.5f),
                      T("Warp", "Перейти"), hov_d, font, 14.5f, s,
                      can_warp ? ColGold() : ColDim());
        y += dream_h + 10.0f * s;
    }

    DrawOrnateDivider(draw, lp_x0, lp_x1, y, s, 0.55f);
    y += 10.0f * s;

    // 6 Headstone Filter Rows: All (44) + 5 Awakening Headstones
    struct HsRow {
        int id;
        const char* en;
        const char* ru;
        int lit;
        int total;
    };
    const std::array<HsRow, 6> hs_rows = {{
        {-1, "All Lamps", "Все лампы", total_lit, int(BbLampBonfire::kLamps.size())},
        {0,  BbLampBonfire::kHeadstones[0].name_en, BbLampBonfire::kHeadstones[0].name_ru, hs_lit[0], hs_total[0]},
        {1,  BbLampBonfire::kHeadstones[1].name_en, BbLampBonfire::kHeadstones[1].name_ru, hs_lit[1], hs_total[1]},
        {2,  BbLampBonfire::kHeadstones[2].name_en, BbLampBonfire::kHeadstones[2].name_ru, hs_lit[2], hs_total[2]},
        {3,  BbLampBonfire::kHeadstones[3].name_en, BbLampBonfire::kHeadstones[3].name_ru, hs_lit[3], hs_total[3]},
        {4,  BbLampBonfire::kHeadstones[4].name_en, BbLampBonfire::kHeadstones[4].name_ru, hs_lit[4], hs_total[4]},
    }};

    const float hs_h = 42.0f * s;
    const float hs_gap = 5.0f * s;
    for (const auto& r : hs_rows) {
        const ImVec2 p0(lp_x0, y), p1(lp_x1, y + hs_h);
        const bool active = (g.travel_headstone == r.id);
        bool hov = false;
        char hid[32];
        std::snprintf(hid, sizeof(hid), "##gr_tr_hs_%d", r.id + 1);
        if (HitBox(hid, p0, p1, hov)) {
            g.travel_headstone = r.id;
        }
        if (active) {
            DrawRowSelectedAligned(draw, p0, p1, s, true);
        } else if (hov) {
            DrawRowSelectedAligned(draw, p0, p1, s, false, false, 0.72f);
        } else {
            DrawNineSlice(draw, Piece::RowNormal, p0, p1, 14.0f, 10.0f * s, 0.84f);
        }
        const float ic_sz = 26.0f * s;
        DrawPiece(draw, (r.lit > 0) ? Piece::IconLampLit : Piece::IconLampUnlit,
                  ImVec2(p0.x + 11.0f * s, p0.y + (hs_h - ic_sz) * 0.5f),
                  ImVec2(p0.x + 11.0f * s + ic_sz, p0.y + (hs_h + ic_sz) * 0.5f),
                  (active || hov) ? 1.0f : 0.86f);
        const float tx = p0.x + 11.0f * s + ic_sz + 10.0f * s;
        const float max_tw = (p1.x - 90.0f * s) - tx;
        DrawTextAt(draw, font, 16.5f, s, ImVec2(tx, p0.y + hs_h * 0.5f),
                   active ? ColBright() : (hov ? ColPlain() : ColPlain(0.88f)),
                   T(r.en, r.ru), max_tw);
        char cnt[24];
        if (st.in_world) {
            std::snprintf(cnt, sizeof(cnt), "%d / %d", r.lit, r.total);
        } else {
            std::snprintf(cnt, sizeof(cnt), "%d", r.total);
        }
        DrawInsetPill(draw, ImVec2(p1.x - 80.0f * s, p0.y + (hs_h - 24.0f * s) * 0.5f),
                      ImVec2(p1.x - 10.0f * s, p0.y + (hs_h + 24.0f * s) * 0.5f),
                      cnt, active, font, 13.5f, s,
                      (r.lit > 0 && st.in_world) ? ColOnlineDot() : ColDim());
        y += hs_h + hs_gap;
    }

    y += 4.0f * s;
    // Lit-only filter toggle row
    {
        const float row_h = 42.0f * s;
        const ImVec2 p0(lp_x0, y), p1(lp_x1, y + row_h);
        bool hov = false;
        if (HitBox("##gr_tr_lit_only", p0, p1, hov)) {
            g.travel_lit_only = !g.travel_lit_only;
        }
        if (hov) {
            DrawRowSelectedAligned(draw, p0, p1, s, false);
        } else {
            DrawNineSlice(draw, Piece::RowNormal, p0, p1, 14.0f, 10.0f * s, 0.84f);
        }
        const float tx = p0.x + 14.0f * s;
        const float max_tw = (p1.x - 98.0f * s) - tx;
        DrawTextAt(draw, font, 15.5f, s, ImVec2(tx, p0.y + row_h * 0.34f),
                   (hov || g.travel_lit_only) ? ColBright() : ColPlain(),
                   T("Show Lit Lamps Only", "Только открытые лампы"), max_tw);
        DrawTextAt(draw, font, 12.0f, s, ImVec2(tx, p0.y + row_h * 0.72f),
                   ColDim(0.88f),
                   T("OFF = all 44 lamps accessible (even unlit)", "ВЫКЛ = доступны все 44 лампы (вкл. неоткрытые)"), max_tw);
        DrawInsetPill(draw, ImVec2(p1.x - 84.0f * s, p0.y + (row_h - 24.0f * s) * 0.5f),
                      ImVec2(p1.x - 10.0f * s, p0.y + (row_h + 24.0f * s) * 0.5f),
                      g.travel_lit_only ? T("ON", "ВКЛ") : T("OFF", "ВЫКЛ"), g.travel_lit_only,
                      font, 13.5f, s, g.travel_lit_only ? ColOnlineDot() : ColDim());
        y += row_h + 10.0f * s;
    }

    // ---- COORDINATE TELEPORT (EXACT POS + CAMERA YAW/PITCH) ----
    if (y + 180.0f * s <= y_bot) {
        DrawOrnateDivider(draw, lp_x0, lp_x1, y, s, 0.55f);
        y += 10.0f * s;

        struct MapOpt {
            std::uint32_t packed;
            const char* code;
            const char* name_en;
            const char* name_ru;
        };
        static constexpr std::array<MapOpt, 17> kMapOpts{{
            {0x00000000u, "Current", "Current Map",               "Текущая карта"},
            {0x15000000u, "m21_00",  "Hunter's Dream",            "Сон Охотника"},
            {0x15010000u, "m21_01",  "Old Workshop",              "Мастерская"},
            {0x16000000u, "m22_00",  "Hemwick Charnel Lane",      "Хемвик"},
            {0x17000000u, "m23_00",  "Old Yharnam",               "Старый Ярнам"},
            {0x18000000u, "m24_00",  "Cathedral Ward",            "Соборный округ"},
            {0x18010000u, "m24_01",  "Central Yharnam",           "Центр. Ярнам"},
            {0x18020000u, "m24_02",  "Upper Cathedral Ward",      "Верх. Соборный"},
            {0x19000000u, "m25_00",  "Cainhurst Castle",          "Кейнхёрст"},
            {0x1A000000u, "m26_00",  "Nightmare of Mensis",       "Кошмар Менсиса"},
            {0x1B000000u, "m27_00",  "Forbidden Woods",           "Запретный лес"},
            {0x1C000000u, "m28_00",  "Yahar'gul",                 "Яаарг'ул"},
            {0x20000000u, "m32_00",  "Byrgenwerth / Lake",        "Бюргенверт"},
            {0x21000000u, "m33_00",  "Nightmare Frontier",        "Граница кошмара"},
            {0x22000000u, "m34_00",  "Hunter's Nightmare (DLC)",  "Кошмар охотника"},
            {0x23000000u, "m35_00",  "Research Hall (DLC)",       "Зал исследований"},
            {0x24000000u, "m36_00",  "Fishing Hamlet (DLC)",      "Рыбацкая деревня"},
        }};

        if (!g.travel_coord_init && st.has_pos) {
            g.travel_coord_x = st.current_pos[0];
            g.travel_coord_y = st.current_pos[1];
            g.travel_coord_z = st.current_pos[2];
            if (st.has_cam) {
                g.travel_coord_yaw = st.current_cam_yaw_deg;
                g.travel_coord_pitch = st.current_cam_pitch_deg;
                g.travel_coord_set_cam = true;
            }
            if (st.has_char_rot) {
                g.travel_coord_rot = st.current_char_rot_deg;
                g.travel_coord_set_rot = true;
            }
            g.travel_coord_init = true;
        }

        auto apply_gr_parsed = [&](const char* txt) -> bool {
            BbCheats::TeleportTarget parsed{};
            if (!BbCheats::ParseTeleportInput(txt, parsed)) {
                return false;
            }
            g.travel_coord_x = parsed.x;
            g.travel_coord_y = parsed.y;
            g.travel_coord_z = parsed.z;
            if (parsed.has_cam) {
                g.travel_coord_yaw = parsed.cam_yaw_deg;
                g.travel_coord_pitch = parsed.cam_pitch_deg;
                g.travel_coord_set_cam = true;
            } else {
                g.travel_coord_set_cam = false;
            }
            if (parsed.has_char_rot) {
                g.travel_coord_rot = parsed.char_rot_deg;
                g.travel_coord_set_rot = true;
            } else {
                g.travel_coord_set_rot = false;
            }
            g.travel_coord_map_idx = 0;
            if (parsed.has_map) {
                for (int k = 1; k < int(kMapOpts.size()); ++k) {
                    if (kMapOpts[std::size_t(k)].packed == parsed.packed_map) {
                        g.travel_coord_map_idx = k;
                        break;
                    }
                }
            }
            return true;
        };

        // Header row: title + Copy / Use pills
        const float lp_w = lp_x1 - lp_x0;
        const float hdr_h = 26.0f * s;
        char cur_loc[224]{};
        if (st.in_world && st.has_pos) {
            const std::uint32_t area = (st.current_packed_map >> 24) & 0xFFu;
            const std::uint32_t blk = (st.current_packed_map >> 16) & 0xFFu;
            if (st.has_cam && st.has_char_rot) {
                std::snprintf(
                    cur_loc, sizeof(cur_loc),
                    "[m%02u_%02u] | Pos=(%.2f, %.2f, %.2f) Cam=(yaw=%.2f, pitch=%+.2f, rot=%.2f)",
                    area, blk, st.current_pos[0], st.current_pos[1], st.current_pos[2],
                    st.current_cam_yaw_deg, st.current_cam_pitch_deg, st.current_char_rot_deg);
            } else if (st.has_cam) {
                std::snprintf(cur_loc, sizeof(cur_loc),
                              "[m%02u_%02u] | Pos=(%.2f, %.2f, %.2f) Cam=(yaw=%.2f, pitch=%+.2f)",
                              area, blk, st.current_pos[0], st.current_pos[1], st.current_pos[2],
                              st.current_cam_yaw_deg, st.current_cam_pitch_deg);
            } else {
                std::snprintf(cur_loc, sizeof(cur_loc), "[m%02u_%02u] | Pos=(%.2f, %.2f, %.2f)",
                              area, blk, st.current_pos[0], st.current_pos[1], st.current_pos[2]);
            }
        }
        const float pill_w = 72.0f * s;
        DrawTextAt(draw, font, 16.0f, s, ImVec2(lp_x0 + 2.0f * s, y + hdr_h * 0.5f), ColGold(),
                   T("Coordinate Teleport", "Телепорт по координатам"),
                   lp_w - 2.0f * pill_w - 18.0f * s);
        {
            const ImVec2 up0(lp_x1 - pill_w, y + 1.0f * s), up1(lp_x1, y + hdr_h - 1.0f * s);
            const ImVec2 cp0(up0.x - pill_w - 6.0f * s, y + 1.0f * s);
            const ImVec2 cp1(up0.x - 6.0f * s, y + hdr_h - 1.0f * s);
            bool hov_c = false, hov_u = false;
            const bool has_cur = (st.in_world && st.has_pos);
            if (HitBox("##gr_tr_copy", cp0, cp1, hov_c, has_cur)) {
                SDL_SetClipboardText(cur_loc);
                ImGui::SetClipboardText(cur_loc);
                if (cb.show_toast) {
                    cb.show_toast(T("Copied [Loc] position & camera angle.",
                                    "Координаты и угол камеры [Loc] скопированы."),
                                  1.8f);
                }
            }
            if (HitBox("##gr_tr_use", up0, up1, hov_u, has_cur)) {
                g.travel_coord_x = st.current_pos[0];
                g.travel_coord_y = st.current_pos[1];
                g.travel_coord_z = st.current_pos[2];
                if (st.has_cam) {
                    g.travel_coord_yaw = st.current_cam_yaw_deg;
                    g.travel_coord_pitch = st.current_cam_pitch_deg;
                    g.travel_coord_set_cam = true;
                }
                if (st.has_char_rot) {
                    g.travel_coord_rot = st.current_char_rot_deg;
                    g.travel_coord_set_rot = true;
                } else {
                    g.travel_coord_set_rot = false;
                }
                g.travel_coord_map_idx = 0;
                g.travel_coord_paste[0] = '\0';
            }
            DrawInsetPill(draw, cp0, cp1, T("Copy", "Копир."), hov_c, font, 13.0f, s,
                          has_cur ? ColPlain() : ColDim(0.55f));
            DrawInsetPill(draw, up0, up1, T("Use", "Взять"), hov_u, font, 13.0f, s,
                          has_cur ? ColPlain() : ColDim(0.55f));
        }
        y += hdr_h + 3.0f * s;

        // Live `[mXX_YY] | Pos=(...) Cam=(yaw=..., pitch=..., rot=...)` readout
        if (cur_loc[0] != '\0') {
            DrawTextAt(draw, font, 12.5f, s, ImVec2(lp_x0 + 2.0f * s, y + 9.0f * s),
                       ColDim(0.95f), cur_loc, lp_w - 4.0f * s);
        } else {
            DrawTextAt(draw, font, 12.5f, s, ImVec2(lp_x0 + 2.0f * s, y + 9.0f * s),
                       ColDim(0.75f),
                       T("Load a save to read or copy live position & camera.",
                         "Загрузите сохранение, чтобы увидеть позицию и камеру."),
                       lp_w - 4.0f * s);
        }
        y += 20.0f * s;

        const float fld_h = 30.0f * s;
        const float gap = 6.0f * s;

        // Row 1: Paste [Loc] input (live-parses immediately on Ctrl+V / edit) + Paste pill
        {
            const float paste_btn_w = 88.0f * s;
            const float inp_w = std::max(120.0f * s, lp_w - paste_btn_w - gap);
            ImGui::BeginDisabled(!can_warp);
            ImGui::SetCursorScreenPos(ImVec2(lp_x0, y));
            ScopedGrimoireStyle st_in(s);
            ImGui::PushFont(font, 14.0f * FontRatio(s));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8.0f * s, 5.0f * s));
            ImGui::SetNextItemWidth(inp_w);
            if (ImGui::InputTextWithHint(
                    "##gr_tr_paste",
                    T("Paste [Loc] (Pos + Cam) or X, Y, Z...",
                      "Вставьте [Loc] (Pos + Cam) или X, Y, Z..."),
                    g.travel_coord_paste, sizeof(g.travel_coord_paste))) {
                (void)apply_gr_parsed(g.travel_coord_paste);
            }
            ImGui::PopStyleVar();
            ImGui::PopFont();
            ImGui::EndDisabled();

            const ImVec2 pp0(lp_x0 + inp_w + gap, y), pp1(lp_x1, y + fld_h);
            bool hov_p = false;
            if (HitBox("##gr_tr_paste_btn", pp0, pp1, hov_p, can_warp)) {
                const char* clip = ImGui::GetClipboardText();
                char* sdl_clip = nullptr;
                if (!clip || !*clip) {
                    sdl_clip = SDL_GetClipboardText();
                    clip = sdl_clip;
                }
                if (clip && *clip) {
                    std::snprintf(g.travel_coord_paste, sizeof(g.travel_coord_paste), "%s", clip);
                    if (apply_gr_parsed(g.travel_coord_paste)) {
                        if (cb.show_toast) {
                            cb.show_toast(T("Parsed map, coordinates & camera.",
                                            "Карта, координаты и камера распознаны."),
                                          1.8f);
                        }
                    } else if (cb.show_toast) {
                        cb.show_toast(T("Clipboard does not contain 3 coordinates.",
                                        "В буфере не найдены 3 координаты."),
                                      1.8f);
                    }
                }
                if (sdl_clip) {
                    SDL_free(sdl_clip);
                }
            }
            DrawInsetPill(draw, pp0, pp1, T("Paste", "Вставить"), hov_p, font, 13.5f, s,
                          can_warp ? ColPlain() : ColDim(0.55f));
            y += fld_h + gap;
        }

        // Row 2: Map selector + X / Y / Z centimeter-exact inputs
        bool gr_manual_edit = false;
        {
            const float map_w = std::clamp(lp_w * 0.34f, 126.0f * s, 175.0f * s);
            const float lbl_w = 13.0f * s;
            const float xyz_w =
                std::max(48.0f * s, (lp_w - map_w - 3.0f * lbl_w - 3.0f * gap) / 3.0f);
            ImGui::BeginDisabled(!can_warp);
            ScopedGrimoireStyle st_in(s);
            ImGui::PushFont(font, 14.0f * FontRatio(s));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f * s, 5.0f * s));

            const auto& cur_m = kMapOpts[std::size_t(g.travel_coord_map_idx)];
            char map_lbl[64]{};
            if (g.travel_coord_map_idx == 0) {
                std::snprintf(map_lbl, sizeof(map_lbl), "%s", is_ru ? cur_m.name_ru : cur_m.name_en);
            } else {
                std::snprintf(map_lbl, sizeof(map_lbl), "[%s] %s", cur_m.code,
                              is_ru ? cur_m.name_ru : cur_m.name_en);
            }
            ImGui::SetCursorScreenPos(ImVec2(lp_x0, y));
            ImGui::SetNextItemWidth(map_w);
            if (ImGui::BeginCombo("##gr_tr_map", map_lbl)) {
                for (int k = 0; k < int(kMapOpts.size()); ++k) {
                    const auto& o = kMapOpts[std::size_t(k)];
                    char ol[64]{};
                    if (k == 0) {
                        std::snprintf(ol, sizeof(ol), "%s", is_ru ? o.name_ru : o.name_en);
                    } else {
                        std::snprintf(ol, sizeof(ol), "[%s] %s", o.code,
                                      is_ru ? o.name_ru : o.name_en);
                    }
                    if (ImGui::Selectable(ol, g.travel_coord_map_idx == k)) {
                        g.travel_coord_map_idx = k;
                        BbUiSfx::Play(BbUiSfx::Sound::Select);
                    }
                }
                ImGui::EndCombo();
            }

            const float mid_y = y + fld_h * 0.5f;
            float cx = lp_x0 + map_w + gap;
            DrawTextAt(draw, font, 12.5f, s, ImVec2(cx, mid_y), ColDim(0.85f), "X", lbl_w);
            cx += lbl_w;
            ImGui::SetCursorScreenPos(ImVec2(cx, y));
            ImGui::SetNextItemWidth(xyz_w);
            gr_manual_edit |= ImGui::InputFloat("##gr_tr_x", &g.travel_coord_x, 0.0f, 0.0f, "%.2f");
            cx += xyz_w + gap;

            DrawTextAt(draw, font, 12.5f, s, ImVec2(cx, mid_y), ColDim(0.85f), "Y", lbl_w);
            cx += lbl_w;
            ImGui::SetCursorScreenPos(ImVec2(cx, y));
            ImGui::SetNextItemWidth(xyz_w);
            gr_manual_edit |= ImGui::InputFloat("##gr_tr_y", &g.travel_coord_y, 0.0f, 0.0f, "%.2f");
            cx += xyz_w + gap;

            DrawTextAt(draw, font, 12.5f, s, ImVec2(cx, mid_y), ColDim(0.85f), "Z", lbl_w);
            cx += lbl_w;
            ImGui::SetCursorScreenPos(ImVec2(cx, y));
            ImGui::SetNextItemWidth(std::max(44.0f * s, lp_x1 - cx));
            gr_manual_edit |= ImGui::InputFloat("##gr_tr_z", &g.travel_coord_z, 0.0f, 0.0f, "%.2f");

            ImGui::PopStyleVar();
            ImGui::PopFont();
            ImGui::EndDisabled();
            y += fld_h + gap;
        }

        // Row 3: Camera toggle pill + Yaw / Pitch inputs + Teleport gilded button
        {
            const float cam_w = 96.0f * s;
            const float go_w = std::clamp(lp_w * 0.27f, 110.0f * s, 148.0f * s);
            const float yaw_lbl_w = 30.0f * s;
            const float pit_lbl_w = 36.0f * s;
            const float ang_w = std::max(
                52.0f * s,
                (lp_w - cam_w - go_w - yaw_lbl_w - pit_lbl_w - 3.0f * gap) * 0.5f);

            const ImVec2 cp0(lp_x0, y), cp1(lp_x0 + cam_w, y + fld_h);
            bool hov_cam = false;
            if (HitBox("##gr_tr_cam_tog", cp0, cp1, hov_cam, can_warp)) {
                g.travel_coord_set_cam = !g.travel_coord_set_cam;
            }
            DrawInsetPill(draw, cp0, cp1,
                          g.travel_coord_set_cam ? T("Cam: ON", "Кам: ВКЛ")
                                                 : T("Cam: OFF", "Кам: ВЫКЛ"),
                          hov_cam || g.travel_coord_set_cam, font, 13.0f, s,
                          g.travel_coord_set_cam ? ColOnlineDot() : ColDim());

            const float mid_y = y + fld_h * 0.5f;
            float ax = cp1.x + gap;
            DrawTextAt(draw, font, 12.0f, s, ImVec2(ax, mid_y),
                       g.travel_coord_set_cam ? ColDim(0.85f) : ColDim(0.45f), "Yaw", yaw_lbl_w);
            ax += yaw_lbl_w;
            ImGui::BeginDisabled(!can_warp || !g.travel_coord_set_cam);
            ScopedGrimoireStyle st_in(s);
            ImGui::PushFont(font, 14.0f * FontRatio(s));
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f * s, 5.0f * s));
            ImGui::SetCursorScreenPos(ImVec2(ax, y));
            ImGui::SetNextItemWidth(ang_w);
            gr_manual_edit |=
                ImGui::InputFloat("##gr_tr_yaw", &g.travel_coord_yaw, 0.0f, 0.0f, "%.2f");
            ax += ang_w + gap;

            DrawTextAt(draw, font, 12.0f, s, ImVec2(ax, mid_y),
                       g.travel_coord_set_cam ? ColDim(0.85f) : ColDim(0.45f), "Pitch", pit_lbl_w);
            ax += pit_lbl_w;
            ImGui::SetCursorScreenPos(ImVec2(ax, y));
            ImGui::SetNextItemWidth(std::max(50.0f * s, (lp_x1 - go_w - gap) - ax));
            gr_manual_edit |=
                ImGui::InputFloat("##gr_tr_pitch", &g.travel_coord_pitch, 0.0f, 0.0f, "%.2f");
            ImGui::PopStyleVar();
            ImGui::PopFont();
            ImGui::EndDisabled();
            if (gr_manual_edit) {
                g.travel_coord_paste[0] = '\0';
            }

            const ImVec2 gp0(lp_x1 - go_w, y), gp1(lp_x1, y + fld_h);
            bool hov_go = false;
            if (HitBox("##gr_tr_tp_go", gp0, gp1, hov_go, can_warp, BbUiSfx::Sound::Confirm)) {
                const std::uint32_t dst_packed =
                    kMapOpts[std::size_t(g.travel_coord_map_idx)].packed;
                if (BbCheats::QueueTeleportToPosition(
                        g.travel_coord_x, g.travel_coord_y, g.travel_coord_z, dst_packed, 0,
                        g.travel_coord_set_cam, g.travel_coord_yaw, g.travel_coord_pitch,
                        g.travel_coord_set_cam && g.travel_coord_set_rot, g.travel_coord_rot)) {
                    if (cb.show_toast) {
                        char toast[224]{};
                        if (dst_packed != 0u &&
                            (dst_packed & 0xFFFF0000u) != (st.current_packed_map & 0xFFFF0000u)) {
                            std::snprintf(toast, sizeof(toast),
                                          T("Warping to %s -> (%.2f, %.2f, %.2f)...",
                                            "Переход в %s -> (%.2f, %.2f, %.2f)..."),
                                          kMapOpts[std::size_t(g.travel_coord_map_idx)].code,
                                          g.travel_coord_x, g.travel_coord_y, g.travel_coord_z);
                        } else if (g.travel_coord_set_cam) {
                            std::snprintf(
                                toast, sizeof(toast),
                                T("Teleported to (%.2f, %.2f, %.2f) Cam=(yaw=%.2f, pitch=%+.2f).",
                                  "Телепорт в (%.2f, %.2f, %.2f) Cam=(yaw=%.2f, pitch=%+.2f)."),
                                g.travel_coord_x, g.travel_coord_y, g.travel_coord_z,
                                g.travel_coord_yaw, g.travel_coord_pitch);
                        } else {
                            std::snprintf(toast, sizeof(toast),
                                          T("Teleported to (%.2f, %.2f, %.2f).",
                                            "Телепорт в (%.2f, %.2f, %.2f)."),
                                          g.travel_coord_x, g.travel_coord_y, g.travel_coord_z);
                        }
                        cb.show_toast(toast, 2.5f);
                    }
                    if (cb.close_menu) {
                        cb.close_menu();
                    }
                }
            }
            if (hov_go) {
                DrawRowSelectedAligned(draw, gp0, gp1, s, true);
            } else {
                DrawNineSlice(draw, Piece::RowNormal, gp0, gp1, 10.0f, 8.0f * s,
                              can_warp ? 0.94f : 0.45f);
                draw->AddRect(ImVec2(gp0.x + 1.0f, gp0.y + 1.0f),
                              ImVec2(gp1.x - 1.0f, gp1.y - 1.0f),
                              ColRgba(218, 192, 136, can_warp ? 140 : 45), 0.0f, 0, 1.0f);
            }
            DrawTextAt(draw, font, 14.5f, s,
                       ImVec2((gp0.x + gp1.x) * 0.5f, (gp0.y + gp1.y) * 0.5f),
                       can_warp ? (hov_go ? ColBright() : ColGold()) : ColDim(0.55f),
                       T("Teleport", "Телепорт"), go_w - 10.0f * s, false, true);
        }
    }

    // ---- RIGHT PAGE: SEARCH + SCROLLABLE LAMP LIST ----
    const char* right_title =
        (g.travel_headstone >= 0 && g.travel_headstone < int(BbLampBonfire::kHeadstones.size()))
            ? T(BbLampBonfire::kHeadstones[std::size_t(g.travel_headstone)].name_en,
                BbLampBonfire::kHeadstones[std::size_t(g.travel_headstone)].name_ru)
            : T("All Locations (Base + DLC)", "Все локации (Основа + DLC)");
    DrawSectionHeader(draw, font, rp_x0, rp_x1, y_top + 10.0f * s, s, right_title);

    float ry = y_top + 48.0f * s;

    // Search input + Clear pill
    const float bar_h = 36.0f * s;
    const float clear_w = 84.0f * s;
    const float search_w = std::max(140.0f * s, rp_w - clear_w - 8.0f * s);
    {
        ImGui::SetCursorScreenPos(ImVec2(rp_x0, ry));
        ScopedGrimoireStyle st_in(s);
        ImGui::PushFont(font, 16.0f * FontRatio(s));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f * s, 7.0f * s));
        ImGui::SetNextItemWidth(search_w);
        ImGui::InputTextWithHint(
            "##gr_travel_search",
            T("Search lamp or area (EN / RU)...", "Поиск лампы или локации (EN / RU)..."),
            g.travel_search, sizeof(g.travel_search));
        ImGui::PopStyleVar();
        ImGui::PopFont();
    }
    {
        const ImVec2 cp0(rp_x0 + search_w + 8.0f * s, ry);
        const ImVec2 cp1(rp_x1, ry + bar_h);
        bool hov_c = false;
        if (HitBox("##gr_travel_clr", cp0, cp1, hov_c)) {
            g.travel_search[0] = '\0';
        }
        DrawInsetPill(draw, cp0, cp1, T("Clear", "Сброс"), hov_c, font, 14.5f, s);
    }
    ry += bar_h + 12.0f * s;

    // Build filtered lamp indices
    const std::string folded_q = BbItemSpawner::FoldUtf8Lower(g.travel_search);
    std::vector<std::size_t> matches;
    matches.reserve(BbLampBonfire::kLamps.size());
    for (std::size_t i = 0; i < BbLampBonfire::kLamps.size(); ++i) {
        const auto& lmp = BbLampBonfire::kLamps[i];
        if (g.travel_headstone >= 0 && int(lmp.headstone) != g.travel_headstone) {
            continue;
        }
        const bool is_lit = (st.unlocked_lamp_mask & (1ull << i)) != 0ull;
        if (g.travel_lit_only && !is_lit) {
            continue;
        }
        if (!folded_q.empty()) {
            const std::string en_f = BbItemSpawner::FoldUtf8Lower(lmp.name_en);
            const std::string ru_f = BbItemSpawner::FoldUtf8Lower(lmp.name_ru);
            const auto& hs = BbLampBonfire::kHeadstones[lmp.headstone];
            const std::string hsen_f = BbItemSpawner::FoldUtf8Lower(hs.name_en);
            const std::string hsru_f = BbItemSpawner::FoldUtf8Lower(hs.name_ru);
            if (en_f.find(folded_q) == std::string::npos &&
                ru_f.find(folded_q) == std::string::npos &&
                hsen_f.find(folded_q) == std::string::npos &&
                hsru_f.find(folded_q) == std::string::npos) {
                continue;
            }
        }
        matches.push_back(i);
    }

    // Scrollable lamp container on right page
    const ImVec2 lp0(rp_x0, ry), lp1(rp_x1, y_bot);
    DrawRuledJournalBox(draw, lp0, lp1, 0.0f);
    DrawNineSlice(draw, Piece::GothicCard, lp0, lp1, 24.0f, 18.0f * s, 0.22f);

    const float pad = 10.0f * s;
    ImGui::SetCursorScreenPos(ImVec2(lp0.x + pad, lp0.y + pad));
    {
        ScopedGrimoireStyle st_sc(s);
        if (ImGui::BeginChild("##gr_travel_list",
                              ImVec2((lp1.x - lp0.x) - 2.0f * pad, (lp1.y - lp0.y) - 2.0f * pad),
                              ImGuiChildFlags_None, ImGuiWindowFlags_AlwaysVerticalScrollbar)) {
            ImDrawList* cdraw = ImGui::GetWindowDrawList();
            const float avail_w = std::max(120.0f, ImGui::GetContentRegionAvail().x - 4.0f * s);
            const float row_h = 54.0f * s;
            const float row_gap = 6.0f * s;

            if (matches.empty()) {
                const ImVec2 org = ImGui::GetCursorScreenPos();
                DrawTextAt(cdraw, font, 17.0f, s, ImVec2(org.x + 12.0f * s, org.y + 24.0f * s),
                           ColDim(),
                           T("No lamps match your filter.", "По фильтру лампы не найдены."));
            } else {
                for (std::size_t mi = 0; mi < matches.size(); ++mi) {
                    const std::size_t idx = matches[mi];
                    const auto& lmp = BbLampBonfire::kLamps[idx];
                    const bool is_lit = (st.unlocked_lamp_mask & (1ull << idx)) != 0ull;
                    const ImVec2 p0 = ImGui::GetCursorScreenPos();
                    const ImVec2 p1(p0.x + avail_w, p0.y + row_h);

                    char bid[48];
                    std::snprintf(bid, sizeof(bid), "##gr_lamp_row_%zu", idx);
                    const bool clicked = ImGui::InvisibleButton(bid, ImVec2(avail_w, row_h));
                    const bool hov = ImGui::IsItemHovered();
                    const ImGuiID iid = ImGui::GetItemID();
                    if (hov && iid != g.last_hovered_id) {
                        g.last_hovered_id = iid;
                        BbUiSfx::Play(BbUiSfx::Sound::Hover);
                    }
                    if (clicked && can_warp) {
                        trigger_warp(lmp.bonfire_id, lmp.name_en, lmp.name_ru);
                    }

                    if (hov && can_warp) {
                        DrawRowSelectedAligned(cdraw, p0, p1, s, false);
                    } else {
                        DrawNineSlice(cdraw, Piece::RowNormal, p0, p1, 12.0f, 9.0f * s,
                                      can_warp ? (is_lit ? 0.88f : 0.72f) : 0.45f);
                    }

                    const float ic_sz = 34.0f * s;
                    DrawPiece(cdraw, is_lit ? Piece::IconLampLit : Piece::IconLampUnlit,
                              ImVec2(p0.x + 10.0f * s, p0.y + (row_h - ic_sz) * 0.5f),
                              ImVec2(p0.x + 10.0f * s + ic_sz, p0.y + (row_h + ic_sz) * 0.5f),
                              can_warp ? (is_lit ? 1.0f : 0.72f) : 0.42f);

                    const float tx = p0.x + 10.0f * s + ic_sz + 12.0f * s;
                    const float max_tw = (p1.x - 110.0f * s) - tx;
                    const bool show_sub = (g.travel_headstone < 0);
                    DrawTextAt(cdraw, font, 17.5f, s,
                               ImVec2(tx, p0.y + row_h * (show_sub ? 0.35f : 0.50f)),
                               !can_warp ? ColDim(0.65f) : (hov ? ColBright() : (is_lit ? ColPlain() : ColPlain(0.78f))),
                               T(lmp.name_en, lmp.name_ru), max_tw);
                    if (show_sub) {
                        const auto& hs = BbLampBonfire::kHeadstones[lmp.headstone];
                        DrawTextAt(cdraw, font, 13.0f, s, ImVec2(tx, p0.y + row_h * 0.72f),
                                   ColDim(0.84f), T(hs.name_en, hs.name_ru), max_tw);
                    }

                    DrawInsetPill(cdraw,
                                  ImVec2(p1.x - 98.0f * s, p0.y + (row_h - 28.0f * s) * 0.5f),
                                  ImVec2(p1.x - 10.0f * s, p0.y + (row_h + 28.0f * s) * 0.5f),
                                  T("Warp", "Перейти"), hov && can_warp, font, 14.0f, s,
                                  can_warp ? (hov ? ColBright() : (is_lit ? ColGold() : ColPlain(0.78f)))
                                           : ColDim());

                    ImGui::Dummy(ImVec2(0.0f, row_gap));
                }
            }
        }
        ImGui::EndChild();
    }
}

// =============================================================================
// TAB 6: CHEATS (Native Bloodborne Illuminated Lanterns & Action Buttons)
// =============================================================================
void DrawCheatsNative(ImDrawList* draw, const GrimoireLayout& l, ImFont* font, float y_top,
                      float y_bot, const Callbacks& cb) {
    const float s = l.scale;
    const bool is_ru = (BbSettings::Get().menu_language == BbSettings::MenuLanguage::Russian);
    BbCheats::RequestStatusRefresh();
    const BbCheats::Status st = BbCheats::GetStatus();
    if (st.in_world && !g.insight_synced) {
        g.insight_slider = std::clamp(st.current_insight, 0, 99);
        g.insight_synced = true;
    }

    const bool can_use = st.hooks_ready && st.in_world && !st.online_blocked;
    BbCheats::ToggleState desired = st.toggles;
    bool toggles_changed = false;

    const float lp_x0 = l.left_x0, lp_x1 = l.left_x1, lp_w = lp_x1 - lp_x0;
    const float rp_x0 = l.right_x0, rp_x1 = l.right_x1, rp_w = rp_x1 - rp_x0;

    // ---- LEFT PAGE: SURVIVABILITY & COMBAT ----
    const char* badge = st.online_blocked
                            ? T("BLOCKED IN ONLINE CO-OP", "ОТКЛЮЧЕНО В ОНЛАЙНЕ")
                            : (!st.in_world ? T("LOAD A SAVE TO ENABLE", "ЗАГРУЗИТЕ СОХРАНЕНИЕ")
                                            : T("OFFLINE ONLY - AUTO-REVERT", "ОФЛАЙН - АВТО-СБРОС"));
    DrawSectionHeader(draw, font, lp_x0, lp_x1, y_top + 10.0f * s, s,
                      T("Survivability & Combat", "Выживание и бой"), badge,
                      can_use ? ColOnlineDot() : ColCrimson());

    struct LanternRow {
        const char* id;
        const char* title_en;
        const char* title_ru;
        const char* desc_en;
        const char* desc_ru;
        bool* flag;
    };
    const LanternRow left_rows[] = {
        {"god",   "God Mode (Invincible)", "Режим Бога (Бессмертие)",
         "Cannot die; lethal hits leave 1 HP", "Нельзя умереть; смертельные удары оставляют 1 ОЗ", &desired.god_mode},
        {"nodmg", "No Damage (Take 0 HP)", "Без урона (0 ОЗ)",
         "Incoming hits deal zero health damage", "Входящие удары не наносят урон здоровью", &desired.no_damage},
        {"nohit", "No Stagger (No Hit)",   "Без прерывания (No Hit)",
         "Attacks pass through without knockback or stagger", "Атаки не сбивают анимации и не отталкивают", &desired.no_hit},
        {"stam",  "Infinite Stamina",      "Бесконечная выносливость",
         "Dodges, attacks & sprints never drain stamina", "Уклонения, удары и бег не тратят выносливость", &desired.inf_stamina},
        {"ammo",  "Infinite Bullets & Consumables", "Бесконечные пули и расходники",
         "Zero ammo/vial cost + auto-refills Bullets & Vials (20/20)", "Нет расхода + автопополнение пуль и пузырьков (20/20)", &desired.inf_consumables},
        {"1shot", "One-Shot Kill",         "Убийство с 1 удара",
         "Every player attack instantly defeats enemies", "Любая атака игрока мгновенно убивает врагов", &desired.one_shot_kill},
        {"echo",  "Freeze Blood Echoes",   "Заморозить отголоски крови",
         "Echoes never decrease while buying, leveling or dying", "Отголоски не уменьшаются при тратах и смерти", &desired.freeze_echoes},
    };

    float y = y_top + 48.0f * s;
    const float rgap = 9.0f * s;
    const float lrow_h = std::clamp(((y_bot - y) - 6.0f * rgap) / 7.0f, 64.0f * s, 84.0f * s);
    for (const auto& r : left_rows) {
        const ImVec2 p0(lp_x0, y), p1(lp_x1, y + lrow_h);
        bool hov = false;
        char hid[48];
        std::snprintf(hid, sizeof(hid), "##gr_cheat_%s", r.id);
        if (HitBox(hid, p0, p1, hov, can_use)) {
            *r.flag = !(*r.flag);
            toggles_changed = true;
        }
        const bool on = *r.flag;
        if (hov) {
            DrawRowSelectedAligned(draw, p0, p1, s, false);
        } else {
            DrawNineSlice(draw, Piece::RowNormal, p0, p1, 14.0f, 10.0f * s, can_use ? 0.86f : 0.48f);
        }
        const float lamp_sz = std::min(46.0f * s, lrow_h - 14.0f * s);
        DrawPiece(draw, on ? Piece::IconLampLit : Piece::IconLampUnlit,
                  ImVec2(p0.x + 14.0f * s, p0.y + (lrow_h - lamp_sz) * 0.5f),
                  ImVec2(p0.x + 14.0f * s + lamp_sz, p0.y + (lrow_h + lamp_sz) * 0.5f),
                  can_use ? 0.98f : 0.45f);
        const float tx = p0.x + 14.0f * s + lamp_sz + 14.0f * s;
        const float max_tw = (p1.x - 104.0f * s) - tx;
        DrawTextAt(draw, font, 19.5f, s, ImVec2(tx, p0.y + lrow_h * 0.34f),
                   !can_use ? ColDim(0.65f) : ((hov || on) ? ColBright() : ColPlain()),
                   T(r.title_en, r.title_ru), max_tw);
        DrawTextAt(draw, font, 14.0f, s, ImVec2(tx, p0.y + lrow_h * 0.70f),
                   on ? ColPlain(0.76f) : ColDim(0.85f), T(r.desc_en, r.desc_ru), max_tw);
        DrawInsetPill(draw, ImVec2(p1.x - 86.0f * s, p0.y + (lrow_h - 28.0f * s) * 0.5f),
                      ImVec2(p1.x - 14.0f * s, p0.y + (lrow_h + 28.0f * s) * 0.5f),
                      on ? T("ON", "ВКЛ") : T("OFF", "ВЫКЛ"), on, font, 14.5f, s,
                      on ? ColOnlineDot() : ColDim());
        y += lrow_h + rgap;
    }

    // ---- RIGHT PAGE: STEALTH, AI & WORLD TOOLS ----
    DrawSectionHeader(draw, font, rp_x0, rp_x1, y_top + 10.0f * s, s,
                      T("Stealth, AI & World Tools", "Стелс, ИИ и мир"));

    const LanternRow right_rows[] = {
        {"stlth", "Invisible & Silent (Stealth)", "Невидимость и тишина (Стелс)",
         "Enemies cannot see or hear your footsteps", "Враги не видят и не слышат ваши шаги", &desired.stealth},
        {"noatk", "Enemies Do Not Attack",        "Враги не атакуют",
         "Hostile NPCs remain passive and idle", "Враждебные NPC не начинают атаки", &desired.no_enemy_attack},
        {"frzai", "Freeze Enemy AI",              "Заморозить ИИ врагов",
         "Suspend enemy AI decision loops completely", "Полностью останавливает ИИ всех врагов", &desired.freeze_ai},
        {"lamps", "Unlock All Lamps (Portals)",   "Открыть все лампы (порталы)",
         "Show all 44 lamps (incl. DLC) at Hunter's Dream headstones without altering save",
         "Показывает все 44 лампы (вкл. DLC) на надгробиях во Сне Охотника без порчи сейва", &desired.unlock_all_lamps},
    };

    float ry = y_top + 48.0f * s;
    const float rrow_h = 58.0f * s;
    for (const auto& r : right_rows) {
        const ImVec2 p0(rp_x0, ry), p1(rp_x1, ry + rrow_h);
        bool hov = false;
        char hid[48];
        std::snprintf(hid, sizeof(hid), "##gr_cheat_%s", r.id);
        if (HitBox(hid, p0, p1, hov, can_use)) {
            *r.flag = !(*r.flag);
            toggles_changed = true;
        }
        const bool on = *r.flag;
        if (hov) {
            DrawRowSelectedAligned(draw, p0, p1, s, false);
        } else {
            DrawNineSlice(draw, Piece::RowNormal, p0, p1, 14.0f, 10.0f * s, can_use ? 0.86f : 0.48f);
        }
        const float lamp_sz = 36.0f * s;
        DrawPiece(draw, on ? Piece::IconLampLit : Piece::IconLampUnlit,
                  ImVec2(p0.x + 14.0f * s, p0.y + (rrow_h - lamp_sz) * 0.5f),
                  ImVec2(p0.x + 14.0f * s + lamp_sz, p0.y + (rrow_h + lamp_sz) * 0.5f),
                  can_use ? 0.98f : 0.45f);
        const float tx = p0.x + 14.0f * s + lamp_sz + 14.0f * s;
        const float max_tw = (p1.x - 104.0f * s) - tx;
        DrawTextAt(draw, font, 17.8f, s, ImVec2(tx, p0.y + rrow_h * 0.34f),
                   !can_use ? ColDim(0.65f) : ((hov || on) ? ColBright() : ColPlain()),
                   T(r.title_en, r.title_ru), max_tw);
        DrawTextAt(draw, font, 12.8f, s, ImVec2(tx, p0.y + rrow_h * 0.72f),
                   on ? ColPlain(0.76f) : ColDim(0.85f), T(r.desc_en, r.desc_ru), max_tw);
        DrawInsetPill(draw, ImVec2(p1.x - 86.0f * s, p0.y + (rrow_h - 26.0f * s) * 0.5f),
                      ImVec2(p1.x - 14.0f * s, p0.y + (rrow_h + 26.0f * s) * 0.5f),
                      on ? T("ON", "ВКЛ") : T("OFF", "ВЫКЛ"), on, font, 14.0f, s,
                      on ? ColOnlineDot() : ColDim());
        ry += rrow_h + 6.0f * s;
    }

    // Full-width 3-control Flight & Noclip card directly beneath World Tools rows:
    //   [ Fly: ON/OFF ]  [ No Map Hit: ON/OFF ]  [ Fly Hotkey: Off / <Key> ]
    {
        bool cap_cleared = false;
        if (BbCheats::PollFlyHotkeyCapture(cap_cleared)) {
            BbUiSfx::Play(cap_cleared ? BbUiSfx::Sound::Cancel : BbUiSfx::Sound::Confirm);
        }
        const float fly_h = 82.0f * s;
        const ImVec2 fp0(rp_x0, ry), fp1(rp_x1, ry + fly_h);
        const bool any_fly = desired.fly;
        DrawNineSlice(draw, Piece::RowNormal, fp0, fp1, 14.0f, 10.0f * s, can_use ? 0.88f : 0.52f);

        const float flamp = 26.0f * s;
        DrawPiece(draw, any_fly ? Piece::IconLampLit : Piece::IconLampUnlit,
                  ImVec2(fp0.x + 14.0f * s, fp0.y + 7.0f * s),
                  ImVec2(fp0.x + 14.0f * s + flamp, fp0.y + 7.0f * s + flamp),
                  can_use ? 0.98f : 0.45f);
        const float title_x = fp0.x + 14.0f * s + flamp + 10.0f * s;
        const float hdr_y = fp0.y + 20.0f * s;
        DrawTextAt(draw, font, 17.0f, s, ImVec2(title_x, hdr_y),
                   !can_use ? ColDim(0.65f) : (any_fly ? ColBright() : ColPlain()),
                   T("Free Flight & Noclip", "Свободный полёт и Noclip"), 215.0f * s);
        DrawTextAt(draw, font, 12.0f, s, ImVec2(fp1.x - 14.0f * s, hdr_y), ColDim(0.86f),
                   T("WASD: Fly  |  Shift: Fast  |  Alt: Slow  |  Space/Ctrl: Up/Dn",
                     "WASD: Полёт  |  Shift: Быстр.  |  Alt: Медл.  |  Space/Ctrl: Верх/Низ"),
                   fp1.x - (title_x + 210.0f * s) - 18.0f * s, true);

        const float pad_x = 14.0f * s;
        const float pgap = 8.0f * s;
        const float pill_w = (rp_w - pad_x * 2.0f - pgap * 2.0f) / 3.0f;
        const float py0 = fp0.y + 40.0f * s;
        const float py1 = fp0.y + 73.0f * s;

        // 1) Fly ON/OFF
        {
            const ImVec2 b0(fp0.x + pad_x, py0), b1(b0.x + pill_w, py1);
            bool hov = false;
            if (HitBox("##gr_cheat_fly", b0, b1, hov, can_use)) {
                desired.fly = !desired.fly;
                toggles_changed = true;
            }
            char lbl[48];
            std::snprintf(lbl, sizeof(lbl), "%s: %s", T("Fly", "Полёт"),
                          desired.fly ? T("ON", "ВКЛ") : T("OFF", "ВЫКЛ"));
            DrawInsetPill(draw, b0, b1, lbl, desired.fly || hov, font, 14.0f, s,
                          !can_use ? ColDim(0.55f) : (desired.fly ? ColOnlineDot() : (hov ? ColBright() : ColPlain())));
        }

        // 2) No Map Hit ON/OFF (strictly active while Fly is ON)
        {
            const ImVec2 b0(fp0.x + pad_x + (pill_w + pgap), py0), b1(b0.x + pill_w, py1);
            bool hov = false;
            if (HitBox("##gr_cheat_nomaphit", b0, b1, hov, can_use)) {
                desired.no_map_hit = !desired.no_map_hit;
                toggles_changed = true;
            }
            if (hov) {
                ImGui::BeginTooltip();
                ImGui::TextUnformatted(
                    T("Pass through walls & floors ONLY while Flight is ON.\n"
                      "Automatically restores solid collision when Flight turns OFF.",
                      "Прохождение сквозь стены и пол работает ТОЛЬКО во время полёта.\n"
                      "При выключении полёта коллизия сразу восстанавливается."));
                ImGui::EndTooltip();
            }
            const bool noclip_live = BbCheats::ShouldEnableNoMapHit(desired);
            const char* st_txt = noclip_live        ? T("ON", "ВКЛ")
                                 : desired.no_map_hit ? T("FLY", "ПОЛЁТ")
                                                      : T("OFF", "ВЫКЛ");
            char lbl[48];
            std::snprintf(lbl, sizeof(lbl), "%s: %s", T("No Map Hit", "Сквозь стены"), st_txt);
            const ImU32 col = !can_use            ? ColDim(0.55f)
                              : noclip_live       ? ColOnlineDot()
                              : desired.no_map_hit ? ColGold()
                                                  : (hov ? ColBright() : ColPlain());
            DrawInsetPill(draw, b0, b1, lbl, desired.no_map_hit || hov, font, 14.0f, s, col);
        }

        // 3) Fly Hotkey (click to bind, right-click or Esc/Del to disable)
        {
            const ImVec2 b0(fp0.x + pad_x + (pill_w + pgap) * 2.0f, py0), b1(fp1.x - pad_x, py1);
            const bool capturing = BbCheats::IsCapturingFlyHotkey();
            const std::string hk = BbSettings::GetFlyHotkey();
            bool hov = false;
            if (HitBox("##gr_cheat_fly_hotkey", b0, b1, hov, true)) {
                if (capturing) {
                    BbCheats::SetCapturingFlyHotkey(false);
                } else {
                    BbCheats::BeginFlyHotkeyCapture();
                }
            }
            if (hov && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                BbCheats::SetCapturingFlyHotkey(false);
                BbSettings::SetFlyHotkey("");
                BbSettings::Save();
                BbUiSfx::Play(BbUiSfx::Sound::Cancel);
            }
            if (hov) {
                ImGui::BeginTooltip();
                ImGui::TextUnformatted(
                    T("Click to bind a hotkey that toggles Fly ON/OFF in-game.\n"
                      "Right-click (or press Esc / Delete while binding) to disable hotkey.",
                      "ЛКМ — назначить клавишу для вкл/выкл полёта в игре.\n"
                      "ПКМ (или Esc / Delete при назначении) — отключить хоткей."));
                ImGui::EndTooltip();
            }
            char lbl[64];
            if (capturing) {
                std::snprintf(lbl, sizeof(lbl), "%s", T("Press key...", "Нажмите..."));
            } else if (hk.empty()) {
                std::snprintf(lbl, sizeof(lbl), "%s", T("Fly Key: Off", "Хоткей: Выкл"));
            } else {
                std::snprintf(lbl, sizeof(lbl), "%s: %s", T("Fly Key", "Хоткей"), hk.c_str());
            }
            DrawInsetPill(draw, b0, b1, lbl, capturing || !hk.empty() || hov, font, 13.8f, s,
                          capturing ? ColGold() : (!hk.empty() ? ColBright() : ColDim()));
        }

        ry += fly_h + 6.0f * s;
    }

    if (toggles_changed) {
        BbCheats::SetToggles(desired);
    }

    // 1:1 unstretched ornate divider
    ry += 10.0f * s;
    DrawOrnateDivider(draw, rp_x0, rp_x1, ry, s, false, 0.86f);
    ry += 12.0f * s;

    // Insight Editor Card with Official MENU_Icon_06001 Insight Blue Eye!
    const float ins_h = 68.0f * s;
    DrawRuledJournalBox(draw, ImVec2(rp_x0, ry), ImVec2(rp_x1, ry + ins_h), 0.0f);
    DrawNineSlice(draw, Piece::GothicCard, ImVec2(rp_x0, ry), ImVec2(rp_x1, ry + ins_h),
                  28.0f, 22.0f * s, 0.24f);
    {
        const float cy = ry + ins_h * 0.5f;
        const float ic_sz = 38.0f * s;
        DrawPiece(draw, Piece::StatInsight, ImVec2(rp_x0 + 18.0f * s, cy - ic_sz * 0.5f),
                  ImVec2(rp_x0 + 18.0f * s + ic_sz, cy + ic_sz * 0.5f), 0.98f);
        DrawTextAt(draw, font, 19.0f, s, ImVec2(rp_x0 + 68.0f * s, cy), ColGold(), T("Insight", "Озарение"));

        const float sl_x = rp_x0 + 168.0f * s;
        const float btn_w = 114.0f * s;
        const float sl_w = std::max(100.0f * s, (rp_x1 - btn_w - 112.0f * s) - sl_x);
        InteractiveMetallicSliderInt("##gr_insight_sl", draw, ImVec2(sl_x, cy - 13.0f * s), sl_w,
                                     g.insight_slider, 0, 99, s, can_use);

        char ibuf[24];
        std::snprintf(ibuf, sizeof(ibuf), "%d / 99", g.insight_slider);
        DrawTextAt(draw, font, 17.5f, s, ImVec2(sl_x + sl_w + 46.0f * s, cy), ColBright(), ibuf, 0.0f, false, true);

        const ImVec2 bp0(rp_x1 - btn_w - 16.0f * s, cy - 18.0f * s);
        const ImVec2 bp1(rp_x1 - 16.0f * s, cy + 18.0f * s);
        bool bhov = false;
        if (HitBox("##gr_set_insight", bp0, bp1, bhov, can_use, BbUiSfx::Sound::Confirm)) {
            BbCheats::QueueSetInsight(g.insight_slider);
        }
        DrawInsetPill(draw, bp0, bp1, T("Set Insight", "Задать"), bhov || can_use, font, 14.5f, s,
                      can_use ? ColBright() : ColDim(0.55f));
    }
    ry += ins_h + 10.0f * s;

    // Instant Actions: Full Heal & Cure + Kill Nearby Hostiles (35m)
    {
        const float gap = 14.0f * s;
        const float bw = (rp_w - gap) * 0.5f;
        const float bh = 44.0f * s;
        bool h0 = false, h1 = false;
        const ImVec2 p0(rp_x0, ry), p1(rp_x0 + bw, ry + bh);
        if (HitBox("##gr_heal_cure", p0, p1, h0, can_use, BbUiSfx::Sound::Confirm)) {
            BbCheats::QueueFullRecover();
            if (cb.show_toast) cb.show_toast(T("Full heal & cure queued", "Полное лечение"), 2.0f);
        }
        DrawButtonVisual(draw, p0, p1, T("Full Heal & Cure Status", "Полное лечение и снятие статусов"),
                         Piece::Count, false, h0, can_use, s, font, 16.5f);

        const ImVec2 q0(p1.x + gap, ry), q1(rp_x1, ry + bh);
        if (HitBox("##gr_kill_nearby", q0, q1, h1, can_use, BbUiSfx::Sound::Confirm)) {
            BbCheats::QueueKillNearbyEnemies(35.0f);
            if (cb.show_toast) cb.show_toast(T("Slaying nearby hostile enemies...", "Уничтожение врагов рядом..."), 2.0f);
        }
        DrawButtonVisual(draw, q0, q1, T("Kill Nearby Hostiles (35m)", "Убить врагов рядом (35м)"),
                         Piece::Count, false, h1, can_use, s, font, 16.5f, true);
        ry += bh + 10.0f * s;
    }

    // Crimson DISABLE ALL CHEATS Banner
    {
        int active_cnt = 0;
        if (desired.god_mode) ++active_cnt;
        if (desired.no_damage) ++active_cnt;
        if (desired.no_hit) ++active_cnt;
        if (desired.inf_stamina) ++active_cnt;
        if (desired.inf_consumables) ++active_cnt;
        if (desired.one_shot_kill) ++active_cnt;
        if (desired.freeze_echoes) ++active_cnt;
        if (desired.stealth) ++active_cnt;
        if (desired.no_enemy_attack) ++active_cnt;
        if (desired.freeze_ai) ++active_cnt;
        if (desired.fly) ++active_cnt;
        if (desired.no_map_hit) ++active_cnt;
        if (desired.unlock_all_lamps) ++active_cnt;

        const float dh = 46.0f * s;
        const ImVec2 dp0(rp_x0, ry), dp1(rp_x1, ry + dh);
        bool dhov = false;
        const bool any_on = active_cnt > 0;
        if (HitBox("##gr_disable_all_cheats", dp0, dp1, dhov, any_on, BbUiSfx::Sound::Cancel)) {
            BbCheats::DisableAll();
        }
        draw->AddRectFilled(dp0, dp1, any_on ? ColRgba(62, 18, 18, dhov ? 210 : 175) : ColRgba(24, 16, 16, 110));
        draw->AddRect(dp0, dp1, any_on ? ColRgba(210, 88, 78, dhov ? 245 : 205) : ColRgba(120, 72, 68, 95),
                      0.0f, 0, std::max(1.0f, 1.3f * s));
        char dlbl[96];
        std::snprintf(dlbl, sizeof(dlbl),
                      T("DISABLE ALL CHEATS  (%d ACTIVE)", "ОТКЛЮЧИТЬ ВСЕ ЧИТЫ  (%d АКТИВНО)"), active_cnt);
        DrawTextAt(draw, font, 18.5f, s, ImVec2(rp_x0 + rp_w * 0.5f, ry + dh * 0.5f),
                   any_on ? ColRgba(248, 184, 174, 255) : ColDim(0.60f), dlbl, rp_w - 20.0f * s, false, true);
        ry += dh + 18.0f * s;
    }

    const std::string& msg = is_ru ? st.last_message_ru : st.last_message_en;
    DrawTextAt(draw, font, 14.5f, s, ImVec2(rp_x0 + rp_w * 0.5f, ry + 8.0f * s),
               !msg.empty() ? (st.last_error ? ColCrimson() : ColOnlineDot()) : ColDim(0.85f),
               !msg.empty() ? msg.c_str()
                            : T("All cheat flags automatically hard-revert when entering online co-op.",
                                "Все чит-флаги автоматически сбрасываются при входе в онлайн кооператив."),
               rp_w - 16.0f * s, false, true);
}

// =============================================================================
// TAB 3: BLOOD GEMS (Native 2-Page Spread — Real 3D Gem Sprites!)
// =============================================================================
void DrawGemsNative(ImDrawList* draw, const GrimoireLayout& l, ImFont* font, float y_top,
                    float y_bot, const Callbacks& cb) {
    const float s = l.scale;
    const bool is_ru = (BbSettings::Get().menu_language == BbSettings::MenuLanguage::Russian);
    const auto& db = BbGemStudio::GetDatabase();
    const auto presets = BbGemStudio::GetMetaPresets();
    const auto sp_status = BbItemSpawner::GetStatus();
    const bool can_spawn = sp_status.hooks_ready && sp_status.in_world && !sp_status.online_blocked;

    const float lp_x0 = l.left_x0, lp_x1 = l.left_x1, lp_w = lp_x1 - lp_x0;
    const float rp_x0 = l.right_x0, rp_x1 = l.right_x1, rp_w = rp_x1 - rp_x0;

    DrawSectionHeader(draw, font, lp_x0, lp_x1, y_top + 10.0f * s, s,
                      T("Blood Gem Forge", "Конструктор самоцветов"));

    if (!db.loaded) {
        DrawTextAt(draw, font, 18.0f, s, ImVec2(lp_x0 + 8.0f * s, y_top + 70.0f * s), ColCrimson(),
                   T("Failed to parse GemCategoryParam from local dvdroot_ps4.",
                     "Не удалось загрузить таблицы самоцветов из локальных файлов игры."));
        return;
    }

    if (!g.gem_initialized) {
        if (!presets.empty()) {
            const auto& p = presets[0];
            g.gem_spec.archetype = p.archetype;
            g.gem_spec.shape = p.shape;
            g.gem_spec.rating = p.rating;
            g.gem_spec.primary_cat_id = p.primary_cat_id;
            g.gem_spec.secondary_cat_id = p.secondary_cat_id;
            g.gem_spec.curse_cat_id = p.curse_cat_id;
            g.gem_selected_preset = 0;
        }
        g.gem_initialized = true;
    }

    // Reconcile spec against archetype legality
    auto reconcile_spec = [&]() {
        const auto& meta = BbGemStudio::GetArchetypeMeta(g.gem_spec.archetype);
        if (meta.droplet_only) {
            g.gem_spec.shape = BbGemStudio::GemShape::Droplet;
        }
        const int eff_max = db.EffectiveMaxRating(g.gem_spec.archetype, g.gem_spec.shape,
                                                  g.gem_spec.primary_cat_id);
        g.gem_spec.rating = std::clamp(g.gem_spec.rating, meta.min_rating, std::max(meta.min_rating, eff_max));
        if (!db.IsShapeLegal(g.gem_spec.archetype, g.gem_spec.shape, g.gem_spec.rating)) {
            g.gem_spec.shape = meta.droplet_only ? BbGemStudio::GemShape::Droplet : BbGemStudio::GemShape::Radial;
        }
        const auto prims = db.LegalPrimaries(g.gem_spec.archetype, g.gem_spec.rating);
        bool p_ok = false;
        for (const auto& o : prims) {
            if (o.category_id == g.gem_spec.primary_cat_id) { p_ok = true; break; }
        }
        if (!p_ok && !prims.empty()) g.gem_spec.primary_cat_id = prims[0].category_id;

        if (!meta.has_secondary) {
            g.gem_spec.secondary_cat_id = 0;
        } else {
            const auto secs = db.LegalSecondaries(g.gem_spec.archetype, g.gem_spec.rating, g.gem_spec.primary_cat_id);
            bool s_ok = false;
            for (const auto& o : secs) {
                if (o.category_id == g.gem_spec.secondary_cat_id) { s_ok = true; break; }
            }
            if (!s_ok && !secs.empty()) g.gem_spec.secondary_cat_id = secs[0].category_id;
        }
        if (!meta.has_curse) {
            g.gem_spec.curse_cat_id = 0;
        } else {
            const auto curses = db.LegalCurses(g.gem_spec.archetype, g.gem_spec.rating,
                                               g.gem_spec.primary_cat_id, g.gem_spec.secondary_cat_id);
            bool c_ok = false;
            for (const auto& o : curses) {
                if (o.category_id == g.gem_spec.curse_cat_id) { c_ok = true; break; }
            }
            if (!c_ok && !curses.empty()) g.gem_spec.curse_cat_id = curses[0].category_id;
        }
    };
    reconcile_spec();

    // ---- LEFT PAGE: S-TIER PRESETS, DROPDOWNS & RATING SLIDER ----
    float y = y_top + 48.0f * s;
    DrawTextAt(draw, font, 13.0f, s, ImVec2(lp_x0 + 4.0f * s, y), ColGold(0.86f),
               T("S-TIER CHALICE PRESETS", "S-ТИР ПРЕСЕТЫ ЧАШ"));
    y += 14.0f * s;
    {
        const int show_n = std::min<int>(int(presets.size()), 6);
        const float gap = 10.0f * s;
        const float pw = (lp_w - gap) * 0.5f;
        const float ph = 34.0f * s;
        for (int i = 0; i < show_n; ++i) {
            const int col = i % 2;
            const int row = i / 2;
            const ImVec2 p0(lp_x0 + float(col) * (pw + gap), y + float(row) * (ph + 7.0f * s));
            const ImVec2 p1(p0.x + pw, p0.y + ph);
            bool hov = false;
            char pid[32];
            std::snprintf(pid, sizeof(pid), "##gr_gem_pre_%d", i);
            if (HitBox(pid, p0, p1, hov)) {
                const auto& pr = presets[std::size_t(i)];
                g.gem_spec.archetype = pr.archetype;
                g.gem_spec.shape = pr.shape;
                g.gem_spec.rating = pr.rating;
                g.gem_spec.primary_cat_id = pr.primary_cat_id;
                g.gem_spec.secondary_cat_id = pr.secondary_cat_id;
                g.gem_spec.curse_cat_id = pr.curse_cat_id;
                g.gem_selected_preset = i;
                reconcile_spec();
            }
            const bool active = (g.gem_selected_preset == i);
            if (active || hov) {
                DrawRowSelectedAligned(draw, p0, p1, s, false, false, active ? 1.0f : 0.72f);
            } else {
                DrawNineSlice(draw, Piece::RowNormal, p0, p1, 14.0f, 10.0f * s, 0.84f);
            }
            DrawTextAt(draw, font, 14.5f, s, ImVec2(p0.x + pw * 0.5f, p0.y + ph * 0.5f),
                       active ? ColBright() : ColPlain(),
                       is_ru ? presets[std::size_t(i)].label_ru : presets[std::size_t(i)].label_en,
                       pw - 14.0f * s, false, true);
        }
        const int rows_n = (show_n + 1) / 2;
        y += float(rows_n) * (ph + 7.0f * s) + 10.0f * s;
    }

    const auto& meta = BbGemStudio::GetArchetypeMeta(g.gem_spec.archetype);
    const auto prims = db.LegalPrimaries(g.gem_spec.archetype, g.gem_spec.rating);
    const auto secs  = meta.has_secondary
                           ? db.LegalSecondaries(g.gem_spec.archetype, g.gem_spec.rating, g.gem_spec.primary_cat_id)
                           : std::vector<BbGemStudio::GemEffectOption>{};
    const auto curses = meta.has_curse
                            ? db.LegalCurses(g.gem_spec.archetype, g.gem_spec.rating,
                                             g.gem_spec.primary_cat_id, g.gem_spec.secondary_cat_id)
                            : std::vector<BbGemStudio::GemEffectOption>{};

    // Helper to draw a sleek Bloodborne Grimoire dropdown selector
    auto draw_selector = [&](const char* id, const char* popup_id, const char* title,
                             const char* cur_text, bool enabled, auto&& render_items) {
        DrawTextAt(draw, font, 12.5f, s, ImVec2(lp_x0 + 4.0f * s, y), ColGold(0.84f), title);
        y += 13.0f * s;
        const float dh = 38.0f * s;
        const ImVec2 dp0(lp_x0, y), dp1(lp_x1, y + dh);
        bool hov = false;
        const bool clicked = HitBox(id, dp0, dp1, hov, enabled);
        if (hov) {
            DrawRowSelectedAligned(draw, dp0, dp1, s, false);
        } else {
            DrawNineSlice(draw, Piece::RowNormal, dp0, dp1, 14.0f, 10.0f * s, enabled ? 0.88f : 0.45f);
        }
        DrawTextAt(draw, font, 15.5f, s, ImVec2(dp0.x + 12.0f * s, dp0.y + dh * 0.5f),
                   !enabled ? ColDim(0.65f) : (hov ? ColBright() : ColPlain()), cur_text, lp_w - 38.0f * s);
        if (enabled) {
            const float cx = dp1.x - 16.0f * s, cy = dp0.y + dh * 0.5f;
            draw->AddTriangleFilled(ImVec2(cx - 4.5f * s, cy - 3.0f * s),
                                    ImVec2(cx + 4.5f * s, cy - 3.0f * s),
                                    ImVec2(cx, cy + 3.5f * s), ColGold(0.90f));
        }
        if (clicked) {
            ImGui::OpenPopup(popup_id);
        }
        ImGui::SetNextWindowPos(ImVec2(dp0.x, dp1.y + 2.0f * s));
        ImGui::SetNextWindowSizeConstraints(ImVec2(lp_w, 0.0f), ImVec2(lp_w, 340.0f * s));
        {
            ScopedGrimoireStyle st(s);
            ImGui::PushFont(font, 15.5f * FontRatio(s));
            if (ImGui::BeginPopup(popup_id)) {
                render_items();
                ImGui::EndPopup();
            }
            ImGui::PopFont();
        }
        y += dh + 14.0f * s;
    };

    // 1. Archetype
    draw_selector("##gr_gem_arch", "##gr_gem_arch_pop", T("GEM ARCHETYPE", "АРХЕТИП САМОЦВЕТА"),
                  is_ru ? meta.name_ru : meta.name_en, true, [&]() {
                      for (int a = 0; a < int(BbGemStudio::GemArchetype::Count); ++a) {
                          const auto arch = static_cast<BbGemStudio::GemArchetype>(a);
                          const auto& am = BbGemStudio::GetArchetypeMeta(arch);
                          if (ImGui::Selectable(is_ru ? am.name_ru : am.name_en, arch == g.gem_spec.archetype)) {
                              g.gem_spec.archetype = arch;
                              g.gem_selected_preset = -1;
                              reconcile_spec();
                              BbUiSfx::Play(BbUiSfx::Sound::Select);
                          }
                      }
                  });

    // 2. Primary Effect
    std::string prim_txt = "-";
    for (const auto& o : prims) {
        if (o.category_id == g.gem_spec.primary_cat_id) {
            prim_txt = is_ru ? o.text_ru : o.text_en;
            break;
        }
    }
    draw_selector("##gr_gem_prim", "##gr_gem_prim_pop", T("PRIMARY EFFECT", "ОСНОВНОЙ ЭФФЕКТ"),
                  prim_txt.c_str(), !prims.empty(), [&]() {
                      for (const auto& o : prims) {
                          const std::string& txt = is_ru ? o.text_ru : o.text_en;
                          char sid[256];
                          std::snprintf(sid, sizeof(sid), "%s##gp%u", txt.c_str(), o.category_id);
                          if (ImGui::Selectable(sid, o.category_id == g.gem_spec.primary_cat_id)) {
                              g.gem_spec.primary_cat_id = o.category_id;
                              g.gem_selected_preset = -1;
                              reconcile_spec();
                              BbUiSfx::Play(BbUiSfx::Sound::Select);
                          }
                      }
                  });

    // 3. Secondary Effect
    std::string sec_txt = meta.has_secondary ? "-" : T("None (Single-Stat Archetype)", "Нет (один эффект)");
    for (const auto& o : secs) {
        if (o.category_id == g.gem_spec.secondary_cat_id) {
            sec_txt = is_ru ? o.text_ru : o.text_en;
            break;
        }
    }
    draw_selector("##gr_gem_sec", "##gr_gem_sec_pop", T("SECONDARY EFFECT", "ВТОРИЧНЫЙ ЭФФЕКТ"),
                  sec_txt.c_str(), meta.has_secondary && secs.size() > 1, [&]() {
                      for (const auto& o : secs) {
                          const std::string& txt = is_ru ? o.text_ru : o.text_en;
                          char sid[256];
                          std::snprintf(sid, sizeof(sid), "%s##gs%u", txt.c_str(), o.category_id);
                          if (ImGui::Selectable(sid, o.category_id == g.gem_spec.secondary_cat_id)) {
                              g.gem_spec.secondary_cat_id = o.category_id;
                              g.gem_selected_preset = -1;
                              reconcile_spec();
                              BbUiSfx::Play(BbUiSfx::Sound::Select);
                          }
                      }
                  });

    // 4. Curse
    std::string curse_txt = meta.has_curse ? "-" : T("None (Uncursed)", "Нет (без проклятия)");
    for (const auto& o : curses) {
        if (o.category_id == g.gem_spec.curse_cat_id) {
            curse_txt = is_ru ? o.text_ru : o.text_en;
            break;
        }
    }
    draw_selector("##gr_gem_curse", "##gr_gem_curse_pop",
                  meta.half_curse ? T("CURSE (HALF-STRENGTH)", "ПРОКЛЯТИЕ (ПОЛОВИННОЕ)")
                                  : T("CURSE (REQUIRED FOR CURSED)", "ПРОКЛЯТИЕ (ОБЯЗАТЕЛЬНО)"),
                  curse_txt.c_str(), meta.has_curse && !curses.empty(), [&]() {
                      for (const auto& o : curses) {
                          const std::string& txt = is_ru ? o.text_ru : o.text_en;
                          char sid[256];
                          std::snprintf(sid, sizeof(sid), "%s##gc%u", txt.c_str(), o.category_id);
                          if (ImGui::Selectable(sid, o.category_id == g.gem_spec.curse_cat_id)) {
                              g.gem_spec.curse_cat_id = o.category_id;
                              g.gem_selected_preset = -1;
                              reconcile_spec();
                              BbUiSfx::Play(BbUiSfx::Sound::Select);
                          }
                      }
                  });

    // 5. Rating Metallic Slider
    const int eff_max = db.EffectiveMaxRating(g.gem_spec.archetype, g.gem_spec.shape, g.gem_spec.primary_cat_id);
    char rtitle[96];
    std::snprintf(rtitle, sizeof(rtitle), T("GEM RATING  (%d - %d)", "РЕЙТИНГ САМОЦВЕТА  (%d - %d)"),
                  meta.min_rating, eff_max);
    DrawTextAt(draw, font, 12.5f, s, ImVec2(lp_x0 + 4.0f * s, y), ColGold(0.84f), rtitle);
    y += 14.0f * s;
    {
        const float rh = 50.0f * s;
        const ImVec2 rp0(lp_x0, y), rp1(lp_x1, y + rh);
        DrawNineSlice(draw, Piece::RowNormal, rp0, rp1, 14.0f, 10.0f * s, 0.86f);
        const float cy = y + rh * 0.5f;
        char rbuf[32];
        std::snprintf(rbuf, sizeof(rbuf), T("Rating %d", "Рейтинг %d"), g.gem_spec.rating);
        DrawTextAt(draw, font, 18.0f, s, ImVec2(rp0.x + 16.0f * s, cy), ColBright(), rbuf);
        const float sl_x = rp0.x + 128.0f * s;
        const float sl_w = std::max(100.0f * s, (rp1.x - 124.0f * s) - sl_x);
        if (InteractiveMetallicSliderInt("##gr_gem_rating", draw, ImVec2(sl_x, cy - 13.0f * s), sl_w,
                                         g.gem_spec.rating, meta.min_rating, eff_max, s, eff_max > meta.min_rating)) {
            g.gem_selected_preset = -1;
            reconcile_spec();
        }
        const char* tier = g.gem_spec.rating >= 20 ? T("Abyssal", "Бездна")
                           : (g.gem_spec.rating >= 15 ? T("Depth 5 FRC", "Глуб. 5 FRC") : T("Standard", "Обычный"));
        DrawTextAt(draw, font, 15.0f, s, ImVec2(rp1.x - 16.0f * s, cy), ColRgba(162, 196, 232, 255), tier, 0.0f, true);
    }

    // ---- RIGHT PAGE: REAL 3D GEM SHAPE SOCKETS & FORGED INSPECTION CARD ----
    DrawSectionHeader(draw, font, rp_x0, rp_x1, y_top + 10.0f * s, s,
                      T("Gem Shape & Forged Inspection", "Форма и предпросмотр"));

    const BbGemStudio::ResolvedGem resolved = db.ValidateAndResolve(g.gem_spec);

    float ry = y_top + 48.0f * s;
    DrawTextAt(draw, font, 13.0f, s, ImVec2(rp_x0 + 4.0f * s, ry), ColGold(0.86f),
               T("IMPRINT SHAPE", "ФОРМА САМОЦВЕТА"));
    ry += 16.0f * s;

    struct ShapeDef {
        BbGemStudio::GemShape shape;
        Piece sprite;
        const char* en;
        const char* ru;
    };
    static constexpr ShapeDef kShapes[5] = {
        {BbGemStudio::GemShape::Radial,   Piece::GemRadial,   "Radial",   "Радиальный"},
        {BbGemStudio::GemShape::Triangle, Piece::GemTriangle, "Triangle", "Треугольный"},
        {BbGemStudio::GemShape::Waning,   Piece::GemWaning,   "Waning",   "Убывающий"},
        {BbGemStudio::GemShape::Circle,   Piece::GemCircular, "Circle",   "Круглый"},
        {BbGemStudio::GemShape::Droplet,  Piece::GemDroplet,  "Droplet",  "Капля"},
    };
    {
        const float sock = 96.0f * s;
        const float step = (rp_w - sock) / 4.0f;
        for (int i = 0; i < 5; ++i) {
            const float sx = rp_x0 + float(i) * step;
            const ImVec2 sp0(sx, ry), sp1(sx + sock, ry + sock);
            const bool legal = db.IsShapeLegal(g.gem_spec.archetype, kShapes[i].shape, g.gem_spec.rating);
            const bool sel = (g.gem_spec.shape == kShapes[i].shape);
            bool hov = false;
            char sid[32];
            std::snprintf(sid, sizeof(sid), "##gr_gshape_%d", i);
            if (HitBox(sid, sp0, sp1, hov, legal)) {
                g.gem_spec.shape = kShapes[i].shape;
                g.gem_selected_preset = -1;
                reconcile_spec();
            }
            DrawPiece(draw, (sel || hov) ? Piece::SlotSel : Piece::SlotBg, sp0, sp1,
                      legal ? (sel ? 1.0f : 0.88f) : 0.36f);
            const float pad = 11.0f * s;
            DrawPiece(draw, kShapes[i].sprite, ImVec2(sp0.x + pad, sp0.y + pad),
                      ImVec2(sp1.x - pad, sp1.y - pad), legal ? 0.98f : 0.30f);
            if (sel && BbGrimoireArt::Has(Piece::GoldFlare)) {
                DrawPiece(draw, Piece::GoldFlare,
                          ImVec2(sp0.x - 10.0f * s, sp1.y - 10.0f * s),
                          ImVec2(sp1.x + 10.0f * s, sp1.y + 10.0f * s), 0.85f);
            }
            DrawTextAt(draw, font, 15.0f, s, ImVec2(sx + sock * 0.5f, sp1.y + 16.0f * s),
                       !legal ? ColDim(0.45f) : (sel ? ColBright() : ColPlain(0.82f)),
                       T(kShapes[i].en, kShapes[i].ru), sock + 16.0f * s, false, true);
        }
        ry += sock + 38.0f * s;
    }

    // Ornate Forged Blood Gem Inspection Card
    const float card_h = 238.0f * s;
    DrawRuledJournalBox(draw, ImVec2(rp_x0, ry), ImVec2(rp_x1, ry + card_h), 0.0f);
    DrawNineSlice(draw, Piece::GothicCard, ImVec2(rp_x0, ry), ImVec2(rp_x1, ry + card_h),
                  28.0f, 22.0f * s, 0.28f);
    {
        const float s_sz = 100.0f * s;
        const ImVec2 sp0(rp_x0 + 22.0f * s, ry + 24.0f * s);
        DrawPiece(draw, Piece::SlotSel, sp0, ImVec2(sp0.x + s_sz, sp0.y + s_sz), 0.96f);
        const Piece active_spr = kShapes[std::clamp(int(g.gem_spec.shape), 0, 4)].sprite;
        DrawPiece(draw, active_spr, ImVec2(sp0.x + 8.0f * s, sp0.y + 8.0f * s),
                  ImVec2(sp0.x + s_sz - 8.0f * s, sp0.y + s_sz - 8.0f * s), 0.98f);

        const float tx = sp0.x + s_sz + 20.0f * s;
        const float max_tw = (rp_x1 - 22.0f * s) - tx;
        const auto& sh_def = kShapes[std::clamp(int(g.gem_spec.shape), 0, 4)];
        if (resolved.valid) {
            DrawTextAt(draw, font, 21.5f, s, ImVec2(tx, ry + 34.0f * s), ColBright(),
                       is_ru ? resolved.display_name_ru.c_str() : resolved.display_name_en.c_str(), max_tw);
            char meta_line[160];
            std::snprintf(meta_line, sizeof(meta_line),
                          T("Rating %d   |   %s", "Рейтинг %d   |   %s"),
                          resolved.rating, T(sh_def.en, sh_def.ru));
            DrawTextAt(draw, font, 15.0f, s, ImVec2(tx, ry + 64.0f * s), ColRgba(162, 196, 232, 255), meta_line, max_tw);
            draw->AddLine(ImVec2(tx, ry + 84.0f * s), ImVec2(rp_x1 - 22.0f * s, ry + 84.0f * s),
                          ColRgba(132, 126, 114, 110), 1.0f);

            float ey = ry + 106.0f * s;
            std::string p_line = std::string("+ ") + (is_ru ? resolved.primary_ru : resolved.primary_en);
            DrawTextAt(draw, font, 18.5f, s, ImVec2(tx, ey), ColPlain(), p_line.c_str(), max_tw);
            ey += 28.0f * s;
            if (!resolved.secondary_en.empty()) {
                std::string s_line = std::string("+ ") + (is_ru ? resolved.secondary_ru : resolved.secondary_en);
                DrawTextAt(draw, font, 17.5f, s, ImVec2(tx, ey), ColRgba(168, 204, 240, 255), s_line.c_str(), max_tw);
                ey += 28.0f * s;
            }
            if (!resolved.curse_en.empty()) {
                std::string c_line = std::string("- ") + (is_ru ? resolved.curse_ru : resolved.curse_en);
                DrawTextAt(draw, font, 17.5f, s, ImVec2(tx, ey), ColCrimson(), c_line.c_str(), max_tw);
            }
        } else {
            DrawTextAt(draw, font, 19.0f, s, ImVec2(tx, ry + 48.0f * s), ColCrimson(),
                       is_ru ? resolved.error_ru.c_str() : resolved.error_en.c_str(), max_tw);
        }
        // Genuine drop source footer inside the card
        DrawTextAt(draw, font, 14.0f, s, ImVec2(rp_x0 + 22.0f * s, ry + card_h - 22.0f * s), ColDim(0.90f),
                   is_ru ? meta.source_ru : meta.source_en, rp_w - 44.0f * s);
    }
    ry += card_h + 26.0f * s;

    // 1:1 unstretched ornate divider
    DrawOrnateDivider(draw, rp_x0, rp_x1, ry, s, false, 0.88f);
    ry += 28.0f * s;

    // Spawn x1 & Spawn x3 CTAs
    auto spawn_n = [&](int n) {
        if (!resolved.valid || !can_spawn) return;
        bool any_ok = false;
        for (int i = 0; i < n; ++i) {
            if (BbItemSpawner::QueueSpawnCustomGem(resolved.template_gen_id, resolved.shape_mask,
                                                   resolved.effects, resolved.display_name_en,
                                                   resolved.display_name_ru)) {
                any_ok = true;
            }
        }
        if (any_ok && cb.show_toast) {
            char toast[256];
            const std::string& gtitle = is_ru ? resolved.display_name_ru : resolved.display_name_en;
            if (n > 1) {
                std::snprintf(toast, sizeof(toast), T("Crafted %s x%d", "Создано: %s x%d"), gtitle.c_str(), n);
            } else {
                std::snprintf(toast, sizeof(toast), T("Crafted %s", "Создано: %s"), gtitle.c_str());
            }
            cb.show_toast(toast, 2.5f);
        }
    };

    const bool ready = can_spawn && resolved.valid;
    const float x3_w = 200.0f * s;
    const float gap = 16.0f * s;
    const float main_w = (rp_w - 40.0f * s) - x3_w - gap;
    const float btn_h = 54.0f * s;
    const ImVec2 b0(rp_x0 + 20.0f * s, ry), b1(b0.x + main_w, ry + btn_h);
    bool h_main = false, h_x3 = false;
    if (HitBox("##gr_spawn_gem1", b0, b1, h_main, ready, BbUiSfx::Sound::Confirm)) {
        spawn_n(1);
    }
    if (ready) {
        DrawRowSelectedAligned(draw, b0, b1, s, true, false, h_main ? 1.0f : 0.94f);
    } else {
        DrawNineSlice(draw, Piece::RowNormal, b0, b1, 14.0f, 10.0f * s, 0.48f);
    }
    DrawTextAt(draw, font, 21.0f, s, ImVec2(b0.x + main_w * 0.5f, b0.y + btn_h * 0.5f),
               ready ? ColBright() : ColDim(0.60f),
               T("SPAWN BLOOD GEM", "ВЫДАТЬ САМОЦВЕТ"), main_w - 16.0f * s, false, true);

    const ImVec2 x0(b1.x + gap, ry), x1(x0.x + x3_w, ry + btn_h);
    if (HitBox("##gr_spawn_gem3", x0, x1, h_x3, ready, BbUiSfx::Sound::Confirm)) {
        spawn_n(3);
    }
    DrawButtonVisual(draw, x0, x1, T("Spawn x3", "Выдать x3"), Piece::Count, false, h_x3, ready, s, font, 18.0f);

    const std::string& lmsg = is_ru ? sp_status.last_message_ru : sp_status.last_message_en;
    DrawTextAt(draw, font, 14.5f, s, ImVec2(rp_x0 + rp_w * 0.5f, b1.y + 24.0f * s),
               !lmsg.empty() ? (sp_status.last_error ? ColCrimson() : ColOnlineDot())
                             : (!can_spawn ? ColCrimson() : ColDim(0.85f)),
               !lmsg.empty() ? lmsg.c_str()
                             : (sp_status.online_blocked
                                    ? T("Disabled while Online Co-op is active.", "Отключено в онлайн кооперативе.")
                                    : (!sp_status.in_world
                                           ? T("Load into a character save to spawn Blood Gems.",
                                               "Загрузите сохранение персонажа для выдачи самоцветов.")
                                           : T("Delivered directly into your Blood Gem inventory.",
                                               "Выдаётся напрямую в инвентарь самоцветов."))),
               rp_w - 16.0f * s, false, true);
}

// =============================================================================
// TAB 2: ITEM SPAWNER (Native Grimoire Matrix Grid & List + Official Icons!)
// =============================================================================
void DrawItemsNative(ImDrawList* draw, const GrimoireLayout& l, ImFont* font, float y_top,
                     float y_bot, const Callbacks& cb) {
    const float s = l.scale;
    const bool is_ru = (BbSettings::Get().menu_language == BbSettings::MenuLanguage::Russian);
    const auto& catalog = BbItemSpawner::GetCatalog();
    const auto status = BbItemSpawner::GetStatus();
    const bool can_spawn = status.hooks_ready && status.in_world && !status.online_blocked;

    const float hx0 = l.inner_x0;
    const float hx1 = l.inner_x1;
    const float hw  = hx1 - hx0;

    auto& cfg = BbSettings::Get();
    bool is_grid = (cfg.spawner_view_mode.load(std::memory_order_relaxed) != BbSettings::SpawnerViewList);

    // ---- TOOLBAR ROW 1: Search Box + Clear + [Grid] / [List] Switcher ----
    float y = y_top - 4.0f * s;
    const float bar_h = 36.0f * s;
    const float tog_bw = 94.0f * s;
    const float tog_gap = 6.0f * s;
    const float tog_total = tog_bw * 2.0f + tog_gap;
    const float clear_w = 78.0f * s;
    const float search_w = std::max(140.0f * s, hw - tog_total - clear_w - 22.0f * s);

    {
        // Search InputText framed in authentic Bloodborne style
        ScopedGrimoireStyle st(s);
        ImGui::PushFont(font, 16.0f * FontRatio(s));
        ImGui::SetCursorScreenPos(ImVec2(hx0, y));
        ImGui::SetNextItemWidth(search_w);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(12.0f * s, 8.0f * s));
        ImGui::InputTextWithHint(
            "##gr_item_search",
            T("Search item, weapon, armor, chalice, rune (EN / RU)...",
              "Поиск: оружие, броня, расходник, материал, чаша, руна..."),
            g.item_search, sizeof(g.item_search));
        ImGui::PopStyleVar();
        ImGui::PopFont();
    }

    // Clear search pill
    {
        const ImVec2 cp0(hx0 + search_w + 8.0f * s, y);
        const ImVec2 cp1(cp0.x + clear_w, y + bar_h);
        bool hov = false;
        if (HitBox("##gr_item_clr", cp0, cp1, hov)) {
            g.item_search[0] = '\0';
        }
        DrawInsetPill(draw, cp0, cp1, T("Clear", "Сброс"), hov, font, 14.5f, s);
    }

    // [Grid] / [List] View Mode Switcher with crisp drawn icons
    {
        const float tx0 = hx1 - tog_total;
        for (int i = 0; i < 2; ++i) {
            const bool act = (i == 0) ? is_grid : !is_grid;
            const ImVec2 p0(tx0 + float(i) * (tog_bw + tog_gap), y);
            const ImVec2 p1(p0.x + tog_bw, y + bar_h);
            bool hov = false;
            if (HitBox(i == 0 ? "##gr_view_grid" : "##gr_view_list", p0, p1, hov)) {
                is_grid = (i == 0);
                cfg.spawner_view_mode = is_grid ? BbSettings::SpawnerViewGrid : BbSettings::SpawnerViewList;
                BbSettings::Save();
            }
            if (act || hov) {
                DrawRowSelectedAligned(draw, p0, p1, s, false, false, act ? 1.0f : 0.72f);
            } else {
                DrawNineSlice(draw, Piece::RowNormal, p0, p1, 12.0f, 9.0f * s, 0.84f);
            }
            const ImU32 gcol = act ? ColBright() : ColDim();
            const float gx = p0.x + 13.0f * s;
            const float gy = p0.y + 11.0f * s;
            if (i == 0) {
                // 3x3 matrix icon
                for (int r = 0; r < 3; ++r) {
                    for (int c = 0; c < 3; ++c) {
                        const float rx = gx + float(c) * 5.0f * s;
                        const float ry = gy + float(r) * 5.0f * s;
                        draw->AddRectFilled(ImVec2(rx, ry), ImVec2(rx + 3.2f * s, ry + 3.2f * s), gcol);
                    }
                }
            } else {
                // 3 horizontal list rows icon
                for (int r = 0; r < 3; ++r) {
                    const float ry = gy + float(r) * 5.0f * s;
                    draw->AddRectFilled(ImVec2(gx, ry), ImVec2(gx + 3.2f * s, ry + 2.6f * s), gcol);
                    draw->AddRectFilled(ImVec2(gx + 6.0f * s, ry + 0.4f * s),
                                        ImVec2(gx + 16.5f * s, ry + 2.4f * s), gcol);
                }
            }
            DrawTextAt(draw, font, 14.5f, s, ImVec2(p0.x + 38.0f * s, p0.y + bar_h * 0.5f),
                       act ? ColBright() : ColPlain(),
                       i == 0 ? T("Grid", "Сетка") : T("List", "Список"));
        }
    }
    y += bar_h + 12.0f * s;

    // ---- TOOLBAR ROW 2: Category Pills + Live Match Count ----
    struct CatDef {
        int filter; // -1 = All
        const char* en;
        const char* ru;
    };
    static constexpr CatDef kCats[] = {
        {int(BbItemSpawner::Category::Weapons),     "Weapons",     "Оружие"},
        {int(BbItemSpawner::Category::Armor),       "Armor",       "Броня"},
        {int(BbItemSpawner::Category::Consumables), "Consumables", "Расходники"},
        {int(BbItemSpawner::Category::Materials),   "Materials",   "Материалы"},
        {int(BbItemSpawner::Category::Chalices),    "Chalices",    "Чаши"},
        {int(BbItemSpawner::Category::Runes),       "Runes",       "Руны"},
        {int(BbItemSpawner::Category::KeyItems),    "Key Items",   "Ключевые"},
        {-1,                                        "All",         "Все"},
    };

    const float cat_h = 34.0f * s;
    float cx = hx0;
    const float fr = FontRatio(s);
    for (int i = 0; i < int(std::size(kCats)); ++i) {
        const char* lbl = T(kCats[i].en, kCats[i].ru);
        ImGui::PushFont(font, 15.0f * fr);
        const float cw = ImGui::CalcTextSize(lbl).x + 26.0f * s;
        ImGui::PopFont();
        const ImVec2 cp0(cx, y), cp1(cx + cw, y + cat_h);
        const bool act = (g.item_cat == i);
        bool hov = false;
        char cid[32];
        std::snprintf(cid, sizeof(cid), "##gr_icat_%d", i);
        if (HitBox(cid, cp0, cp1, hov)) {
            g.item_cat = i;
        }
        if (act || hov) {
            DrawRowSelectedAligned(draw, cp0, cp1, s, false, false, act ? 1.0f : 0.70f);
        } else {
            DrawNineSlice(draw, Piece::RowNormal, cp0, cp1, 12.0f, 9.0f * s, 0.82f);
        }
        DrawTextAt(draw, font, 15.0f, s, ImVec2(cp0.x + cw * 0.5f, cp0.y + cat_h * 0.5f),
                   act ? ColBright() : ColPlain(), lbl, cw - 8.0f * s, false, true);
        cx += cw + 8.0f * s;
    }

    // Filter catalog matches
    const int active_filter = kCats[std::clamp(g.item_cat, 0, int(std::size(kCats)) - 1)].filter;
    const std::string folded_q = BbItemSpawner::FoldUtf8Lower(g.item_search);
    std::vector<std::size_t> matches;
    matches.reserve(catalog.size());
    for (std::size_t i = 0; i < catalog.size(); ++i) {
        const auto& e = catalog[i];
        if (active_filter >= 0 && int(e.category) != active_filter) {
            continue;
        }
        if (!BbItemSpawner::MatchesQuery(e, folded_q)) {
            continue;
        }
        matches.push_back(i);
    }

    char cnt_buf[96];
    std::snprintf(cnt_buf, sizeof(cnt_buf),
                  T("%zu items  |  %s", "%zu предм.  |  %s"),
                  matches.size(),
                  is_grid ? T("Matrix Grid", "Матрица") : T("List + Icons", "Список"));
    DrawTextAt(draw, font, 14.5f, s, ImVec2(hx1 - 4.0f * s, y + cat_h * 0.5f), ColDim(), cnt_buf,
               260.0f * s, true);
    y += cat_h + 14.0f * s;

    // Shared spawn helper (with toast + Confirm SFX)
    auto spawn_entry = [&](const BbItemSpawner::CatalogEntry& e) {
        if (!can_spawn) return;
        const std::uint8_t eff_upg =
            (e.category == BbItemSpawner::Category::Weapons)
                ? static_cast<std::uint8_t>(std::min<int>(g.item_weapon_lvl, int(e.max_upgrade)))
                : std::uint8_t(0);
        const std::uint32_t eff_cnt =
            (e.max_stack > 1u)
                ? static_cast<std::uint32_t>(std::clamp<int>(g.item_qty, 1, int(e.max_stack)))
                : 1u;
        if (BbItemSpawner::QueueSpawnItem(e.category, e.raw_id, eff_cnt, eff_upg, e.name_en, e.name_ru)) {
            BbUiSfx::Play(BbUiSfx::Sound::Confirm);
            if (cb.show_toast) {
                const std::string& nm = is_ru ? e.name_ru : e.name_en;
                char toast[256];
                if (e.category == BbItemSpawner::Category::Weapons && eff_upg > 0) {
                    std::snprintf(toast, sizeof(toast), T("Spawned %s +%u", "Выдано: %s +%u"),
                                  nm.c_str(), static_cast<unsigned>(eff_upg));
                } else if (eff_cnt > 1u) {
                    std::snprintf(toast, sizeof(toast), T("Spawned %s x%u", "Выдано: %s x%u"),
                                  nm.c_str(), static_cast<unsigned>(eff_cnt));
                } else {
                    std::snprintf(toast, sizeof(toast), T("Spawned %s", "Выдано: %s"), nm.c_str());
                }
                cb.show_toast(toast, 2.2f);
            }
        }
    };

    auto grant_echoes = [&](int amt) {
        if (!can_spawn) return;
        if (BbItemSpawner::QueueAddEchoes(amt)) {
            BbUiSfx::Play(BbUiSfx::Sound::Confirm);
            if (cb.show_toast) {
                char toast[128];
                std::snprintf(toast, sizeof(toast), T("Queued +%d Blood Echoes", "Начислено +%d отголосков крови"), amt);
                cb.show_toast(toast, 2.2f);
            }
        }
    };

    auto cat_label = [&](BbItemSpawner::Category cat) -> const char* {
        switch (cat) {
        case BbItemSpawner::Category::Weapons:     return T("Weapons", "Оружие");
        case BbItemSpawner::Category::Armor:       return T("Armor", "Броня");
        case BbItemSpawner::Category::Consumables: return T("Consumables", "Расходники");
        case BbItemSpawner::Category::Materials:   return T("Materials", "Материалы");
        case BbItemSpawner::Category::Chalices:    return T("Chalices", "Чаши");
        case BbItemSpawner::Category::Runes:       return T("Caryll Rune", "Руна Кэрилла");
        case BbItemSpawner::Category::KeyItems:    return T("Key Item", "Ключевой предмет");
        default: return "";
        }
    };

    if (catalog.empty()) {
        DrawTextAt(draw, font, 18.0f, s, ImVec2(hx0 + 12.0f * s, y + 40.0f * s), ColCrimson(),
                   T("Could not load item catalog from dvdroot_ps4/param/gameparam/gameparam.parambnd.dcx.",
                     "Не удалось загрузить каталог предметов из локальных файлов игры."));
        return;
    }

    // Ensure selected item exists inside current filtered matches
    std::size_t sel_match_pos = 0;
    bool found_sel = false;
    for (std::size_t i = 0; i < matches.size(); ++i) {
        if (catalog[matches[i]].raw_id == g.item_selected_id) {
            sel_match_pos = i;
            found_sel = true;
            break;
        }
    }
    if (!found_sel && !matches.empty()) {
        g.item_selected_id = catalog[matches[0]].raw_id;
        sel_match_pos = 0;
    }

    // =========================================================================
    // VIEW MODE A: MATRIX / GRID VIEW (Left 8-Col Icon Grid + Right Inspector)
    // =========================================================================
    if (is_grid) {
        const float gap_pan = 22.0f * s;
        const float right_w = std::clamp(hw * 0.345f, 440.0f * s, 560.0f * s);
        const float left_w  = hw - right_w - gap_pan;
        const ImVec2 gp0(hx0, y), gp1(hx0 + left_w, y_bot);
        const ImVec2 rp0(gp1.x + gap_pan, y), rp1(hx1, y_bot);

        // ---- LEFT MATRIX GRID PANEL ----
        DrawRuledJournalBox(draw, gp0, gp1, 0.0f);
        DrawNineSlice(draw, Piece::GothicCard, gp0, gp1, 28.0f, 22.0f * s, 0.24f);

        const float pad_x = 14.0f * s;
        const float pad_y = 14.0f * s;
        ImGui::SetCursorScreenPos(ImVec2(gp0.x + pad_x, gp0.y + pad_y));
        {
            ScopedGrimoireStyle st(s);
            if (ImGui::BeginChild("##gr_items_grid_scroll",
                                  ImVec2((gp1.x - gp0.x) - 2.0f * pad_x, (gp1.y - gp0.y) - 2.0f * pad_y),
                                  ImGuiChildFlags_None, ImGuiWindowFlags_AlwaysVerticalScrollbar)) {
                ImDrawList* cdraw = ImGui::GetWindowDrawList();
                const float avail_w = std::max(80.0f, ImGui::GetContentRegionAvail().x - 4.0f * s);
                const float cgap = 9.0f * s;
                const int cols = std::clamp(int(std::floor((avail_w + cgap) / (112.0f * s))), 4, 10);
                const float cell = std::floor((avail_w - float(cols - 1) * cgap) / float(cols));
                const int total_rows = int((matches.size() + std::size_t(cols) - 1u) / std::size_t(cols));

                if (matches.empty()) {
                    const ImVec2 origin = ImGui::GetCursorScreenPos();
                    DrawTextAt(cdraw, font, 17.0f, s, ImVec2(origin.x + 12.0f * s, origin.y + 24.0f * s),
                               ColDim(), T("No items match your filter.", "По вашему запросу предметы не найдены."));
                } else {
                    const ImVec2 grid_origin = ImGui::GetCursorScreenPos();
                    ImGuiListClipper clipper;
                    clipper.Begin(total_rows, cell + cgap);
                    while (clipper.Step()) {
                        for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r) {
                            const float row_y = grid_origin.y + float(r) * (cell + cgap);
                            for (int c = 0; c < cols; ++c) {
                                const std::size_t mi = std::size_t(r * cols + c);
                                if (mi >= matches.size()) break;
                                const auto& e = catalog[matches[mi]];
                                const float cx0 = grid_origin.x + float(c) * (cell + cgap);
                                const ImVec2 sp0(cx0, row_y), sp1(cx0 + cell, row_y + cell);

                                ImGui::SetCursorScreenPos(sp0);
                                char idbuf[32];
                                std::snprintf(idbuf, sizeof(idbuf), "##gcell_%zu", mi);
                                const bool clicked = ImGui::InvisibleButton(idbuf, ImVec2(cell, cell));
                                const bool hov = ImGui::IsItemHovered();
                                const bool dbl = hov && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                                const ImGuiID iid = ImGui::GetItemID();
                                if (hov && iid != g.last_hovered_id) {
                                    g.last_hovered_id = iid;
                                    BbUiSfx::Play(BbUiSfx::Sound::Hover);
                                }
                                if (clicked) {
                                    g.item_selected_id = e.raw_id;
                                    sel_match_pos = mi;
                                    BbUiSfx::Play(BbUiSfx::Sound::Select);
                                }
                                if (dbl) {
                                    g.item_selected_id = e.raw_id;
                                    spawn_entry(e);
                                }

                                const bool sel = (e.raw_id == g.item_selected_id);
                                DrawPiece(cdraw, (sel || hov) ? Piece::SlotSel : Piece::SlotBg, sp0, sp1,
                                          sel ? 1.0f : (hov ? 0.96f : 0.88f));
                                const float ip = 9.0f * s;
                                const bool is_rune = (e.category == BbItemSpawner::Category::Runes);
                                BbGrimoireArt::DrawItemIcon(cdraw, e.icon_id, is_rune,
                                                            ImVec2(sp0.x + ip, sp0.y + ip),
                                                            ImVec2(sp1.x - ip, sp1.y - ip), 0.98f);
                                if (sel && BbGrimoireArt::Has(Piece::GoldFlare)) {
                                    DrawPiece(cdraw, Piece::GoldFlare,
                                              ImVec2(sp0.x - 8.0f * s, sp1.y - 9.0f * s),
                                              ImVec2(sp1.x + 8.0f * s, sp1.y + 9.0f * s), 0.86f);
                                }

                                // Compact corner badge ("U", "L", "Oath", "+20%", etc.)
                                if (!e.badge.empty()) {
                                    const char* btxt = (e.is_oath_rune && is_ru) ? "Клятва" : e.badge.c_str();
                                    ImGui::PushFont(font, 11.5f * fr);
                                    const ImVec2 bts = ImGui::CalcTextSize(btxt);
                                    const float bw = bts.x + 8.0f * s;
                                    const float bh = 16.0f * s;
                                    const ImVec2 bp0(sp1.x - bw - 4.0f * s, sp1.y - bh - 4.0f * s);
                                    const ImVec2 bp1(sp1.x - 4.0f * s, sp1.y - 4.0f * s);
                                    cdraw->AddRectFilled(bp0, bp1,
                                                         e.is_oath_rune ? ColRgba(16, 36, 40, 218)
                                                                        : ColRgba(12, 14, 18, 210));
                                    cdraw->AddRect(bp0, bp1,
                                                   e.is_oath_rune ? ColRgba(132, 208, 214, 190)
                                                                  : ColRgba(188, 166, 118, 155),
                                                   0.0f, 0, 1.0f);
                                    cdraw->AddText(ImVec2(bp0.x + (bw - bts.x) * 0.5f,
                                                          bp0.y + (bh - bts.y) * 0.5f),
                                                   e.is_oath_rune ? ColRgba(146, 218, 222, 255) : ColBright(),
                                                   btxt);
                                    ImGui::PopFont();
                                }

                                // Crisp Bloodborne hover tooltip
                                if (hov) {
                                    ImGui::PushFont(font, 15.0f * fr);
                                    if (ImGui::BeginTooltip()) {
                                        const std::string& nm = is_ru ? e.name_ru : e.name_en;
                                        const std::string& ds = is_ru ? e.desc_ru : e.desc_en;
                                        ImGui::TextColored(HdrAwareColor(ImVec4(0.97f, 0.91f, 0.76f, 1.0f)),
                                                           "%s", nm.c_str());
                                        if (!ds.empty()) {
                                            ImGui::PushTextWrapPos(320.0f * s);
                                            ImGui::TextColored(HdrAwareColor(ImVec4(0.76f, 0.74f, 0.69f, 1.0f)),
                                                               "%s", ds.c_str());
                                            ImGui::PopTextWrapPos();
                                        }
                                        ImGui::EndTooltip();
                                    }
                                    ImGui::PopFont();
                                }
                            }
                        }
                    }
                    // Reserve full scrollable height for ImGui scrollbar
                    ImGui::SetCursorScreenPos(ImVec2(grid_origin.x, grid_origin.y + float(total_rows) * (cell + cgap)));
                    ImGui::Dummy(ImVec2(1.0f, 2.0f * s));
                }
            }
            ImGui::EndChild();
        }

        // ---- RIGHT INSPECTION & SPAWN PANEL ----
        DrawRuledJournalBox(draw, rp0, rp1, 0.0f);
        DrawNineSlice(draw, Piece::GothicCard, rp0, rp1, 28.0f, 22.0f * s, 0.26f);

        const float rpad = 22.0f * s;
        const float inner_rw = (rp1.x - rp0.x) - 2.0f * rpad;
        if (!matches.empty()) {
            const auto& sel_e = catalog[matches[sel_match_pos]];
            const bool is_rune = (sel_e.category == BbItemSpawner::Category::Runes);
            const std::string& sel_name = is_ru ? sel_e.name_ru : sel_e.name_en;
            const std::string& sel_desc = is_ru ? sel_e.desc_ru : sel_e.desc_en;

            // Showcase 128x128 SlotSel + full 80x80 official sprite
            const float sc = 128.0f * s;
            const ImVec2 sp0(rp0.x + rpad, rp0.y + rpad);
            DrawPiece(draw, Piece::SlotSel, sp0, ImVec2(sp0.x + sc, sp0.y + sc), 0.98f);
            const float sp_in = 10.0f * s;
            BbGrimoireArt::DrawItemIcon(draw, sel_e.icon_id, is_rune,
                                        ImVec2(sp0.x + sp_in, sp0.y + sp_in),
                                        ImVec2(sp0.x + sc - sp_in, sp0.y + sc - sp_in), 0.99f);

            const float tx = sp0.x + sc + 18.0f * s;
            const float tw = (rp1.x - rpad) - tx;
            DrawTextAt(draw, font, 22.0f, s, ImVec2(tx, sp0.y + 20.0f * s), ColBright(), sel_name.c_str(), tw);
            char sub[128];
            std::snprintf(sub, sizeof(sub), "%s   |   ID %u",
                          sel_e.is_oath_rune ? T("Covenant Oath Rune", "Руна Клятвы") : cat_label(sel_e.category),
                          sel_e.raw_id);
            DrawTextAt(draw, font, 14.5f, s, ImVec2(tx, sp0.y + 50.0f * s),
                       sel_e.is_oath_rune ? ColRgba(146, 218, 222, 255) : ColGold(), sub, tw);
            draw->AddLine(ImVec2(tx, sp0.y + 70.0f * s), ImVec2(rp1.x - rpad, sp0.y + 70.0f * s),
                          ColRgba(132, 126, 114, 110), 1.0f);

            // Wrapped official description inside right showcase area
            {
                const char* dstr = !sel_desc.empty()
                                       ? sel_desc.c_str()
                                       : (sel_e.category == BbItemSpawner::Category::Weapons
                                              ? T("Trick Weapon / Firearm (+0 to +10 upgradeable)",
                                                  "Оружие охотника (заточка от +0 до +10)")
                                              : T("Bloodborne hunter item.", "Предмет охотника Bloodborne."));
                ImGui::PushFont(font, 15.0f * fr);
                draw->AddText(font, 15.0f * fr, ImVec2(tx, sp0.y + 80.0f * s), ColPlain(0.90f),
                              dstr, nullptr, std::max(40.0f, tw));
                ImGui::PopFont();
            }

            // Context-aware Upgrade / Quantity / Delivery Controls
            float cy = sp0.y + sc + 24.0f * s;
            char cta_txt[192];
            if (sel_e.category == BbItemSpawner::Category::Weapons && sel_e.max_upgrade > 0u) {
                g.item_weapon_lvl = std::clamp(g.item_weapon_lvl, 0, int(sel_e.max_upgrade));
                DrawTextAt(draw, font, 12.5f, s, ImVec2(rp0.x + rpad, cy), ColGold(0.88f),
                           T("WEAPON UPGRADE LEVEL", "УРОВЕНЬ ЗАТОЧКИ ОРУЖИЯ"));
                cy += 18.0f * s;
                const float sl_w = inner_rw - 56.0f * s;
                InteractiveMetallicSliderInt("##gr_item_wupg", draw, ImVec2(rp0.x + rpad, cy), sl_w,
                                             g.item_weapon_lvl, 0, int(sel_e.max_upgrade), s, true);
                char ubuf[16];
                std::snprintf(ubuf, sizeof(ubuf), "+%d", g.item_weapon_lvl);
                DrawTextAt(draw, font, 20.0f, s, ImVec2(rp1.x - rpad, cy + 13.0f * s), ColBright(),
                           ubuf, 0.0f, true);
                cy += 34.0f * s;

                static constexpr int kLvls[5] = {0, 3, 6, 9, 10};
                const float pgap = 7.0f * s;
                const float pw = (inner_rw - 4.0f * pgap) / 5.0f;
                for (int i = 0; i < 5; ++i) {
                    const int lv = kLvls[i];
                    const bool ok = lv <= int(sel_e.max_upgrade);
                    const ImVec2 p0(rp0.x + rpad + float(i) * (pw + pgap), cy);
                    const ImVec2 p1(p0.x + pw, cy + 30.0f * s);
                    bool hov = false;
                    char bid[24];
                    std::snprintf(bid, sizeof(bid), "##gr_wl_%d", lv);
                    if (HitBox(bid, p0, p1, hov, ok)) {
                        g.item_weapon_lvl = lv;
                    }
                    char lb[16];
                    std::snprintf(lb, sizeof(lb), "+%d", lv);
                    DrawInsetPill(draw, p0, p1, lb, (g.item_weapon_lvl == lv) || hov, font, 14.5f, s,
                                  ok ? ((g.item_weapon_lvl == lv) ? ColBright() : ColPlain()) : ColDim(0.45f));
                }
                cy += 52.0f * s;
                if (g.item_weapon_lvl > 0) {
                    std::snprintf(cta_txt, sizeof(cta_txt), T("SPAWN  +%d", "ВЫДАТЬ  +%d"), g.item_weapon_lvl);
                } else {
                    std::snprintf(cta_txt, sizeof(cta_txt), "%s", T("SPAWN WEAPON", "ВЫДАТЬ ОРУЖИЕ"));
                }
            } else if (sel_e.max_stack > 1u) {
                g.item_qty = std::clamp(g.item_qty, 1, int(sel_e.max_stack));
                DrawTextAt(draw, font, 12.5f, s, ImVec2(rp0.x + rpad, cy), ColGold(0.88f),
                           T("QUANTITY", "КОЛИЧЕСТВО"));
                cy += 18.0f * s;
                const float sl_w = inner_rw - 62.0f * s;
                InteractiveMetallicSliderInt("##gr_item_qty", draw, ImVec2(rp0.x + rpad, cy), sl_w,
                                             g.item_qty, 1, int(sel_e.max_stack), s, true);
                char qbuf[16];
                std::snprintf(qbuf, sizeof(qbuf), "x%d", g.item_qty);
                DrawTextAt(draw, font, 20.0f, s, ImVec2(rp1.x - rpad, cy + 13.0f * s), ColBright(),
                           qbuf, 0.0f, true);
                cy += 34.0f * s;

                static constexpr int kQtys[4] = {1, 10, 50, 99};
                const float pgap = 8.0f * s;
                const float pw = (inner_rw - 3.0f * pgap) / 4.0f;
                for (int i = 0; i < 4; ++i) {
                    const int qv = std::min<int>(kQtys[i], int(sel_e.max_stack));
                    const ImVec2 p0(rp0.x + rpad + float(i) * (pw + pgap), cy);
                    const ImVec2 p1(p0.x + pw, cy + 30.0f * s);
                    bool hov = false;
                    char bid[24];
                    std::snprintf(bid, sizeof(bid), "##gr_qt_%d", i);
                    if (HitBox(bid, p0, p1, hov)) {
                        g.item_qty = qv;
                    }
                    char lb[16];
                    std::snprintf(lb, sizeof(lb), "x%d", qv);
                    DrawInsetPill(draw, p0, p1, lb, (g.item_qty == qv) || hov, font, 14.5f, s);
                }
                cy += 52.0f * s;
                std::snprintf(cta_txt, sizeof(cta_txt), T("SPAWN ITEM  x%d", "ВЫДАТЬ  x%d"), g.item_qty);
            } else {
                DrawTextAt(draw, font, 12.5f, s, ImVec2(rp0.x + rpad, cy), ColGold(0.88f),
                           T("DELIVERY TARGET", "ПОЛУЧЕНИЕ"));
                cy += 18.0f * s;
                const ImVec2 dp0(rp0.x + rpad, cy), dp1(rp1.x - rpad, cy + 40.0f * s);
                DrawNineSlice(draw, Piece::RowNormal, dp0, dp1, 12.0f, 9.0f * s, 0.84f);
                const char* info = (sel_e.category == BbItemSpawner::Category::KeyItems)
                                       ? T("Key Item - may skip quest steps if spawned early",
                                           "Ключевой предмет - может сбить этапы квестов")
                                       : T("Hunter Inventory  (Overflow -> Dream Storage)",
                                           "Инвентарь охотника (излишки -> сундук Сна)");
                DrawTextAt(draw, font, 14.5f, s, ImVec2(dp0.x + 14.0f * s, dp0.y + 20.0f * s),
                           (sel_e.category == BbItemSpawner::Category::KeyItems) ? ColCrimson() : ColPlain(),
                           info, inner_rw - 24.0f * s);
                cy += 64.0f * s;
                std::snprintf(cta_txt, sizeof(cta_txt), "%s", T("SPAWN ITEM", "ВЫДАТЬ ПРЕДМЕТ"));
            }

            // Strictly 1:1 unstretched divider
            DrawOrnateDivider(draw, rp0.x + rpad, rp1.x - rpad, cy, s, false, 0.84f);
            cy += 26.0f * s;

            // Grand Gold-Halo SPAWN CTA
            const float cta_h = 52.0f * s;
            const ImVec2 b0(rp0.x + rpad, cy), b1(rp1.x - rpad, cy + cta_h);
            bool hov_sp = false;
            if (HitBox("##gr_spawn_selected_item", b0, b1, hov_sp, can_spawn, BbUiSfx::Sound::Count)) {
                spawn_entry(sel_e);
            }
            if (can_spawn) {
                DrawRowSelectedAligned(draw, b0, b1, s, true, false, hov_sp ? 1.0f : 0.94f);
            } else {
                DrawNineSlice(draw, Piece::RowNormal, b0, b1, 14.0f, 10.0f * s, 0.48f);
            }
            DrawTextAt(draw, font, 20.0f, s, ImVec2(b0.x + inner_rw * 0.5f, b0.y + cta_h * 0.5f),
                       can_spawn ? ColBright() : ColDim(0.60f), cta_txt, inner_rw - 16.0f * s, false, true);

            const std::string& lmsg = is_ru ? status.last_message_ru : status.last_message_en;
            DrawTextAt(draw, font, 13.5f, s, ImVec2(rp0.x + (rp1.x - rp0.x) * 0.5f, b1.y + 20.0f * s),
                       !can_spawn ? ColCrimson()
                                  : (!lmsg.empty() ? (status.last_error ? ColCrimson() : ColOnlineDot()) : ColDim(0.85f)),
                       status.online_blocked
                           ? T("Disabled while Online Co-op is active.", "Отключено в онлайн кооперативе.")
                           : (!status.in_world
                                  ? T("Load a save to spawn items.", "Загрузите сохранение для выдачи.")
                                  : (!lmsg.empty()
                                         ? lmsg.c_str()
                                         : T("Double-click any icon in the grid to spawn instantly.",
                                             "Двойной клик по любой иконке выдаёт предмет сразу."))),
                       inner_rw, false, true);
        }

        // ---- BLOOD ECHOES QUICK-GRANT FOOTER INSIDE RIGHT PANEL ----
        {
            float ey = rp1.y - 116.0f * s;
            DrawOrnateDivider(draw, rp0.x + rpad, rp1.x - rpad, ey, s, false, 0.72f);
            ey += 18.0f * s;
            const float ec_ic = 26.0f * s;
            DrawPiece(draw, Piece::StatEchoes, ImVec2(rp0.x + rpad, ey),
                      ImVec2(rp0.x + rpad + ec_ic, ey + ec_ic), 0.96f);
            DrawTextAt(draw, font, 15.5f, s, ImVec2(rp0.x + rpad + ec_ic + 8.0f * s, ey + ec_ic * 0.5f),
                       ColGold(), T("Blood Echoes:", "Отголоски:"));
            const std::string ec_str = status.in_world ? FormatIntWithCommas(status.current_echoes) : std::string("-");
            DrawTextAt(draw, font, 15.5f, s, ImVec2(rp1.x - rpad, ey + ec_ic * 0.5f),
                       ColOnlineDot(), ec_str.c_str(), 0.0f, true);
            ey += 34.0f * s;

            const float gap_e = 6.0f * s;
            const float add_w = 72.0f * s;
            const float inp_w = 96.0f * s;
            const float qbtn_w = std::max(54.0f * s, (inner_rw - add_w - inp_w - 4.0f * gap_e) / 3.0f);
            const float eh = 32.0f * s;
            float ex = rp0.x + rpad;
            struct EchoBtn { const char* id; const char* lbl; int amt; };
            static constexpr EchoBtn kEb[3] = {
                {"##gr_ec10k",  "+10K",  10'000},
                {"##gr_ec100k", "+100K", 100'000},
                {"##gr_ec1m",   "+1M",   1'000'000},
            };
            for (const auto& eb : kEb) {
                const ImVec2 p0(ex, ey), p1(ex + qbtn_w, ey + eh);
                bool hov = false;
                if (HitBox(eb.id, p0, p1, hov, can_spawn, BbUiSfx::Sound::Count)) {
                    grant_echoes(eb.amt);
                }
                DrawInsetPill(draw, p0, p1, eb.lbl, hov, font, 13.5f, s,
                              can_spawn ? (hov ? ColBright() : ColPlain()) : ColDim(0.45f));
                ex += qbtn_w + gap_e;
            }
            {
                ScopedGrimoireStyle st(s);
                ImGui::PushFont(font, 14.0f * fr);
                ImGui::SetCursorScreenPos(ImVec2(ex, ey));
                ImGui::SetNextItemWidth(inp_w);
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f * s, 6.0f * s));
                ImGui::InputInt("##gr_ec_custom", &g.item_custom_echoes, 0, 0);
                g.item_custom_echoes = std::clamp(g.item_custom_echoes, 1, 999'999'999);
                ImGui::PopStyleVar();
                ImGui::PopFont();
            }
            ex += inp_w + gap_e;
            {
                const ImVec2 p0(ex, ey), p1(rp1.x - rpad, ey + eh);
                bool hov = false;
                if (HitBox("##gr_ec_add", p0, p1, hov, can_spawn, BbUiSfx::Sound::Count)) {
                    grant_echoes(g.item_custom_echoes);
                }
                DrawInsetPill(draw, p0, p1, T("Add", "Дать"), hov || can_spawn, font, 14.0f, s,
                              can_spawn ? ColBright() : ColDim(0.45f));
            }
        }
        return;
    }

    // =========================================================================
    // VIEW MODE B: LIST + OFFICIAL ICONS VIEW
    // =========================================================================
    // Context strip (Weapon Level / Quantity + Blood Echoes)
    const float strip_h = 46.0f * s;
    const ImVec2 st0(hx0, y), st1(hx1, y + strip_h);
    DrawRuledJournalBox(draw, st0, st1, 0.0f);
    {
        float sx = hx0 + 16.0f * s;
        const float cy = y + strip_h * 0.5f;
        const float bh = 30.0f * s;
        if (active_filter == int(BbItemSpawner::Category::Weapons) || active_filter == -1) {
            DrawTextAt(draw, font, 15.0f, s, ImVec2(sx, cy), ColGold(), T("Weapon Level:", "Заточка:"));
            sx += 116.0f * s;
            for (int lv : {0, 3, 6, 9, 10}) {
                const ImVec2 p0(sx, cy - bh * 0.5f), p1(sx + 46.0f * s, cy + bh * 0.5f);
                bool hov = false;
                char bid[24];
                std::snprintf(bid, sizeof(bid), "##gr_lwl_%d", lv);
                if (HitBox(bid, p0, p1, hov)) g.item_weapon_lvl = lv;
                char lb[16];
                std::snprintf(lb, sizeof(lb), "+%d", lv);
                DrawInsetPill(draw, p0, p1, lb, (g.item_weapon_lvl == lv) || hov, font, 14.0f, s);
                sx += 52.0f * s;
            }
            sx += 16.0f * s;
        }
        if (active_filter == int(BbItemSpawner::Category::Consumables) ||
            active_filter == int(BbItemSpawner::Category::Materials) || active_filter == -1) {
            DrawTextAt(draw, font, 15.0f, s, ImVec2(sx, cy), ColGold(), T("Quantity:", "Кол-во:"));
            sx += 84.0f * s;
            for (int qv : {1, 10, 50, 99}) {
                const ImVec2 p0(sx, cy - bh * 0.5f), p1(sx + 50.0f * s, cy + bh * 0.5f);
                bool hov = false;
                char bid[24];
                std::snprintf(bid, sizeof(bid), "##gr_lqt_%d", qv);
                if (HitBox(bid, p0, p1, hov)) g.item_qty = qv;
                char lb[16];
                std::snprintf(lb, sizeof(lb), "x%d", qv);
                DrawInsetPill(draw, p0, p1, lb, (g.item_qty == qv) || hov, font, 14.0f, s);
                sx += 56.0f * s;
            }
            sx += 16.0f * s;
        }
        // Blood Echoes quick buttons on right half of strip
        DrawPiece(draw, Piece::StatEchoes, ImVec2(sx, cy - 12.0f * s), ImVec2(sx + 24.0f * s, cy + 12.0f * s), 0.96f);
        sx += 30.0f * s;
        DrawTextAt(draw, font, 15.0f, s, ImVec2(sx, cy), ColGold(), T("Echoes:", "Отголоски:"));
        sx += 82.0f * s;
        struct EchoBtn { const char* id; const char* lbl; int amt; };
        static constexpr EchoBtn kEb[3] = {
            {"##gr_lec10k",  "+10K",  10'000},
            {"##gr_lec100k", "+100K", 100'000},
            {"##gr_lec1m",   "+1M",   1'000'000},
        };
        for (const auto& eb : kEb) {
            const ImVec2 p0(sx, cy - bh * 0.5f), p1(sx + 68.0f * s, cy + bh * 0.5f);
            bool hov = false;
            if (HitBox(eb.id, p0, p1, hov, can_spawn, BbUiSfx::Sound::Count)) {
                grant_echoes(eb.amt);
            }
            DrawInsetPill(draw, p0, p1, eb.lbl, hov, font, 14.0f, s,
                          can_spawn ? ColPlain() : ColDim(0.45f));
            sx += 74.0f * s;
        }
        const std::string ec_str = status.in_world ? FormatIntWithCommas(status.current_echoes) : std::string("-");
        DrawTextAt(draw, font, 14.5f, s, ImVec2(hx1 - 16.0f * s, cy), ColOnlineDot(), ec_str.c_str(), 0.0f, true);
    }
    y += strip_h + 12.0f * s;

    // Scrollable Full-Width List + Official Icons
    const ImVec2 lp0(hx0, y), lp1(hx1, y_bot);
    DrawRuledJournalBox(draw, lp0, lp1, 0.0f);
    DrawNineSlice(draw, Piece::GothicCard, lp0, lp1, 28.0f, 22.0f * s, 0.22f);

    const float lpad = 12.0f * s;
    ImGui::SetCursorScreenPos(ImVec2(lp0.x + lpad, lp0.y + lpad));
    {
        ScopedGrimoireStyle st(s);
        if (ImGui::BeginChild("##gr_items_list_scroll",
                              ImVec2((lp1.x - lp0.x) - 2.0f * lpad, (lp1.y - lp0.y) - 2.0f * lpad),
                              ImGuiChildFlags_None, ImGuiWindowFlags_AlwaysVerticalScrollbar)) {
            ImDrawList* cdraw = ImGui::GetWindowDrawList();
            const float avail_w = std::max(120.0f, ImGui::GetContentRegionAvail().x - 6.0f * s);
            const float row_h = 64.0f * s;
            const float rgap = 6.0f * s;
            if (matches.empty()) {
                const ImVec2 org = ImGui::GetCursorScreenPos();
                DrawTextAt(cdraw, font, 17.0f, s, ImVec2(org.x + 12.0f * s, org.y + 24.0f * s),
                           ColDim(), T("No items match your filter.", "По вашему запросу предметы не найдены."));
            } else {
                const ImVec2 list_org = ImGui::GetCursorScreenPos();
                ImGuiListClipper clipper;
                clipper.Begin(int(matches.size()), row_h + rgap);
                while (clipper.Step()) {
                    for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                        const auto& e = catalog[matches[std::size_t(i)]];
                        const float ry = list_org.y + float(i) * (row_h + rgap);
                        const ImVec2 rp0(list_org.x, ry), rp1(list_org.x + avail_w, ry + row_h);
                        const ImVec2 mp = ImGui::GetIO().MousePos;
                        const bool row_hov = ImGui::IsWindowHovered() &&
                                             (mp.x >= rp0.x && mp.x <= rp1.x && mp.y >= rp0.y && mp.y <= rp1.y);
                        if (row_hov) {
                            DrawRowSelectedAligned(cdraw, rp0, rp1, s, false);
                        } else {
                            DrawNineSlice(cdraw, Piece::RowNormal, rp0, rp1, 12.0f, 10.0f * s, 0.82f);
                        }

                        // Official 50x50 socket + real decoded Bloodborne icon!
                        const float sock = 50.0f * s;
                        const ImVec2 sp0(rp0.x + 12.0f * s, rp0.y + (row_h - sock) * 0.5f);
                        DrawPiece(cdraw, row_hov ? Piece::SlotSel : Piece::SlotBg, sp0,
                                  ImVec2(sp0.x + sock, sp0.y + sock), 0.96f);
                        const float ip = 4.0f * s;
                        BbGrimoireArt::DrawItemIcon(cdraw, e.icon_id, e.category == BbItemSpawner::Category::Runes,
                                                    ImVec2(sp0.x + ip, sp0.y + ip),
                                                    ImVec2(sp0.x + sock - ip, sp0.y + sock - ip), 0.98f);

                        // Title + context tag (+N / xN / [Oath])
                        const float tx = sp0.x + sock + 16.0f * s;
                        const float sp_w = 114.0f * s;
                        const float max_tw = (rp1.x - sp_w - 28.0f * s) - tx;
                        const std::string& nm = is_ru ? e.name_ru : e.name_en;
                        const std::string& ds = is_ru ? e.desc_ru : e.desc_en;
                        char title_buf[256];
                        if (e.category == BbItemSpawner::Category::Weapons && g.item_weapon_lvl > 0 && e.max_upgrade > 0) {
                            std::snprintf(title_buf, sizeof(title_buf), "%s  +%d",
                                          nm.c_str(), std::min<int>(g.item_weapon_lvl, int(e.max_upgrade)));
                        } else if (e.max_stack > 1u) {
                            std::snprintf(title_buf, sizeof(title_buf), "%s  x%d",
                                          nm.c_str(), std::clamp<int>(g.item_qty, 1, int(e.max_stack)));
                        } else if (e.is_oath_rune) {
                            std::snprintf(title_buf, sizeof(title_buf), "%s  [%s]",
                                          nm.c_str(), T("Oath", "Клятва"));
                        } else {
                            std::snprintf(title_buf, sizeof(title_buf), "%s", nm.c_str());
                        }
                        DrawTextAt(cdraw, font, 19.0f, s, ImVec2(tx, rp0.y + 21.0f * s),
                                   row_hov ? ColBright() : ColPlain(), title_buf, max_tw);
                        DrawTextAt(cdraw, font, 13.5f, s, ImVec2(tx, rp0.y + 45.0f * s),
                                   ColDim(0.90f), !ds.empty() ? ds.c_str() : cat_label(e.category), max_tw);

                        // Right-aligned Spawn inset button (zero dark cutout!)
                        const ImVec2 bp0(rp1.x - sp_w - 14.0f * s, rp0.y + (row_h - 32.0f * s) * 0.5f);
                        const ImVec2 bp1(rp1.x - 14.0f * s, rp0.y + (row_h + 32.0f * s) * 0.5f);
                        bool bhov = false;
                        char bid[32];
                        std::snprintf(bid, sizeof(bid), "##gr_lsp_%d", i);
                        if (HitBox(bid, bp0, bp1, bhov, can_spawn, BbUiSfx::Sound::Count)) {
                            spawn_entry(e);
                        }
                        DrawInsetPill(cdraw, bp0, bp1, T("Spawn", "Выдать"), bhov || row_hov, font, 15.0f, s,
                                      can_spawn ? (bhov ? ColBright() : ColPlain()) : ColDim(0.45f));
                    }
                }
                ImGui::SetCursorScreenPos(ImVec2(list_org.x, list_org.y + float(matches.size()) * (row_h + rgap)));
                ImGui::Dummy(ImVec2(1.0f, 2.0f * s));
            }
        }
        ImGui::EndChild();
    }
}

// =============================================================================
// IMGUI-BACKED TABS INSIDE THE OPEN GRIMOIRE BOOK (Settings, Chalices, Co-op)
// =============================================================================
void DrawJournalEmbeddedTab(ImDrawList* draw, const GrimoireLayout& l, ImFont* font, float y_top,
                            float y_bot, const char* child_id, void (*draw_fn)()) {
    if (!draw_fn) {
        return;
    }
    const float s = l.scale;
    const ImVec2 p0(l.inner_x0, y_top);
    const ImVec2 p1(l.inner_x1, y_bot);
    DrawRuledJournalBox(draw, p0, p1, 0.0f);
    DrawNineSlice(draw, Piece::GothicCard, p0, p1, 28.0f, 22.0f * s, 0.22f);

    const float pad = 16.0f * s;
    ImGui::SetCursorScreenPos(ImVec2(p0.x + pad, p0.y + pad));
    ScopedGrimoireStyle st(s);
    ImGui::PushFont(font, 17.5f * FontRatio(s));
    if (ImGui::BeginChild(child_id, ImVec2((p1.x - p0.x) - 2.0f * pad, (p1.y - p0.y) - 2.0f * pad),
                          ImGuiChildFlags_None, ImGuiWindowFlags_AlwaysVerticalScrollbar)) {
        draw_fn();
    }
    ImGui::EndChild();
    ImGui::PopFont();
}

} // namespace

void OnOpenChanged(bool open) {
    g.last_hovered_id = 0;
    if (open) {
        g.opened_at = std::chrono::steady_clock::now();
        g.open_anim_valid = true;
        g.respec_initialized = false;
        g.insight_synced = false;
    } else {
        g.open_anim_valid = false;
        BbCheats::SetCapturingFlyHotkey(false);
    }
}

void SetActiveTab(int tab_index) {
    if (tab_index >= 0 && tab_index < TabCount) {
        if (tab_index != TabCheats) {
            BbCheats::SetCapturingFlyHotkey(false);
        }
        g.active_tab = tab_index;
    }
}

int GetActiveTab() {
    return g.active_tab;
}

void Draw(const Callbacks& cb) {
    if (cb.select_chalice_once) {
        g.active_tab = TabChalices;
    }
    if (!cb.coop_active && g.active_tab == TabCoop) {
        g.active_tab = TabSettings;
    }

    // Smooth 160ms ease-out fade & slight upward glide matching Multiplayer Grimoire Lobby.
    float alpha = 1.0f;
    float slide_y = 0.0f;
    if (g.open_anim_valid) {
        const float elapsed = std::chrono::duration<float>(
                                  std::chrono::steady_clock::now() - g.opened_at)
                                  .count();
        const float t = std::clamp(elapsed / 0.16f, 0.0f, 1.0f);
        const float ease = 1.0f - (1.0f - t) * (1.0f - t) * (1.0f - t);
        alpha = ease;
        slide_y = (1.0f - ease) * 10.0f;
    }

    BbGrimoireArt::SetMasterAlpha(alpha);
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const GrimoireLayout l = BbGrimoireArt::ComputeLayout(vp->Size, slide_y);
    const float s = l.scale;
    ImFont* font = BbCoopHud::GrimoireFont();
    if (!font) {
        font = ImGui::GetFont();
    }

    ImGui::SetNextWindowPos(vp->Pos, ImGuiCond_Always);
    ImGui::SetNextWindowSize(vp->Size, ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));

    constexpr ImGuiWindowFlags kWinFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                           ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar |
                                           ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoSavedSettings |
                                           ImGuiWindowFlags_NoBringToFrontOnFocus;
    if (ImGui::Begin("##bb_god_menu_grimoire", nullptr, kWinFlags)) {
        ImDrawList* draw = ImGui::GetWindowDrawList();
        if (!ImGui::IsAnyItemHovered()) {
            g.last_hovered_id = 0;
        }

        // 1. Open Grimoire Book canvas over semi-translucent dark Yharnam stone brick wall.
        DrawOpenGrimoireCanvas(draw, l, true);

        // 2. Clean Header Row (NO "(Insert / L3+R3)" text!)
        const float hx0 = l.inner_x0;
        const float hx1 = l.inner_x1;
        const float hy = l.book_p0.y + 32.0f * s;
        {
            const float sock = 52.0f * s;
            const ImVec2 sp0(hx0, hy);
            DrawPiece(draw, Piece::SlotSel, sp0, ImVec2(sp0.x + sock, sp0.y + sock), 0.98f);
            const float pad = 6.0f * s;
            DrawPiece(draw, Piece::IconHuntersMark, ImVec2(sp0.x + pad, sp0.y + pad),
                      ImVec2(sp0.x + sock - pad, sp0.y + sock - pad), 0.98f);
            DrawTextAt(draw, font, 34.0f, s, ImVec2(hx0 + sock + 16.0f * s, hy + sock * 0.5f),
                       ColGold(), "God Menu");
        }

        // Right-aligned header controls (left of top-right white Hunter's Mark at book_p1.x - 120*s):
        //   [FPS Pill]  [EN / RU Language]  [Theme: Native (Grimoire)]
        {
            auto& cfg = BbSettings::Get();
            const float ctrl_h = 36.0f * s;
            const float ctrl_y = hy + 8.0f * s;
            const float right_edge = l.book_p1.x - 134.0f * s;
            const float gap = 10.0f * s;

            // Theme Dropdown
            const float theme_w = 258.0f * s;
            const ImVec2 tp0(right_edge - theme_w, ctrl_y);
            const ImVec2 tp1(right_edge, ctrl_y + ctrl_h);
            bool hov_th = false;
            const bool open_th = HitBox("##gr_theme_dd", tp0, tp1, hov_th);
            if (hov_th) {
                DrawRowSelectedAligned(draw, tp0, tp1, s, false);
            } else {
                DrawNineSlice(draw, Piece::RowNormal, tp0, tp1, 14.0f, 10.0f * s, 0.90f);
                draw->AddRect(ImVec2(tp0.x + 1.0f, tp0.y + 1.0f), ImVec2(tp1.x - 1.0f, tp1.y - 1.0f),
                              ColRgba(218, 192, 136, 118), 0.0f, 0, 1.0f);
            }
            DrawTextAt(draw, font, 14.5f, s, ImVec2(tp0.x + 12.0f * s, ctrl_y + ctrl_h * 0.5f),
                       hov_th ? ColBright() : ColPlain(),
                       T("Theme: Native (Grimoire)", "Стиль: Нативный (Гримуар)"), theme_w - 34.0f * s);
            {
                const float cx = tp1.x - 16.0f * s, cy = ctrl_y + ctrl_h * 0.5f;
                draw->AddTriangleFilled(ImVec2(cx - 4.5f * s, cy - 3.0f * s),
                                        ImVec2(cx + 4.5f * s, cy - 3.0f * s),
                                        ImVec2(cx, cy + 3.5f * s), ColGold());
            }
            if (open_th) ImGui::OpenPopup("##gr_theme_popup");
            ImGui::SetNextWindowPos(ImVec2(tp0.x, tp1.y + 2.0f * s));
            ImGui::SetNextWindowSize(ImVec2(theme_w, 0.0f));
            {
                ScopedGrimoireStyle st(s);
                ImGui::PushFont(font, 15.0f * FontRatio(s));
                if (ImGui::BeginPopup("##gr_theme_popup")) {
                    if (ImGui::Selectable(T("Native (Grimoire)", "Нативный (Гримуар)"), true)) {
                        cfg.god_menu_theme = BbSettings::GodMenuThemeNative;
                        BbSettings::Save();
                    }
                    if (ImGui::Selectable(T("Classic (ImGui)", "Классический (ImGui)"), false)) {
                        cfg.god_menu_theme = BbSettings::GodMenuThemeClassic;
                        BbSettings::Save();
                    }
                    ImGui::EndPopup();
                }
                ImGui::PopFont();
            }

            // Language Dropdown
            const float lang_w = 154.0f * s;
            const ImVec2 lp0(tp0.x - gap - lang_w, ctrl_y);
            const ImVec2 lp1(tp0.x - gap, ctrl_y + ctrl_h);
            bool hov_lg = false;
            const bool open_lg = HitBox("##gr_lang_dd", lp0, lp1, hov_lg);
            if (hov_lg) {
                DrawRowSelectedAligned(draw, lp0, lp1, s, false);
            } else {
                DrawNineSlice(draw, Piece::RowNormal, lp0, lp1, 14.0f, 10.0f * s, 0.88f);
            }
            const bool is_ru = (cfg.menu_language == BbSettings::MenuLanguage::Russian);
            DrawTextAt(draw, font, 14.5f, s, ImVec2(lp0.x + 12.0f * s, ctrl_y + ctrl_h * 0.5f),
                       hov_lg ? ColBright() : ColPlain(), is_ru ? "RU - Русский" : "EN - English", lang_w - 32.0f * s);
            {
                const float cx = lp1.x - 15.0f * s, cy = ctrl_y + ctrl_h * 0.5f;
                draw->AddTriangleFilled(ImVec2(cx - 4.5f * s, cy - 3.0f * s),
                                        ImVec2(cx + 4.5f * s, cy - 3.0f * s),
                                        ImVec2(cx, cy + 3.5f * s), ColGold());
            }
            if (open_lg) ImGui::OpenPopup("##gr_lang_popup");
            ImGui::SetNextWindowPos(ImVec2(lp0.x, lp1.y + 2.0f * s));
            ImGui::SetNextWindowSize(ImVec2(lang_w, 0.0f));
            {
                ScopedGrimoireStyle st(s);
                ImGui::PushFont(font, 15.0f * FontRatio(s));
                if (ImGui::BeginPopup("##gr_lang_popup")) {
                    if (ImGui::Selectable("English", !is_ru)) {
                        cfg.menu_language = BbSettings::MenuLanguage::English;
                        cfg.menu_language_chosen = true;
                        BbSettings::Save();
                        BbUiSfx::Play(BbUiSfx::Sound::Select);
                    }
                    if (ImGui::Selectable("Русский", is_ru)) {
                        cfg.menu_language = BbSettings::MenuLanguage::Russian;
                        cfg.menu_language_chosen = true;
                        BbSettings::Save();
                        BbUiSfx::Play(BbUiSfx::Sound::Select);
                    }
                    ImGui::EndPopup();
                }
                ImGui::PopFont();
            }

            // Live FPS Pill
            const float fps_w = 180.0f * s;
            const ImVec2 fp0(lp0.x - gap - fps_w, ctrl_y);
            const ImVec2 fp1(lp0.x - gap, ctrl_y + ctrl_h);
            DrawNineSlice(draw, Piece::RowNormal, fp0, fp1, 14.0f, 10.0f * s, 0.84f);
            draw->AddCircleFilled(ImVec2(fp0.x + 17.0f * s, ctrl_y + ctrl_h * 0.5f), 4.5f * s, ColOnlineDot());
            char fps_buf[64];
            std::snprintf(fps_buf, sizeof(fps_buf), T("%.0f FPS (%.1f ms)", "%.0f FPS (%.1f мс)"),
                          cb.fps, cb.frame_ms);
            DrawTextAt(draw, font, 14.5f, s, ImVec2(fp0.x + 30.0f * s, ctrl_y + ctrl_h * 0.5f),
                       ColRgba(214, 224, 206, 245), fps_buf, fps_w - 36.0f * s);
        }

        // 3. Flush Horizontal Tab Strip (zero vertical shift, zero clipping!)
        struct TabDef {
            int id;
            Piece icon;
            const char* en;
            const char* ru;
        };
        std::vector<TabDef> tabs = {
            {TabSettings, Piece::IconGear,             "Settings",  "Настройки"},
            {TabChalices, Piece::IconChalice,          "Chalices",  "Чаши"},
            {TabItems,    Piece::IconChest,            "Items",     "Предметы"},
            {TabGems,     Piece::IconGemEmblem,        "Gems",      "Самоцветы"},
            {TabRespec,   Piece::IconHunterSilhouette, "Respec",    "Респек"},
            {TabTravel,   Piece::IconLampLit,          "Travel",    "Перемещение"},
            {TabCheats,   Piece::IconCheatsOrb,        "Cheats",    "Читы"},
        };
        if (cb.coop_active) {
            tabs.push_back({TabCoop, Piece::IconBeckoning, "Co-op HUD", "Co-op HUD"});
        }

        const float tab_y = l.book_p0.y + 98.0f * s;
        const float tab_h = 46.0f * s;
        const float tab_gap = 10.0f * s;
        const int ntabs = int(tabs.size());
        const float tab_w = ((hx1 - hx0) - float(ntabs - 1) * tab_gap) / float(ntabs);

        for (int i = 0; i < ntabs; ++i) {
            const float tx = hx0 + float(i) * (tab_w + tab_gap);
            const ImVec2 tp0(tx, tab_y);
            const ImVec2 tp1(tx + tab_w, tab_y + tab_h);
            const bool active = (g.active_tab == tabs[std::size_t(i)].id);
            bool hov = false;
            char tid[32];
            std::snprintf(tid, sizeof(tid), "##gr_tab_%d", tabs[std::size_t(i)].id);
            if (HitBox(tid, tp0, tp1, hov, true, BbUiSfx::Sound::TabSwitch)) {
                g.active_tab = tabs[std::size_t(i)].id;
            }
            if (active) {
                DrawRowSelectedAligned(draw, tp0, tp1, s, true);
            } else if (hov) {
                DrawRowSelectedAligned(draw, tp0, tp1, s, false, false, 0.70f);
            } else {
                DrawNineSlice(draw, Piece::RowNormal, tp0, tp1, 14.0f, 10.0f * s, 0.82f);
            }

            // Center [28x28 Icon] + label cleanly inside [tp0, tp1]
            const float ic_sz = 26.0f * s;
            const char* lbl = T(tabs[std::size_t(i)].en, tabs[std::size_t(i)].ru);
            const float fr = FontRatio(s);
            ImGui::PushFont(font, 18.0f * fr);
            const std::string fitted = FitText(lbl, std::max(24.0f * s, tab_w - ic_sz - 28.0f * s));
            const ImVec2 ts = ImGui::CalcTextSize(fitted.c_str());
            const float gw = ic_sz + 9.0f * s + ts.x;
            const float gx = tx + (tab_w - gw) * 0.5f;
            const float iy = tab_y + (tab_h - ic_sz) * 0.5f;
            DrawPiece(draw, tabs[std::size_t(i)].icon, ImVec2(gx, iy), ImVec2(gx + ic_sz, iy + ic_sz),
                      active ? 1.0f : 0.90f);
            draw->AddText(ImVec2(gx + ic_sz + 9.0f * s, tab_y + (tab_h - ts.y) * 0.5f),
                          active ? ColBright() : (hov ? ColPlain() : ColPlain(0.84f)), fitted.c_str());
            ImGui::PopFont();
        }

        // 4. Authentic curled Bloodborne underline beneath the tab bar
        const float rule_y = tab_y + tab_h + 14.0f * s;
        DrawTitleUnderline(draw, hx0, hx1, rule_y, s, 0.92f);

        // 5. Active Tab Content inside the Open Grimoire Spread
        const float content_y0 = rule_y + 24.0f * s;
        const float content_y1 = l.book_p1.y - 36.0f * s;

        switch (g.active_tab) {
        case TabRespec:
            DrawRespecNative(draw, l, font, content_y0, content_y1, cb);
            break;
        case TabTravel:
            DrawTravelNative(draw, l, font, content_y0, content_y1, cb);
            break;
        case TabCheats:
            DrawCheatsNative(draw, l, font, content_y0, content_y1, cb);
            break;
        case TabGems:
            DrawGemsNative(draw, l, font, content_y0, content_y1, cb);
            break;
        case TabSettings:
            DrawJournalEmbeddedTab(draw, l, font, content_y0, content_y1, "##gr_tab_settings_scroll",
                                   cb.draw_settings_tab);
            break;
        case TabChalices:
            DrawJournalEmbeddedTab(draw, l, font, content_y0, content_y1, "##gr_tab_chalices_scroll",
                                   cb.draw_chalices_tab);
            break;
        case TabItems:
            DrawItemsNative(draw, l, font, content_y0, content_y1, cb);
            break;
        case TabCoop:
            DrawJournalEmbeddedTab(draw, l, font, content_y0, content_y1, "##gr_tab_coop_scroll",
                                   cb.draw_coop_tab);
            break;
        default:
            break;
        }

        // 6. Stone-Wall Bottom Footer Legend (dynamic God Menu hotkey)
        const std::string god_key = BbSettings::GetKeyBinding(BbSettings::KeyGodMenu);
        const std::string god_disp = god_key.empty() ? std::string("Insert") : god_key;
        const bool items_grid_active =
            (g.active_tab == TabItems) &&
            (BbSettings::Get().spawner_view_mode.load(std::memory_order_relaxed) != BbSettings::SpawnerViewList);
        char footer[256];
        if (items_grid_active) {
            std::snprintf(footer, sizeof(footer),
                          T("LMB Select     |     Double-Click Spawn     |     Esc Close     |     %s Toggle God Menu",
                            "ЛКМ Выбор     |     Двойной клик Выдать     |     Esc Закрыть     |     %s Меню Бога"),
                          god_disp.c_str());
        } else {
            std::snprintf(footer, sizeof(footer),
                          T("LMB Select     |     Esc Close     |     Wheel Scroll     |     %s Toggle God Menu",
                            "ЛКМ Выбор     |     Esc Закрыть     |     Колесо Прокрутка     |     %s Меню Бога"),
                          god_disp.c_str());
        }
        DrawTextAt(draw, font, 16.5f, s, ImVec2(vp->Size.x * 0.5f, l.hint_y),
                   ColRgba(184, 176, 162, 232), footer, vp->Size.x - 40.0f * s, false, true);

        // Esc closes cleanly when no popup or text input is active
        if (!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) && !ImGui::GetIO().WantTextInput &&
            ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            if (cb.close_menu) {
                cb.close_menu();
            }
        }
    }
    ImGui::End();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    BbGrimoireArt::SetMasterAlpha(1.0f);
}

} // namespace BbGodMenuGrimoire

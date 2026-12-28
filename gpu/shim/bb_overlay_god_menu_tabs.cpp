// SPDX-License-Identifier: GPL-2.0-or-later
// God Menu tabs: ToyPad, Chalice Glyphs, Item Spawner, Blood Gems, Respec, Travel, and Cheats.
#include "bb_overlay_internal.h"

#include "../bbcoop_api.h"
#include "bbport_chalice_catalog.h"
#include "bbport_cheats.h"
#include "bbport_game_menu.h"
#include "bbport_gem_studio.h"
#include "bbport_guest_hooks.h"
#include "bbport_item_spawner.h"
#include "bbport_lamp_bonfire.h"
#include "bbport_respec.h"
#include "bbport_settings.h"
#include "bbport_ui_sfx.h"
#include "coop_ui/bbport_grimoire_art.h"
#include "sdl_window.h"
#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "imgui.h"

namespace BbOverlay::Detail {

// The USB toy pad: the figures on the emulated pad, put on and lifted off from
// the menu with the gamepad. The runtime names the figures file (BB_TOYPAD_FILE) once the game
// opens the pad and reads it again when it changes; this section edits that file.
struct ToyPadFigure {
    int zone;
    unsigned id;
};
struct ToyPadName {
    unsigned id;
    std::string name;
};

std::vector<ToyPadFigure> ReadToyPad(const char* path) {
    std::vector<ToyPadFigure> figures;
    FILE* file = std::fopen(path, "r");
    char line[256];
    while (file && std::fgets(line, sizeof(line), file)) {
        if (char* hash = std::strchr(line, '#')) {
            *hash = 0;
        }
        int zone;
        unsigned id;
        if (std::sscanf(line, "%d %u", &zone, &id) == 2 && zone >= 1 && zone <= 3 && id) {
            figures.push_back({zone, id});
        }
    }
    if (file) {
        std::fclose(file);
    }
    return figures;
}

// Figure names: "<id> <name>" lines in figure_ids.txt next to the figures file (BB_TOYPAD_NAMES
// names another one); without it the ids are shown.
const std::vector<ToyPadName>& ToyPadNames(const char* figures_path) {
    static std::vector<ToyPadName> names;
    static bool loaded;
    if (!loaded) {
        loaded = true;
        std::string path;
        if (const char* env = std::getenv("BB_TOYPAD_NAMES"); env && *env) {
            path = env;
        } else {
            path = figures_path;
            const size_t slash = path.rfind('/');
            path = (slash == std::string::npos ? std::string{} : path.substr(0, slash + 1)) + "figure_ids.txt";
        }
        FILE* file = std::fopen(path.c_str(), "r");
        char line[256];
        while (file && std::fgets(line, sizeof(line), file)) {
            unsigned id;
            int used = 0;
            if (std::sscanf(line, "%u %n", &id, &used) == 1 && id) {
                std::string name = line + used;
                while (!name.empty() && (name.back() == '\n' || name.back() == '\r' || name.back() == ' ')) {
                    name.pop_back();
                }
                names.push_back({id, name});
            }
        }
        if (file) {
            std::fclose(file);
        }
    }
    return names;
}

std::string ToyPadLabel(const std::vector<ToyPadName>& names, unsigned id) {
    for (const auto& n : names) {
        if (n.id == id) {
            return n.name + " (" + std::to_string(id) + ")";
        }
    }
    return "#" + std::to_string(id);
}

void WriteToyPad(const char* path, const std::vector<ToyPadFigure>& figures,
                 const std::vector<ToyPadName>& names) {
    const std::string temp = std::string{path} + ".tmp";
    FILE* file = std::fopen(temp.c_str(), "w");
    if (!file) {
        return;
    }
    std::fputs("# Figures on the virtual Toy Pad: \"<zone> <figure id>\", one per line.\n"
               "# Zone 1: centre (1 figure), 2: left (3), 3: right (3). Also edited from the menu "
               "(Insert / L3+R3).\n", file);
    for (const auto& f : figures) {
        std::fprintf(file, "%d %u  # %s\n", f.zone, f.id, ToyPadLabel(names, f.id).c_str());
    }
    std::fclose(file);
    std::rename(temp.c_str(), path);
}

void ToyPadSection() {
    const char* path = std::getenv("BB_TOYPAD_FILE");
    if (!path || !*path) {
        return;
    }
    const auto& names = ToyPadNames(path);
    auto figures = ReadToyPad(path);
    bool changed = false;
    u32 lights[3] = {};
    static unsigned pick_id = 1; // the figure to put on
    auto& s = BbSettings::Get();
    const bool toypad_prev_open = s.menu_sec_toypad.load(std::memory_order_relaxed);
    ImGui::SetNextItemOpen(toypad_prev_open, ImGuiCond_Always);
    const bool toypad_open = ImGui::CollapsingHeader(
        BbSettings::MenuText("Toy Pad###sec_toypad", "Toy Pad (фигурки)###sec_toypad"));
    if (toypad_open != toypad_prev_open) {
        Store(s.menu_sec_toypad, toypad_open, true);
    }
    if (!toypad_open) {
        return;
    }
    // Choosing a figure: characters, then vehicles and gadgets (ids from 1000).
    const std::string current = ToyPadLabel(names, pick_id);
    if (ImGui::BeginCombo(BbSettings::MenuText("Figure", "Фигурка"), current.c_str(),
                          ImGuiComboFlags_HeightLarge)) {
        for (int vehicles = 0; vehicles < 2; ++vehicles) {
            ImGui::SeparatorText(vehicles ? BbSettings::MenuText("Vehicles and gadgets", "Техника")
                                          : BbSettings::MenuText("Characters", "Персонажи"));
            for (const auto& n : names) {
                if ((n.id >= 1000) != bool(vehicles)) {
                    continue;
                }
                const std::string label = ToyPadLabel(names, n.id);
                if (ImGui::Selectable(label.c_str(), n.id == pick_id)) {
                    pick_id = n.id;
                }
                if (n.id == pick_id && ImGui::IsWindowAppearing()) {
                    ImGui::SetScrollHereY();
                }
            }
        }
        ImGui::EndCombo();
    }
    // The zones in the pad's order (left, centre, right), each lit as the game lights it: the
    // zone it wants a figure on glows.
    static const int order[] = {2, 1, 3};
    static const char* zone_en[] = {"Centre", "Left", "Right"};
    static const char* zone_ru[] = {"Центр", "Левая", "Правая"};
    for (const int zone : order) {
        ImGui::PushID(zone);
        const u32 c = lights[zone - 1];
        const ImVec4 colour = c ? ImVec4(((c >> 16) & 255) / 255.0f, ((c >> 8) & 255) / 255.0f,
                                         (c & 255) / 255.0f, 1.0f)
                                : ImVec4(0.35f, 0.35f, 0.35f, 1.0f);
        ImGui::TextColored(colour, "%s", c ? "●" : "○");
        ImGui::SameLine();
        ImGui::TextUnformatted(BbSettings::MenuText(zone_en[zone - 1], zone_ru[zone - 1]));
        int count = 0;
        for (size_t i = 0; i < figures.size(); ++i) {
            if (figures[i].zone != zone) {
                continue;
            }
            ++count;
            ImGui::PushID(int(i));
            ImGui::SameLine();
            const std::string label = ToyPadLabel(names, figures[i].id) + "  ×";
            if (ImGui::SmallButton(label.c_str())) {
                figures.erase(figures.begin() + long(i));
                changed = true;
                ImGui::PopID();
                break;
            }
            ImGui::PopID();
        }
        const bool full = count >= (zone == 1 ? 1 : 3) || figures.size() >= 7;
        if (!full) {
            ImGui::SameLine();
            if (ImGui::SmallButton(BbSettings::MenuText("+ put here", "+ поставить сюда"))) {
                figures.push_back({zone, pick_id});
                changed = true;
            }
        }
        ImGui::PopID();
    }
    Hint(BbSettings::MenuText(
        "Choose a figure, then \"+ put here\" on a zone; press a figure to lift it. The dot is the "
        "zone's light: when the game asks for a figure it lights the zone to put it on. If the "
        "game misses a figure, lift it and put it on again.",
        "Выберите фигурку и нажмите «+ поставить сюда» у зоны; нажатие на фигурку снимает её. "
        "Кружок — подсветка зоны: когда игра просит фигурку, она подсвечивает зону, куда её "
        "ставить. Если игра не заметила фигурку — снимите и поставьте снова."));
    if (changed) {
        WriteToyPad(path, figures, names);
    }
}

// Compact pill button with clean vertical breathing room (avoids SmallButton's 0px vertical squeeze).
bool CompactButton(const char* label) {
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding,
                        ImVec2(9.0f * base_scale, 3.5f * base_scale));
    const bool pressed = ImGui::Button(label);
    ImGui::PopStyleVar();
    return pressed;
}

void DrawChaliceGlyphsTab() {
    const bool is_ru = BbSettings::Get().menu_language == BbSettings::MenuLanguage::Russian;
    const auto& catalog = BbChaliceOverlay::GetCatalog();
    const bool server_active = BbChaliceOverlay::LocalChaliceServerActive();

    // 1. Server status banner (inactive banner still allows full catalog browsing & copying).
    if (server_active) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.08f, 0.20f, 0.12f, 0.85f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.32f, 0.72f, 0.44f, 0.75f));
        if (ImGui::BeginChild("##chalice_status_ok", ImVec2(0.0f, 38.0f * base_scale), true,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            ImGui::SetCursorPosY(
                std::max(0.0f, (ImGui::GetWindowHeight() - ImGui::GetTextLineHeight()) * 0.5f));
            ImGui::TextColored(
                ImVec4(0.62f, 0.96f, 0.72f, 1.0f),
                BbSettings::MenuText(
                    "Built-in Offline Chalice Server: ACTIVE (%zu verified glyphs + deterministic seeds)",
                    "Встроенный офлайн-сервер Чаш: АКТИВЕН (%zu проверенных глифов + генератор сидов)"),
                catalog.items.size());
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    } else {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.24f, 0.16f, 0.06f, 0.90f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.84f, 0.62f, 0.24f, 0.85f));
        if (ImGui::BeginChild("##chalice_status_warn", ImVec2(0.0f, 56.0f * base_scale), true,
                              ImGuiWindowFlags_NoScrollbar)) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.84f, 0.50f, 1.0f));
            ImGui::TextWrapped("%s", BbSettings::MenuText(
                "Local Chalice Server is inactive. Enable 'Offline Chalice Glyphs' in the launcher "
                "to search these glyphs at the altar.",
                "Локальный сервер чаш не активен. Включите 'Офлайн-глифы Чаш' в лаунчере, чтобы "
                "искать эти глифы на алтаре."));
            ImGui::PopStyleColor();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    }

    // 2. Active IME pre-fill queue indicator (if user sent a glyph before opening the Altar prompt).
    if (const std::string queued = Frontend::WindowSDL::QueuedTextInput(); !queued.empty()) {
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.95f, 0.80f, 0.45f, 1.0f));
        ImGui::Text(BbSettings::MenuText("Ready for Altar IME: %s  (open Search by Chalice Glyph)",
                                         "Готово для Алтаря: %s  (откройте Поиск по глифу чаши)"),
                    BbChaliceOverlay::detail::FormatSplitCode(queued).c_str());
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (CompactButton(BbSettings::MenuText("Clear##clear_ime", "Сброс##clear_ime"))) {
            Frontend::WindowSDL::ClearQueuedTextInput();
        }
    }

    if (!catalog.loaded) {
        ImGui::Spacing();
        ImGui::TextWrapped("%s", BbSettings::MenuText(
            "Could not load data/chalice_glyphs.json. Make sure the file exists in the port's data/ folder.",
            "Не удалось загрузить data/chalice_glyphs.json. Убедитесь, что файл находится в папке data/ порта."));
        return;
    }

    // 3. Instant search bar + Featured filter toggle.
    static char search_buf[128]{};
    static int cat_idx = 0;
    static bool featured_only = false;

    const float clear_w = 64.0f * base_scale;
    const float feat_w = 132.0f * base_scale;
    ImGui::SetNextItemWidth(std::max(120.0f * base_scale,
                                     ImGui::GetContentRegionAvail().x - clear_w - feat_w - 16.0f * base_scale));
    ImGui::InputTextWithHint(
        "##chalice_search",
        BbSettings::MenuText("Search glyph, weapon, gem, rune, boss...",
                             "Поиск: глиф, оружие, самоцвет, руна, босс..."),
        search_buf, sizeof(search_buf));
    ImGui::SameLine();
    if (ImGui::Button(BbSettings::MenuText("Clear##qclr", "Очист.##qclr"), ImVec2(clear_w, 0.0f))) {
        search_buf[0] = '\0';
    }
    ImGui::SameLine();
    ImGui::Checkbox(BbSettings::MenuText("Top only", "Избранные"), &featured_only);

    // 4. Category filter bar.
    struct CatTab {
        const char* key;
        const char* en;
        const char* ru;
    };
    static constexpr CatTab kCats[] = {
        {"all", "All", "Все"},
        {"original", "Original", "Сюжетные"},
        {"echoes", "Echoes", "Отголоски"},
        {"weapons", "Weapons", "Оружие"},
        {"gems", "Gems", "Самоцветы"},
        {"runes", "Runes", "Руны"},
        {"materials", "Materials", "Материалы"},
        {"cut_content", "Cut Content", "Вырезанное"},
    };
    for (int i = 0; i < int(std::size(kCats)); ++i) {
        if (i > 0) {
            const float next_w = ImGui::CalcTextSize(is_ru ? kCats[i].ru : kCats[i].en).x + 22.0f * base_scale;
            if (ImGui::GetContentRegionAvail().x > next_w) {
                ImGui::SameLine();
            }
        }
        const bool selected = (cat_idx == i);
        if (selected) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.56f, 0.42f, 0.18f, 0.95f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.66f, 0.50f, 0.22f, 1.0f));
        }
        char label[64];
        std::snprintf(label, sizeof(label), "%s##cat_%d", is_ru ? kCats[i].ru : kCats[i].en, i);
        if (CompactButton(label)) {
            cat_idx = i;
        }
        if (selected) {
            ImGui::PopStyleColor(2);
        }
    }

    const std::string_view active_cat = kCats[cat_idx].key;
    const std::string_view query(search_buf);

    // Collect filtered indices so we can show exact match count.
    std::vector<std::size_t> matches;
    matches.reserve(catalog.items.size());
    for (std::size_t i = 0; i < catalog.items.size(); ++i) {
        const auto& g = catalog.items[i];
        if (featured_only && !g.featured) continue;
        if (active_cat != "all" && g.category != active_cat) continue;
        if (!BbChaliceOverlay::MatchesQuery(g, query)) continue;
        matches.push_back(i);
    }

    ImGui::TextDisabled(
        BbSettings::MenuText("Showing %zu of %zu glyphs  |  Tip: Any valid 1-8 letter code also generates a deterministic labyrinth",
                             "Показано %zu из %zu глифов  |  Подсказка: любой код 1–8 латинских символов создаёт уникальный сид"),
        matches.size(), catalog.items.size());

    // 5. Scrollable catalog list with high-contrast split 4+4 glyph code, Send-to-Game, and Copy.
    if (ImGui::BeginChild("##chalice_scroll", ImVec2(0.0f, 0.0f), true)) {
        const bool ime_open_now = prompt_active.load(std::memory_order_relaxed);
        for (std::size_t idx : matches) {
            const auto& g = catalog.items[idx];
            ImGui::PushID(int(idx));

            // Header bar: large 8-char code grouped visually into 4+4 halves (two-tone gold,
            // no literal space so keyboard typists always enter it without spaces).
            ImGui::SetWindowFontScale(1.42f);
            if (g.glyph.size() == 8) {
                const std::string h1 = g.glyph.substr(0, 4);
                const std::string h2 = g.glyph.substr(4, 4);
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.82f, 0.42f, 1.0f));
                ImGui::TextUnformatted(h1.c_str());
                ImGui::PopStyleColor();
                ImGui::SameLine(0.0f, 3.0f * base_scale);
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.94f, 0.88f, 0.68f, 1.0f));
                ImGui::TextUnformatted(h2.c_str());
                ImGui::PopStyleColor();
            } else {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.82f, 0.42f, 1.0f));
                ImGui::TextUnformatted(g.glyph.c_str());
                ImGui::PopStyleColor();
            }
            ImGui::SetWindowFontScale(1.0f);

            ImGui::SameLine();
            char meta[96];
            std::string rite_tags;
            if (g.fetid) rite_tags += "F";
            if (g.rotted) rite_tags += "R";
            if (g.cursed) rite_tags += "C";
            if (g.sinister) rite_tags += (rite_tags.empty() ? "Sinister" : "+S");
            if (g.terrible_curse) rite_tags += (rite_tags.empty() ? "TC" : "+TC");
            const char* ctype_lbl = g.chalice_type.c_str();
            if (g.chalice_type == "pthumeru") ctype_lbl = is_ru ? "Птумеру" : "Pthumeru";
            else if (g.chalice_type == "hintertomb") ctype_lbl = is_ru ? "Гробница" : "Hintertomb";
            else if (g.chalice_type == "loran") ctype_lbl = is_ru ? "Лоран" : "Loran";
            else if (g.chalice_type == "isz") ctype_lbl = is_ru ? "Изз" : "Isz";
            if (rite_tags.empty()) {
                std::snprintf(meta, sizeof(meta), "[%s · D%d]%s", ctype_lbl, g.depth,
                              g.featured ? " *" : "");
            } else {
                std::snprintf(meta, sizeof(meta), "[%s · D%d · %s]%s", ctype_lbl, g.depth,
                              rite_tags.c_str(), g.featured ? " *" : "");
            }
            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(ImVec4(0.68f, 0.74f, 0.84f, 1.0f), "%s", meta);

            // Right-aligned action buttons: Send to Game + Copy.
            const char* send_lbl = ime_open_now
                                       ? BbSettings::MenuText("Insert Now", "Ввести сейчас")
                                       : BbSettings::MenuText("Send to Game", "Ввести в игру");
            const char* copy_lbl = BbSettings::MenuText("Copy", "Копир.");
            const float send_w = ImGui::CalcTextSize(send_lbl).x + 22.0f * base_scale;
            const float copy_w = ImGui::CalcTextSize(copy_lbl).x + 22.0f * base_scale;
            const float right_x = ImGui::GetWindowContentRegionMax().x - send_w - copy_w - 8.0f * base_scale;
            if (right_x > ImGui::GetCursorPosX()) {
                ImGui::SameLine(right_x);
            } else {
                ImGui::SameLine();
            }

            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.46f, 0.34f, 0.14f, 0.92f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.62f, 0.46f, 0.18f, 1.0f));
            if (CompactButton(send_lbl)) {
                const bool sent_now = Frontend::WindowSDL::SubmitOrQueueTextInput(g.glyph);
                SDL_SetClipboardText(g.glyph.c_str());
                ImGui::SetClipboardText(g.glyph.c_str());
                char toast[192];
                if (sent_now) {
                    std::snprintf(toast, sizeof(toast),
                                  BbSettings::MenuText("Sent glyph '%s' to Altar!",
                                                       "Глиф '%s' отправлен на Алтарь!"),
                                  g.display_code.c_str());
                } else {
                    std::snprintf(toast, sizeof(toast),
                                  BbSettings::MenuText("Queued '%s' — open Search by Chalice Glyph & press Enter / A",
                                                       "Глиф '%s' готов — откройте Поиск по глифу и нажмите Enter / Крест"),
                                  g.display_code.c_str());
                }
                ShowToast(toast, 3.2f);
                SetOpen(false);
            }
            ImGui::PopStyleColor(2);

            ImGui::SameLine();
            if (CompactButton(copy_lbl)) {
                SDL_SetClipboardText(g.glyph.c_str());
                ImGui::SetClipboardText(g.glyph.c_str());
                char toast[128];
                std::snprintf(toast, sizeof(toast),
                              BbSettings::MenuText("Copied glyph: %s", "Скопирован глиф: %s"),
                              g.display_code.c_str());
                ShowToast(toast, 2.0f);
            }

            // Title & description.
            const std::string& title = is_ru ? g.name_ru : g.name_en;
            const std::string& desc = is_ru ? g.desc_ru : g.desc_en;
            ImGui::TextColored(ImVec4(0.94f, 0.92f, 0.88f, 1.0f), "%s", title.c_str());
            if (!desc.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.74f, 0.74f, 0.76f, 1.0f));
                ImGui::TextWrapped("%s", desc.c_str());
                ImGui::PopStyleColor();
            }
            ImGui::Separator();
            ImGui::PopID();
        }
        if (matches.empty()) {
            ImGui::TextDisabled("%s", BbSettings::MenuText(
                "No glyphs match your filter.", "По вашему запросу глифы не найдены."));
        }
    }
    ImGui::EndChild();
}

void DrawItemSpawnerTab() {
    const bool is_ru = BbSettings::Get().menu_language == BbSettings::MenuLanguage::Russian;
    const auto& catalog = BbItemSpawner::GetCatalog();
    const auto status = BbItemSpawner::GetStatus();
    const bool can_spawn = status.hooks_ready && status.in_world && !status.online_blocked;

    // 1. Status banner (Offline-only guard + in-world check + live Blood Echoes counter).
    if (status.online_blocked) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.28f, 0.10f, 0.10f, 0.90f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.86f, 0.34f, 0.34f, 0.85f));
        if (ImGui::BeginChild("##spawner_status_online", ImVec2(0.0f, 52.0f * base_scale), true,
                              ImGuiWindowFlags_NoScrollbar)) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.72f, 0.72f, 1.0f));
            ImGui::TextWrapped("%s", BbSettings::MenuText(
                "Item Spawner is disabled while Online Co-op is active. Switch to Offline mode "
                "to spawn items safely.",
                "Спавнер отключён в режиме онлайн-коопа. Перейдите в офлайн-режим, чтобы "
                "безопасно выдавать предметы."));
            ImGui::PopStyleColor();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    } else if (!status.hooks_ready) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.24f, 0.16f, 0.06f, 0.90f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.84f, 0.62f, 0.24f, 0.85f));
        if (ImGui::BeginChild("##spawner_status_nohooks", ImVec2(0.0f, 38.0f * base_scale), true,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            ImGui::SetCursorPosY(
                std::max(0.0f, (ImGui::GetWindowHeight() - ImGui::GetTextLineHeight()) * 0.5f));
            ImGui::TextColored(ImVec4(0.98f, 0.84f, 0.50f, 1.0f), "%s",
                               BbSettings::MenuText(
                                   "Native v1.09 spawn hooks are unavailable for this binary.",
                                   "Нативные хуки спавна v1.09 недоступны для этой сборки."));
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    } else if (!status.in_world) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.24f, 0.16f, 0.06f, 0.90f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.84f, 0.62f, 0.24f, 0.85f));
        if (ImGui::BeginChild("##spawner_status_menu", ImVec2(0.0f, 44.0f * base_scale), true,
                              ImGuiWindowFlags_NoScrollbar)) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.84f, 0.50f, 1.0f));
            ImGui::TextWrapped("%s", BbSettings::MenuText(
                "Load into a character first — spawning is disabled on Title and Loading screens.",
                "Сначала загрузите персонажа — выдача отключена в главном меню и на загрузке."));
            ImGui::PopStyleColor();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    } else {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.08f, 0.20f, 0.12f, 0.85f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.32f, 0.72f, 0.44f, 0.75f));
        if (ImGui::BeginChild("##spawner_status_ok", ImVec2(0.0f, 38.0f * base_scale), true,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            ImGui::SetCursorPosY(
                std::max(0.0f, (ImGui::GetWindowHeight() - ImGui::GetTextLineHeight()) * 0.5f));
            ImGui::TextColored(
                ImVec4(0.62f, 0.96f, 0.72f, 1.0f),
                BbSettings::MenuText(
                    "Offline Item Spawner: READY (%zu items)  |  Blood Echoes: %d",
                    "Офлайн-спавнер: ГОТОВ (%zu предм.)  |  Отголоски крови: %d"),
                catalog.size(), status.current_echoes);
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    }

    // 2. Blood Echoes quick-add bar.
    static int custom_echoes = 50000;
    ImGui::BeginDisabled(!can_spawn);
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(ImVec4(0.96f, 0.80f, 0.42f, 1.0f), "%s",
                       BbSettings::MenuText("Blood Echoes:", "Отголоски:"));
    auto echo_btn = [&](const char* lbl, int amt) {
        ImGui::SameLine();
        if (CompactButton(lbl)) {
            if (BbItemSpawner::QueueAddEchoes(amt)) {
                PlayOverlaySfx(BbUiSfx::Sound::Confirm);
                char toast[128];
                std::snprintf(toast, sizeof(toast),
                              BbSettings::MenuText("Queued +%d Blood Echoes",
                                                   "Начислено +%d отголосков крови"),
                              amt);
                ShowToast(toast, 2.2f);
            }
        }
    };
    echo_btn("+10K##e10k", 10'000);
    echo_btn("+100K##e100k", 100'000);
    echo_btn("+1M##e1m", 1'000'000);
    ImGui::SameLine();
    ImGui::SetNextItemWidth(96.0f * base_scale);
    ImGui::InputInt("##custom_echoes", &custom_echoes, 0, 0);
    custom_echoes = std::clamp(custom_echoes, 1, 999'999'999);
    ImGui::SameLine();
    if (CompactButton(BbSettings::MenuText("Add##add_echoes", "Выдать##add_echoes"))) {
        if (BbItemSpawner::QueueAddEchoes(custom_echoes)) {
            PlayOverlaySfx(BbUiSfx::Sound::Confirm);
            char toast[128];
            std::snprintf(toast, sizeof(toast),
                          BbSettings::MenuText("Queued +%d Blood Echoes",
                                               "Начислено +%d отголосков крови"),
                          custom_echoes);
            ShowToast(toast, 2.2f);
        }
    }
    ImGui::EndDisabled();

    if (catalog.empty()) {
        ImGui::Spacing();
        ImGui::TextWrapped("%s", BbSettings::MenuText(
            "Could not load item catalog from dvdroot_ps4/param/gameparam/gameparam.parambnd.dcx.",
            "Не удалось загрузить каталог предметов из dvdroot_ps4/param/gameparam/gameparam.parambnd.dcx."));
        return;
    }

    // 3. Instant EN/RU search bar + [Grid] / [List] view switcher.
    static char search_buf[128]{};
    static int cat_idx = 0; // Default: Weapons
    static int weapon_upgrade = 0;
    static int spawn_qty = 10;
    static std::uint32_t selected_raw_id = 0;
    static int selected_cat_val = -1;

    auto& settings = BbSettings::Get();
    const bool is_grid_mode =
        settings.spawner_view_mode.load(std::memory_order_relaxed) == BbSettings::SpawnerViewGrid;

    const char* clear_lbl = BbSettings::MenuText("Clear##spclr", "Очист.##spclr");
    const char* grid_lbl = BbSettings::MenuText("Grid##spview_grid", "Сетка##spview_grid");
    const char* list_lbl = BbSettings::MenuText("List##spview_list", "Список##spview_list");
    const float sp_x = ImGui::GetStyle().ItemSpacing.x;
    const float clear_w = ImGui::CalcTextSize(clear_lbl, nullptr, true).x + 20.0f * base_scale;
    const float grid_w = ImGui::CalcTextSize(grid_lbl, nullptr, true).x + 20.0f * base_scale;
    const float list_w = ImGui::CalcTextSize(list_lbl, nullptr, true).x + 20.0f * base_scale;
    const float right_ctrl_w = clear_w + grid_w + list_w + sp_x * 3.0f;

    ImGui::SetNextItemWidth(std::max(120.0f * base_scale,
                                     ImGui::GetContentRegionAvail().x - right_ctrl_w));
    ImGui::InputTextWithHint(
        "##spawner_search",
        BbSettings::MenuText("Search item, weapon, armor, chalice, rune (EN / RU)...",
                             "Поиск: оружие, броня, расходник, материал, чаша, руна..."),
        search_buf, sizeof(search_buf));
    ImGui::SameLine();
    if (ImGui::Button(clear_lbl, ImVec2(clear_w, 0.0f))) {
        search_buf[0] = '\0';
    }
    ImGui::SameLine();
    if (is_grid_mode) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.56f, 0.42f, 0.18f, 0.95f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.66f, 0.50f, 0.22f, 1.0f));
    }
    if (ImGui::Button(grid_lbl, ImVec2(grid_w, 0.0f))) {
        if (!is_grid_mode) {
            settings.spawner_view_mode.store(BbSettings::SpawnerViewGrid, std::memory_order_relaxed);
            BbSettings::Save();
            PlayOverlaySfx(BbUiSfx::Sound::Select);
        }
    }
    if (is_grid_mode) {
        ImGui::PopStyleColor(2);
    }
    ImGui::SameLine();
    if (!is_grid_mode) {
        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.56f, 0.42f, 0.18f, 0.95f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.66f, 0.50f, 0.22f, 1.0f));
    }
    if (ImGui::Button(list_lbl, ImVec2(list_w, 0.0f))) {
        if (is_grid_mode) {
            settings.spawner_view_mode.store(BbSettings::SpawnerViewList, std::memory_order_relaxed);
            BbSettings::Save();
            PlayOverlaySfx(BbUiSfx::Sound::Select);
        }
    }
    if (!is_grid_mode) {
        ImGui::PopStyleColor(2);
    }

    // 4. Category filter bar.
    struct SpawnerCatTab {
        int cat_filter; // -1 = All, else static_cast<int>(BbItemSpawner::Category)
        const char* en;
        const char* ru;
    };
    static constexpr SpawnerCatTab kCats[] = {
        {int(BbItemSpawner::Category::Weapons),     "Weapons",     "Оружие"},
        {int(BbItemSpawner::Category::Armor),       "Armor",       "Броня"},
        {int(BbItemSpawner::Category::Consumables), "Consumables", "Расходники"},
        {int(BbItemSpawner::Category::Materials),   "Materials",   "Материалы"},
        {int(BbItemSpawner::Category::Chalices),    "Chalices",    "Чаши"},
        {int(BbItemSpawner::Category::Runes),       "Runes",       "Руны"},
        {int(BbItemSpawner::Category::KeyItems),    "Key Items",   "Ключевые"},
        {-1,                                        "All",         "Все"},
    };
    for (int i = 0; i < int(std::size(kCats)); ++i) {
        if (i > 0) {
            const float next_w = ImGui::CalcTextSize(is_ru ? kCats[i].ru : kCats[i].en).x + 22.0f * base_scale;
            if (ImGui::GetContentRegionAvail().x > next_w) {
                ImGui::SameLine();
            }
        }
        const bool selected = (cat_idx == i);
        if (selected) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.56f, 0.42f, 0.18f, 0.95f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.66f, 0.50f, 0.22f, 1.0f));
        }
        char label[64];
        std::snprintf(label, sizeof(label), "%s##spcat_%d", is_ru ? kCats[i].ru : kCats[i].en, i);
        if (CompactButton(label)) {
            cat_idx = i;
        }
        if (selected) {
            ImGui::PopStyleColor(2);
        }
    }

    const int active_filter = kCats[cat_idx].cat_filter;

    // 5. Context controls: Weapon upgrade (+0..+10) or Stackable quantity (1..99).
    if (active_filter == int(BbItemSpawner::Category::Weapons) || active_filter == -1) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(BbSettings::MenuText("Weapon Level:", "Заточка оружия:"));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(130.0f * base_scale);
        ImGui::SliderInt("##sp_wep_lvl", &weapon_upgrade, 0, 10, "+%d");
        for (int preset : {0, 3, 6, 9, 10}) {
            ImGui::SameLine();
            char lbl[24];
            std::snprintf(lbl, sizeof(lbl), "+%d##wlvl_%d", preset, preset);
            if (CompactButton(lbl)) {
                weapon_upgrade = preset;
            }
        }
    }
    if (active_filter == int(BbItemSpawner::Category::Consumables) ||
        active_filter == int(BbItemSpawner::Category::Materials) || active_filter == -1) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(BbSettings::MenuText("Quantity:", "Количество:"));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(80.0f * base_scale);
        ImGui::InputInt("##sp_qty", &spawn_qty, 1, 10);
        spawn_qty = std::clamp(spawn_qty, 1, 99);
        for (int preset : {1, 10, 50, 99}) {
            ImGui::SameLine();
            char lbl[24];
            std::snprintf(lbl, sizeof(lbl), "x%d##qty_%d", preset, preset);
            if (CompactButton(lbl)) {
                spawn_qty = preset;
            }
        }
    }
    if (active_filter == int(BbItemSpawner::Category::KeyItems)) {
        ImGui::TextColored(
            ImVec4(0.98f, 0.78f, 0.40f, 1.0f), "%s",
            BbSettings::MenuText(
                "Note: Spawning story Key Items early may skip or break NPC quest triggers.",
                "Осторожно: ранняя выдача сюжетных ключевых предметов может сломать квесты NPC."));
    } else if (active_filter == int(BbItemSpawner::Category::Runes)) {
        ImGui::TextDisabled(
            "%s",
            BbSettings::MenuText(
                "Verified in-game Caryll Runes (including all 6 Oath Runes). Cut runes excluded.",
                "Только реально получаемые руны Кэрилла (включая все 6 рун клятв)."));
    }

    // Last execution feedback line.
    const std::string& last_msg = is_ru ? status.last_message_ru : status.last_message_en;
    if (!last_msg.empty()) {
        ImGui::TextColored(
            status.last_error ? ImVec4(1.0f, 0.52f, 0.52f, 1.0f) : ImVec4(0.62f, 0.96f, 0.72f, 1.0f),
            "%s", last_msg.c_str());
    }

    // 6. Filter catalog entries.
    const std::string folded_query = BbItemSpawner::FoldUtf8Lower(search_buf);
    std::vector<std::size_t> matches;
    matches.reserve(catalog.size());
    for (std::size_t i = 0; i < catalog.size(); ++i) {
        const auto& e = catalog[i];
        if (active_filter >= 0 && int(e.category) != active_filter) {
            continue;
        }
        if (!BbItemSpawner::MatchesQuery(e, folded_query)) {
            continue;
        }
        matches.push_back(i);
    }

    ImGui::TextDisabled(
        BbSettings::MenuText("Showing %zu of %zu items  |  Overflow goes to Hunter's Dream Storage",
                             "Показано %zu из %zu предм.  |  Излишки уходят в сундук Сна Охотника"),
        matches.size(), catalog.size());

    // Helper to trigger item spawn with toast feedback.
    auto trigger_spawn = [&](const BbItemSpawner::CatalogEntry& e) {
        const std::string& title = is_ru ? e.name_ru : e.name_en;
        const std::uint8_t eff_upgrade =
            e.category == BbItemSpawner::Category::Weapons
                ? static_cast<std::uint8_t>(std::min<int>(weapon_upgrade, int(e.max_upgrade)))
                : std::uint8_t(0);
        const std::uint32_t eff_count =
            (e.category == BbItemSpawner::Category::Consumables ||
             e.category == BbItemSpawner::Category::Materials) &&
                    e.max_stack > 1
                ? static_cast<std::uint32_t>(spawn_qty)
                : 1u;
        if (BbItemSpawner::QueueSpawnItem(e.category, e.raw_id, eff_count, eff_upgrade, e.name_en,
                                          e.name_ru)) {
            PlayOverlaySfx(BbUiSfx::Sound::Confirm);
            char toast[256];
            if (e.category == BbItemSpawner::Category::Weapons && eff_upgrade > 0) {
                std::snprintf(toast, sizeof(toast),
                              BbSettings::MenuText("Spawned %s +%u", "Выдано: %s +%u"),
                              title.c_str(), static_cast<unsigned>(eff_upgrade));
            } else if (eff_count > 1) {
                std::snprintf(toast, sizeof(toast),
                              BbSettings::MenuText("Spawned %s x%u", "Выдано: %s x%u"),
                              title.c_str(), static_cast<unsigned>(eff_count));
            } else {
                std::snprintf(toast, sizeof(toast),
                              BbSettings::MenuText("Spawned %s", "Выдано: %s"), title.c_str());
            }
            ShowToast(toast, 2.2f);
        }
    };

    // Keep selected item synced with current filter results for Grid view.
    std::size_t sel_match_pos = 0;
    bool sel_found = false;
    for (std::size_t m = 0; m < matches.size(); ++m) {
        const auto& e = catalog[matches[m]];
        if (e.raw_id == selected_raw_id && int(e.category) == selected_cat_val) {
            sel_match_pos = m;
            sel_found = true;
            break;
        }
    }
    if (!sel_found && !matches.empty()) {
        const auto& first = catalog[matches[0]];
        selected_raw_id = first.raw_id;
        selected_cat_val = int(first.category);
        sel_match_pos = 0;
        sel_found = true;
    }

    // 7. Scrollable item view (Matrix Grid or List + Icons).
    const float inspect_bar_h = (is_grid_mode && sel_found) ? (80.0f * base_scale) : 0.0f;
    const float scroll_h =
        is_grid_mode && sel_found
            ? std::max(120.0f * base_scale,
                       ImGui::GetContentRegionAvail().y - inspect_bar_h -
                           ImGui::GetStyle().ItemSpacing.y)
            : 0.0f;

    if (ImGui::BeginChild("##spawner_scroll", ImVec2(0.0f, scroll_h), true)) {
        const char* spawn_lbl = BbSettings::MenuText("Spawn", "Выдать");
        const float btn_w = ImGui::CalcTextSize(spawn_lbl).x + 22.0f * base_scale;

        if (matches.empty()) {
            ImGui::TextDisabled("%s", BbSettings::MenuText(
                "No items match your filter.", "По вашему запросу предметы не найдены."));
        } else if (is_grid_mode) {
            const float tile = 60.0f * base_scale;
            const float pad = 6.0f * base_scale;
            const float avail_w = ImGui::GetContentRegionAvail().x;
            const int cols = std::max(3, int((avail_w + pad) / (tile + pad)));
            const int total_rows = int((matches.size() + std::size_t(cols) - 1) / std::size_t(cols));
            ImDrawList* draw = ImGui::GetWindowDrawList();

            ImGuiListClipper clipper;
            clipper.Begin(total_rows, tile + pad);
            while (clipper.Step()) {
                for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r) {
                    const float row_y = ImGui::GetCursorScreenPos().y;
                    const float row_x0 = ImGui::GetCursorScreenPos().x;
                    for (int c = 0; c < cols; ++c) {
                        const std::size_t m_idx = std::size_t(r) * std::size_t(cols) + std::size_t(c);
                        if (m_idx >= matches.size()) {
                            break;
                        }
                        const std::size_t cat_entry_idx = matches[m_idx];
                        const auto& e = catalog[cat_entry_idx];
                        const bool is_sel = (m_idx == sel_match_pos);
                        const bool is_rune = (e.category == BbItemSpawner::Category::Runes);

                        const ImVec2 p0(row_x0 + float(c) * (tile + pad), row_y);
                        const ImVec2 p1(p0.x + tile, p0.y + tile);
                        ImGui::SetCursorScreenPos(p0);
                        ImGui::PushID(int(cat_entry_idx));
                        const bool clicked = ImGui::InvisibleButton("##tile", ImVec2(tile, tile));
                        const bool hovered = ImGui::IsItemHovered();
                        const bool dbl_click = hovered && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                        ImGui::PopID();

                        const ImU32 bg_col = is_sel
                                                 ? IM_COL32(46, 38, 24, 245)
                                                 : (hovered ? IM_COL32(36, 34, 30, 235)
                                                            : IM_COL32(18, 20, 24, 225));
                        const ImU32 brd_col = is_sel
                                                  ? IM_COL32(236, 204, 128, 255)
                                                  : (hovered ? IM_COL32(180, 152, 96, 220)
                                                             : IM_COL32(66, 70, 78, 180));
                        draw->AddRectFilled(p0, p1, bg_col, 4.0f * base_scale);
                        draw->AddRect(p0, p1, brd_col, 4.0f * base_scale, 0,
                                      is_sel ? 2.0f * base_scale : 1.0f);

                        const float inset = 4.0f * base_scale;
                        const bool drew_icon = BbGrimoireArt::DrawItemIcon(
                            draw, e.icon_id, is_rune, ImVec2(p0.x + inset, p0.y + inset),
                            ImVec2(p1.x - inset, p1.y - inset), 1.0f);
                        if (!drew_icon) {
                            const std::string& nm = is_ru ? e.name_ru : e.name_en;
                            const char* fallback = nm.empty() ? "?" : nm.c_str();
                            char abbr[4]{fallback[0], '\0', '\0', '\0'};
                            const ImVec2 tsz = ImGui::CalcTextSize(abbr);
                            draw->AddText(ImVec2(p0.x + (tile - tsz.x) * 0.5f,
                                                 p0.y + (tile - tsz.y) * 0.5f),
                                          IM_COL32(180, 174, 160, 220), abbr);
                        }

                        // Compact corner badge (Uncanny/Lost, Oath, Rune tier value).
                        if (!e.badge.empty()) {
                            const float bfont = std::max(10.0f, 11.0f * base_scale);
                            const ImVec2 bsz =
                                ImGui::GetFont()->CalcTextSizeA(bfont, FLT_MAX, 0.0f, e.badge.c_str());
                            const float bx0 = p1.x - bsz.x - 5.0f * base_scale;
                            const float by0 = p0.y + 2.0f * base_scale;
                            draw->AddRectFilled(
                                ImVec2(bx0 - 2.0f * base_scale, by0),
                                ImVec2(p1.x - 2.0f * base_scale, by0 + bsz.y + 2.0f * base_scale),
                                IM_COL32(10, 11, 14, 215), 2.0f * base_scale);
                            const ImU32 bcol = e.is_oath_rune ? IM_COL32(138, 220, 216, 255)
                                                              : IM_COL32(236, 206, 134, 255);
                            draw->AddText(ImGui::GetFont(), bfont, ImVec2(bx0, by0 + 1.0f), bcol,
                                          e.badge.c_str());
                        }

                        if (hovered) {
                            const std::string& title = is_ru ? e.name_ru : e.name_en;
                            const std::string& desc = is_ru ? e.desc_ru : e.desc_en;
                            ImGui::BeginTooltip();
                            ImGui::PushTextWrapPos(300.0f * base_scale);
                            ImGui::TextColored(ImVec4(0.96f, 0.88f, 0.68f, 1.0f), "%s",
                                               title.c_str());
                            if (!desc.empty()) {
                                ImGui::TextUnformatted(desc.c_str());
                            }
                            ImGui::TextDisabled("%s", BbSettings::MenuText(
                                "Click: Select  |  Double-Click: Spawn",
                                "Клик: выбрать  |  Двойной клик: выдать"));
                            ImGui::PopTextWrapPos();
                            ImGui::EndTooltip();
                        }

                        if (clicked) {
                            selected_raw_id = e.raw_id;
                            selected_cat_val = int(e.category);
                            sel_match_pos = m_idx;
                            PlayOverlaySfx(BbUiSfx::Sound::Select);
                        }
                        if (dbl_click && can_spawn) {
                            trigger_spawn(e);
                        }
                    }
                    ImGui::SetCursorScreenPos(ImVec2(row_x0, row_y + tile + pad));
                    ImGui::Dummy(ImVec2(1.0f, 0.0f));
                }
            }
            clipper.End();
        } else {
            // Classic List + Official Icons view.
            const float icon_sz = 38.0f * base_scale;
            ImDrawList* draw = ImGui::GetWindowDrawList();
            for (std::size_t idx : matches) {
                const auto& e = catalog[idx];
                ImGui::PushID(int(idx));

                const std::string& title = is_ru ? e.name_ru : e.name_en;
                const std::string& desc = is_ru ? e.desc_ru : e.desc_en;
                const bool is_rune = (e.category == BbItemSpawner::Category::Runes);

                const std::uint8_t eff_upgrade =
                    e.category == BbItemSpawner::Category::Weapons
                        ? static_cast<std::uint8_t>(std::min<int>(weapon_upgrade, int(e.max_upgrade)))
                        : std::uint8_t(0);
                const std::uint32_t eff_count =
                    (e.category == BbItemSpawner::Category::Consumables ||
                     e.category == BbItemSpawner::Category::Materials) &&
                            e.max_stack > 1
                        ? static_cast<std::uint32_t>(spawn_qty)
                        : 1u;

                const ImVec2 row_top = ImGui::GetCursorScreenPos();
                const ImVec2 ip0 = row_top;
                const ImVec2 ip1(ip0.x + icon_sz, ip0.y + icon_sz);
                draw->AddRectFilled(ip0, ip1, IM_COL32(18, 20, 24, 225), 3.0f * base_scale);
                draw->AddRect(ip0, ip1, IM_COL32(72, 76, 86, 180), 3.0f * base_scale);
                BbGrimoireArt::DrawItemIcon(draw, e.icon_id, is_rune,
                                            ImVec2(ip0.x + 2.0f * base_scale,
                                                   ip0.y + 2.0f * base_scale),
                                            ImVec2(ip1.x - 2.0f * base_scale,
                                                   ip1.y - 2.0f * base_scale),
                                            1.0f);

                ImGui::SetCursorScreenPos(ImVec2(ip1.x + 8.0f * base_scale, row_top.y));
                ImGui::BeginGroup();
                ImGui::AlignTextToFramePadding();
                if (e.category == BbItemSpawner::Category::Weapons && eff_upgrade > 0) {
                    ImGui::TextColored(ImVec4(0.96f, 0.93f, 0.86f, 1.0f), "%s +%u",
                                       title.c_str(), static_cast<unsigned>(eff_upgrade));
                } else {
                    ImGui::TextColored(ImVec4(0.96f, 0.93f, 0.86f, 1.0f), "%s", title.c_str());
                }

                if (e.is_oath_rune) {
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(0.56f, 0.88f, 0.86f, 1.0f), "%s",
                                       BbSettings::MenuText("[Oath]", "[Клятва]"));
                } else if (eff_count > 1) {
                    ImGui::SameLine();
                    ImGui::TextColored(ImVec4(0.68f, 0.78f, 0.90f, 1.0f), "x%u",
                                       static_cast<unsigned>(eff_count));
                } else if (e.category == BbItemSpawner::Category::Weapons && e.max_upgrade == 0) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("[+0]");
                }

                const float right_x = ImGui::GetWindowContentRegionMax().x - btn_w - 4.0f * base_scale;
                if (right_x > ImGui::GetCursorPosX()) {
                    ImGui::SameLine(right_x);
                } else {
                    ImGui::SameLine();
                }

                ImGui::BeginDisabled(!can_spawn);
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.46f, 0.34f, 0.14f, 0.92f));
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.62f, 0.46f, 0.18f, 1.0f));
                if (CompactButton(spawn_lbl)) {
                    trigger_spawn(e);
                }
                ImGui::PopStyleColor(2);
                ImGui::EndDisabled();

                if (!desc.empty()) {
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.72f, 0.76f, 0.80f, 1.0f));
                    ImGui::TextWrapped("%s", desc.c_str());
                    ImGui::PopStyleColor();
                }
                ImGui::EndGroup();

                if (ImGui::GetCursorScreenPos().y < ip1.y + 2.0f * base_scale) {
                    ImGui::SetCursorScreenPos(ImVec2(row_top.x, ip1.y + 2.0f * base_scale));
                }
                ImGui::Separator();
                ImGui::PopID();
            }
        }
    }
    ImGui::EndChild();

    // 8. Selected-item inspection footer bar for Classic Matrix Grid mode.
    if (is_grid_mode && sel_found) {
        const auto& e = catalog[matches[sel_match_pos]];
        const std::string& title = is_ru ? e.name_ru : e.name_en;
        const std::string& desc = is_ru ? e.desc_ru : e.desc_en;
        const bool is_rune = (e.category == BbItemSpawner::Category::Runes);
        const std::uint8_t eff_upgrade =
            e.category == BbItemSpawner::Category::Weapons
                ? static_cast<std::uint8_t>(std::min<int>(weapon_upgrade, int(e.max_upgrade)))
                : std::uint8_t(0);
        const std::uint32_t eff_count =
            (e.category == BbItemSpawner::Category::Consumables ||
             e.category == BbItemSpawner::Category::Materials) &&
                    e.max_stack > 1
                ? static_cast<std::uint32_t>(spawn_qty)
                : 1u;

        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.10f, 0.11f, 0.14f, 0.92f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.56f, 0.45f, 0.24f, 0.80f));
        if (ImGui::BeginChild("##spawner_grid_inspect", ImVec2(0.0f, inspect_bar_h), true,
                              ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse)) {
            ImDrawList* draw = ImGui::GetWindowDrawList();
            const float big_icon = 60.0f * base_scale;
            const ImVec2 p0 = ImGui::GetCursorScreenPos();
            const ImVec2 p1(p0.x + big_icon, p0.y + big_icon);
            draw->AddRectFilled(p0, p1, IM_COL32(18, 20, 24, 240), 4.0f * base_scale);
            draw->AddRect(p0, p1, IM_COL32(170, 144, 92, 220), 4.0f * base_scale);
            BbGrimoireArt::DrawItemIcon(draw, e.icon_id, is_rune,
                                        ImVec2(p0.x + 3.0f * base_scale, p0.y + 3.0f * base_scale),
                                        ImVec2(p1.x - 3.0f * base_scale, p1.y - 3.0f * base_scale),
                                        1.0f);

            const char* spawn_btn = BbSettings::MenuText("Spawn##grid_sp", "Выдать##grid_sp");
            const float sp_btn_w = std::max(96.0f * base_scale,
                                            ImGui::CalcTextSize(spawn_btn, nullptr, true).x +
                                                28.0f * base_scale);
            const float text_x = p1.x + 10.0f * base_scale;
            const float btn_x = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - sp_btn_w -
                                10.0f * base_scale;

            ImGui::SetCursorScreenPos(ImVec2(text_x, p0.y + 2.0f * base_scale));
            ImGui::PushTextWrapPos(std::max(text_x + 80.0f * base_scale, btn_x - 10.0f * base_scale));
            if (e.category == BbItemSpawner::Category::Weapons && eff_upgrade > 0) {
                ImGui::TextColored(ImVec4(0.98f, 0.90f, 0.68f, 1.0f), "%s +%u",
                                   title.c_str(), static_cast<unsigned>(eff_upgrade));
            } else if (eff_count > 1) {
                ImGui::TextColored(ImVec4(0.98f, 0.90f, 0.68f, 1.0f), "%s  x%u",
                                   title.c_str(), static_cast<unsigned>(eff_count));
            } else {
                ImGui::TextColored(ImVec4(0.98f, 0.90f, 0.68f, 1.0f), "%s", title.c_str());
            }
            if (!desc.empty()) {
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.76f, 0.78f, 0.82f, 1.0f));
                ImGui::TextWrapped("%s", desc.c_str());
                ImGui::PopStyleColor();
            }
            ImGui::PopTextWrapPos();

            ImGui::SetCursorScreenPos(ImVec2(btn_x, p0.y + (big_icon - 34.0f * base_scale) * 0.5f));
            ImGui::BeginDisabled(!can_spawn);
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.52f, 0.38f, 0.16f, 0.95f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.68f, 0.50f, 0.20f, 1.0f));
            if (ImGui::Button(spawn_btn, ImVec2(sp_btn_w, 34.0f * base_scale))) {
                trigger_spawn(e);
            }
            ImGui::PopStyleColor(2);
            ImGui::EndDisabled();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    }
}

void DrawBloodGemsTab() {
    const bool is_ru = BbSettings::Get().menu_language == BbSettings::MenuLanguage::Russian;
    const auto& db = BbGemStudio::GetDatabase();
    const auto status = BbItemSpawner::GetStatus();
    const bool can_spawn = status.hooks_ready && status.in_world && !status.online_blocked;

    // 1. Status banner (strict Offline-only + in-world + 100% legit engine rules notice).
    if (status.online_blocked) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.28f, 0.10f, 0.10f, 0.90f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.86f, 0.34f, 0.34f, 0.85f));
        if (ImGui::BeginChild("##gem_status_online", ImVec2(0.0f, 52.0f * base_scale), true,
                              ImGuiWindowFlags_NoScrollbar)) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.72f, 0.72f, 1.0f));
            ImGui::TextWrapped("%s", BbSettings::MenuText(
                "Blood Gem Studio is disabled while Online Co-op is active. Switch to Offline mode "
                "to craft gems.",
                "Конструктор самоцветов отключён в онлайн-коопе. Перейдите в офлайн-режим."));
            ImGui::PopStyleColor();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    } else if (!status.hooks_ready) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.24f, 0.16f, 0.06f, 0.90f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.84f, 0.62f, 0.24f, 0.85f));
        if (ImGui::BeginChild("##gem_status_nohooks", ImVec2(0.0f, 38.0f * base_scale), true,
                              ImGuiWindowFlags_NoScrollbar)) {
            ImGui::TextColored(ImVec4(0.98f, 0.84f, 0.50f, 1.0f), "%s",
                               BbSettings::MenuText(
                                   "Native v1.09 spawn hooks are unavailable for this binary.",
                                   "Нативные хуки спавна v1.09 недоступны для этой сборки."));
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    } else if (!status.in_world) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.24f, 0.16f, 0.06f, 0.90f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.84f, 0.62f, 0.24f, 0.85f));
        if (ImGui::BeginChild("##gem_status_menu", ImVec2(0.0f, 44.0f * base_scale), true,
                              ImGuiWindowFlags_NoScrollbar)) {
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.98f, 0.84f, 0.50f, 1.0f));
            ImGui::TextWrapped("%s", BbSettings::MenuText(
                "Load into a character first — crafting is disabled on Title and Loading screens.",
                "Сначала загрузите персонажа — выдача отключена в главном меню и на загрузке."));
            ImGui::PopStyleColor();
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    } else {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.08f, 0.20f, 0.12f, 0.85f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.32f, 0.72f, 0.44f, 0.75f));
        if (ImGui::BeginChild("##gem_status_ok", ImVec2(0.0f, 36.0f * base_scale), true,
                              ImGuiWindowFlags_NoScrollbar)) {
            ImGui::TextColored(
                ImVec4(0.62f, 0.96f, 0.72f, 1.0f), "%s",
                BbSettings::MenuText(
                    "Honest Blood Gem Studio: READY  |  100% Legit Drop Rules Enforced",
                    "Честный конструктор самоцветов: ГОТОВ  |  Только легальные комбинации игры"));
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
    }

    if (!db.loaded) {
        ImGui::Spacing();
        ImGui::TextWrapped("%s", BbSettings::MenuText(
            "Could not load Blood Gem tables from dvdroot_ps4/param/gameparam/gameparam.parambnd.dcx.",
            "Не удалось загрузить таблицы самоцветов из dvdroot_ps4/param/gameparam/gameparam.parambnd.dcx."));
        return;
    }

    // Persistent builder state (defaults to iconic R19 27.2% Physical Watcher Radial + Stamina Curse).
    static BbGemStudio::GemSpec spec{
        BbGemStudio::GemArchetype::CursedWatcher,
        BbGemStudio::GemShape::Radial,
        19,
        171600u,
        0u,
        320200u,
    };
    static int selected_preset = 0;

    // 2. S-Tier Meta Presets bar (1-click legitimate templates).
    const auto presets = BbGemStudio::GetMetaPresets();
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(ImVec4(0.96f, 0.80f, 0.42f, 1.0f), "%s",
                       BbSettings::MenuText("S-Tier Presets:", "S-тир пресеты:"));
    ImGui::SameLine();
    const char* cur_preset_lbl =
        (selected_preset >= 0 && selected_preset < int(presets.size()))
            ? (is_ru ? presets[selected_preset].label_ru : presets[selected_preset].label_en)
            : BbSettings::MenuText("Custom...", "Своя сборка...");
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    if (ImGui::BeginCombo("##gem_presets", cur_preset_lbl)) {
        for (int i = 0; i < int(presets.size()); ++i) {
            const bool sel = (selected_preset == i);
            if (ImGui::Selectable(is_ru ? presets[i].label_ru : presets[i].label_en, sel)) {
                selected_preset = i;
                spec.archetype = presets[i].archetype;
                spec.shape = presets[i].shape;
                spec.rating = presets[i].rating;
                spec.primary_cat_id = presets[i].primary_cat_id;
                spec.secondary_cat_id = presets[i].secondary_cat_id;
                spec.curse_cat_id = presets[i].curse_cat_id;
            }
            if (sel) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }

    ImGui::Separator();

    // 3. Archetype (Drop Source) selector.
    const auto& cur_meta = BbGemStudio::GetArchetypeMeta(spec.archetype);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(BbSettings::MenuText("Drop Type:", "Тип дропа:"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    if (ImGui::BeginCombo("##gem_arch", is_ru ? cur_meta.name_ru : cur_meta.name_en)) {
        for (int i = 0; i < int(BbGemStudio::GemArchetype::Count); ++i) {
            const auto arch = static_cast<BbGemStudio::GemArchetype>(i);
            const auto& m = BbGemStudio::GetArchetypeMeta(arch);
            const bool sel = (spec.archetype == arch);
            if (ImGui::Selectable(is_ru ? m.name_ru : m.name_en, sel)) {
                spec.archetype = arch;
                selected_preset = -1;
                if (m.droplet_only) {
                    spec.shape = BbGemStudio::GemShape::Droplet;
                } else if (spec.shape == BbGemStudio::GemShape::Droplet && !m.allow_droplet) {
                    spec.shape = BbGemStudio::GemShape::Radial;
                }
                spec.rating = std::clamp(spec.rating, m.min_rating, m.max_rating);
                if (!m.has_secondary) {
                    spec.secondary_cat_id = 0u;
                }
                if (!m.has_curse) {
                    spec.curse_cat_id = 0u;
                }
            }
            if (sel) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    const auto& meta = BbGemStudio::GetArchetypeMeta(spec.archetype);
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.70f, 0.74f, 0.80f, 1.0f));
    ImGui::TextWrapped("%s", is_ru ? meta.source_ru : meta.source_en);
    ImGui::PopStyleColor();

    // 4. Shape selector (illegal shapes automatically disabled).
    struct ShapeLabel {
        BbGemStudio::GemShape shape;
        const char* en;
        const char* ru;
    };
    static constexpr ShapeLabel kShapes[] = {
        {BbGemStudio::GemShape::Radial,   "Radial",   "Радиальный"},
        {BbGemStudio::GemShape::Triangle, "Triangle", "Треугольный"},
        {BbGemStudio::GemShape::Waning,   "Waning",   "Убывающий"},
        {BbGemStudio::GemShape::Circle,   "Circle",   "Круглый"},
        {BbGemStudio::GemShape::Droplet,  "Droplet",  "Капля (любой)"},
    };
    if (!db.IsShapeLegal(spec.archetype, spec.shape, spec.rating)) {
        spec.shape = meta.droplet_only ? BbGemStudio::GemShape::Droplet : BbGemStudio::GemShape::Radial;
    }
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(BbSettings::MenuText("Shape:", "Форма:"));
    for (int i = 0; i < int(std::size(kShapes)); ++i) {
        const auto sh = kShapes[i].shape;
        const bool legal = db.IsShapeLegal(spec.archetype, sh, spec.rating) ||
                           (spec.archetype == BbGemStudio::GemArchetype::UncursedPure &&
                            sh == BbGemStudio::GemShape::Droplet);
        const bool sel = (spec.shape == sh);
        const float next_w = ImGui::CalcTextSize(is_ru ? kShapes[i].ru : kShapes[i].en).x + 22.0f * base_scale;
        if (i == 0 || ImGui::GetContentRegionAvail().x > next_w) {
            ImGui::SameLine();
        }
        ImGui::BeginDisabled(!legal);
        if (sel) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.56f, 0.42f, 0.18f, 0.95f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.66f, 0.50f, 0.22f, 1.0f));
        }
        char lbl[64];
        std::snprintf(lbl, sizeof(lbl), "%s##gsh_%d", is_ru ? kShapes[i].ru : kShapes[i].en, i);
        if (ImGui::SmallButton(lbl)) {
            spec.shape = sh;
            selected_preset = -1;
            const int new_max = db.EffectiveMaxRating(spec.archetype, spec.shape, spec.primary_cat_id);
            if (spec.rating > new_max) {
                spec.rating = new_max;
            }
        }
        if (sel) {
            ImGui::PopStyleColor(2);
        }
        ImGui::EndDisabled();
    }

    // 5. Rating slider (strictly clamped to engine-legal [min_rating, effective_max_rating]).
    const int min_r = meta.min_rating;
    const int max_r = db.EffectiveMaxRating(spec.archetype, spec.shape, spec.primary_cat_id);
    spec.rating = std::clamp(spec.rating, min_r, max_r);

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(BbSettings::MenuText("Rating:", "Рейтинг:"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(160.0f * base_scale);
    if (ImGui::SliderInt("##gem_rating", &spec.rating, min_r, max_r, "%d")) {
        selected_preset = -1;
    }
    ImGui::SameLine();
    if (spec.rating == 20) {
        ImGui::TextColored(ImVec4(0.84f, 0.66f, 1.0f, 1.0f), "%s",
                           BbSettings::MenuText("Abyssal (Max)", "Бездны (Макс)"));
    } else if (spec.rating >= 17) {
        ImGui::TextColored(ImVec4(0.96f, 0.82f, 0.44f, 1.0f),
                           BbSettings::MenuText("Damp (6)  [max %d]", "Сырой (6)  [макс %d]"),
                           max_r);
    } else {
        ImGui::TextDisabled(BbSettings::MenuText("max %d", "макс %d"), max_r);
    }

    // 6. Primary Effect selector (auto-snaps to valid option whenever archetype/rating changes).
    const auto primaries = db.LegalPrimaries(spec.archetype, spec.rating);
    const BbGemStudio::GemEffectOption* cur_primary = nullptr;
    for (const auto& opt : primaries) {
        if (opt.category_id == spec.primary_cat_id) {
            cur_primary = &opt;
            break;
        }
    }
    if (!cur_primary && !primaries.empty()) {
        // Prefer Tempering (Physical ATK UP) as sensible default when switching archetypes.
        cur_primary = &primaries.front();
        for (const auto& opt : primaries) {
            if (opt.prefix_id == 1700u) {
                cur_primary = &opt;
                break;
            }
        }
        spec.primary_cat_id = cur_primary->category_id;
    }

    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(BbSettings::MenuText("Primary:", "Основной:"));
    ImGui::SameLine();
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
    const char* p_lbl = cur_primary ? (is_ru ? cur_primary->text_ru.c_str() : cur_primary->text_en.c_str())
                                    : "-";
    if (ImGui::BeginCombo("##gem_primary", p_lbl)) {
        for (const auto& opt : primaries) {
            const bool sel = (opt.category_id == spec.primary_cat_id);
            const char* txt = is_ru ? opt.text_ru.c_str() : opt.text_en.c_str();
            if (ImGui::Selectable(txt, sel)) {
                spec.primary_cat_id = opt.category_id;
                selected_preset = -1;
            }
            if (sel) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }

    // 7. Secondary Effect selector (strictly non-conflicting with primary; hidden if forbidden).
    if (meta.has_secondary) {
        const auto secs = db.LegalSecondaries(spec.archetype, spec.rating, spec.primary_cat_id);
        const BbGemStudio::GemEffectOption* cur_sec = nullptr;
        for (const auto& opt : secs) {
            if (opt.category_id == spec.secondary_cat_id) {
                cur_sec = &opt;
                break;
            }
        }
        if (!cur_sec && !secs.empty()) {
            cur_sec = &secs.front();
            for (const auto& opt : secs) {
                if (opt.prefix_id == 800u) { // Prefer flat physical as default secondary
                    cur_sec = &opt;
                    break;
                }
            }
            spec.secondary_cat_id = cur_sec->category_id;
        }
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(BbSettings::MenuText("Secondary:", "Вторичный:"));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        const char* s_lbl = cur_sec ? (is_ru ? cur_sec->text_ru.c_str() : cur_sec->text_en.c_str()) : "-";
        ImGui::BeginDisabled(meta.fixed_flat_arc_secondary);
        if (ImGui::BeginCombo("##gem_secondary", s_lbl)) {
            for (const auto& opt : secs) {
                const bool sel = (opt.category_id == spec.secondary_cat_id);
                const char* txt = is_ru ? opt.text_ru.c_str() : opt.text_en.c_str();
                if (ImGui::Selectable(txt, sel)) {
                    spec.secondary_cat_id = opt.category_id;
                    selected_preset = -1;
                }
                if (sel) {
                    ImGui::SetItemDefaultFocus();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
    } else {
        spec.secondary_cat_id = 0u;
    }

    // 8. Mandatory Curse selector (strictly non-conflicting with primary/secondary; hidden if clean).
    if (meta.has_curse) {
        const auto curses =
            db.LegalCurses(spec.archetype, spec.rating, spec.primary_cat_id, spec.secondary_cat_id);
        const BbGemStudio::GemEffectOption* cur_curse = nullptr;
        for (const auto& opt : curses) {
            if (opt.category_id == spec.curse_cat_id) {
                cur_curse = &opt;
                break;
            }
        }
        if (!cur_curse && !curses.empty()) {
            // Default to Stamina Cost UP (prefix 3100) if available — most popular legal curse.
            cur_curse = &curses.front();
            for (const auto& opt : curses) {
                if (opt.prefix_id == 3100u) {
                    cur_curse = &opt;
                    break;
                }
            }
            spec.curse_cat_id = cur_curse->category_id;
        }
        ImGui::AlignTextToFramePadding();
        ImGui::TextColored(ImVec4(0.96f, 0.56f, 0.56f, 1.0f), "%s",
                           meta.half_curse
                               ? BbSettings::MenuText("Half-Curse:", "Слаб. проклятие:")
                               : BbSettings::MenuText("Curse:", "Проклятие:"));
        ImGui::SameLine();
        ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x);
        const char* c_lbl = cur_curse ? (is_ru ? cur_curse->text_ru.c_str() : cur_curse->text_en.c_str())
                                      : "-";
        if (ImGui::BeginCombo("##gem_curse", c_lbl)) {
            for (const auto& opt : curses) {
                const bool sel = (opt.category_id == spec.curse_cat_id);
                const char* txt = is_ru ? opt.text_ru.c_str() : opt.text_en.c_str();
                if (ImGui::Selectable(txt, sel)) {
                    spec.curse_cat_id = opt.category_id;
                    selected_preset = -1;
                }
                if (sel) {
                    ImGui::SetItemDefaultFocus();
                }
            }
            ImGui::EndCombo();
        }
    } else {
        spec.curse_cat_id = 0u;
    }

    // 9. Validate through strict engine rules & render live Gem Preview Card.
    const auto resolved = db.ValidateAndResolve(spec);
    ImGui::Spacing();
    const ImVec4 card_bg =
        !resolved.valid       ? ImVec4(0.24f, 0.10f, 0.10f, 0.90f)
        : resolved.rating == 20 ? ImVec4(0.14f, 0.10f, 0.22f, 0.92f)
        : resolved.is_cursed    ? ImVec4(0.18f, 0.11f, 0.12f, 0.92f)
                                : ImVec4(0.10f, 0.15f, 0.18f, 0.92f);
    const ImVec4 card_border =
        !resolved.valid         ? ImVec4(0.86f, 0.34f, 0.34f, 0.85f)
        : resolved.rating == 20 ? ImVec4(0.76f, 0.56f, 0.98f, 0.85f)
        : resolved.is_cursed    ? ImVec4(0.86f, 0.44f, 0.38f, 0.85f)
                                : ImVec4(0.46f, 0.76f, 0.88f, 0.85f);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, card_bg);
    ImGui::PushStyleColor(ImGuiCol_Border, card_border);
    if (ImGui::BeginChild("##gem_preview_card", ImVec2(0.0f, 132.0f * base_scale), true)) {
        if (!resolved.valid) {
            ImGui::TextColored(ImVec4(1.0f, 0.56f, 0.56f, 1.0f), "%s",
                               is_ru ? resolved.error_ru.c_str() : resolved.error_en.c_str());
        } else {
            const std::string& gtitle = is_ru ? resolved.display_name_ru : resolved.display_name_en;
            ImGui::TextColored(ImVec4(0.98f, 0.88f, 0.62f, 1.0f), "%s", gtitle.c_str());

            const char* shape_str = is_ru ? kShapes[int(spec.shape)].ru : kShapes[int(spec.shape)].en;
            ImGui::TextColored(ImVec4(0.68f, 0.80f, 0.94f, 1.0f),
                               BbSettings::MenuText("Rating %d  |  %s",
                                                    "Рейтинг %d  |  %s"),
                               resolved.rating, shape_str);
            ImGui::Separator();

            ImGui::TextColored(ImVec4(0.96f, 0.95f, 0.90f, 1.0f), "  + %s",
                               is_ru ? resolved.primary_ru.c_str() : resolved.primary_en.c_str());
            if (!resolved.secondary_en.empty()) {
                ImGui::TextColored(ImVec4(0.76f, 0.88f, 1.0f, 1.0f), "  + %s",
                                   is_ru ? resolved.secondary_ru.c_str() : resolved.secondary_en.c_str());
            }
            if (!resolved.curse_en.empty()) {
                ImGui::TextColored(ImVec4(1.0f, 0.54f, 0.54f, 1.0f), "  - %s",
                                   is_ru ? resolved.curse_ru.c_str() : resolved.curse_en.c_str());
            }
        }
    }
    ImGui::EndChild();
    ImGui::PopStyleColor(2);

    // 10. Spawn buttons (Spawn x1 and Spawn x3 for full 3-slot weapon kits).
    auto spawn_n = [&](int n) {
        if (!resolved.valid) {
            return;
        }
        bool any_ok = false;
        for (int i = 0; i < n; ++i) {
            if (BbItemSpawner::QueueSpawnCustomGem(resolved.template_gen_id, resolved.shape_mask,
                                                   resolved.effects, resolved.display_name_en,
                                                   resolved.display_name_ru)) {
                any_ok = true;
            }
        }
        if (any_ok) {
            PlayOverlaySfx(BbUiSfx::Sound::Confirm);
            char toast[256];
            const std::string& gtitle = is_ru ? resolved.display_name_ru : resolved.display_name_en;
            if (n > 1) {
                std::snprintf(toast, sizeof(toast),
                              BbSettings::MenuText("Crafted %s x%d", "Создано: %s x%d"),
                              gtitle.c_str(), n);
            } else {
                std::snprintf(toast, sizeof(toast),
                              BbSettings::MenuText("Crafted %s", "Создано: %s"), gtitle.c_str());
            }
            ShowToast(toast, 2.5f);
        }
    };

    ImGui::BeginDisabled(!can_spawn || !resolved.valid);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.46f, 0.34f, 0.14f, 0.95f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.64f, 0.48f, 0.18f, 1.0f));
    const float x3_w = 110.0f * base_scale;
    const float main_w = std::max(140.0f * base_scale,
                                  ImGui::GetContentRegionAvail().x - x3_w - ImGui::GetStyle().ItemSpacing.x);
    if (ImGui::Button(BbSettings::MenuText("Spawn Blood Gem##spawn_gem1",
                                           "Выдать самоцвет##spawn_gem1"),
                      ImVec2(main_w, 32.0f * base_scale))) {
        spawn_n(1);
    }
    ImGui::SameLine();
    if (ImGui::Button(BbSettings::MenuText("Spawn x3##spawn_gem3", "Выдать x3##spawn_gem3"),
                      ImVec2(x3_w, 32.0f * base_scale))) {
        spawn_n(3);
    }
    ImGui::PopStyleColor(2);
    ImGui::EndDisabled();

    // Last execution status line.
    const std::string& last_msg = is_ru ? status.last_message_ru : status.last_message_en;
    if (!last_msg.empty()) {
        ImGui::Spacing();
        ImGui::TextColored(
            status.last_error ? ImVec4(1.0f, 0.52f, 0.52f, 1.0f) : ImVec4(0.62f, 0.96f, 0.72f, 1.0f),
            "%s", last_msg.c_str());
    }
}

void DrawRespecTab() {
    static long long last_poll_ns = 0;
    const long long now_ns = SteadyNowNs();
    if (now_ns - last_poll_ns > 120'000'000ll) {
        last_poll_ns = now_ns;
        BbRespec::RequestSnapshotRefresh();
    }

    const bool is_ru = (BbSettings::Get().menu_language == BbSettings::MenuLanguage::Russian);
    const auto& catalog = BbRespec::GetCatalog();
    const auto snap = BbRespec::GetSnapshot();

    if (snap.online_blocked) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.32f, 0.10f, 0.10f, 0.75f));
        ImGui::BeginChild("respec_online_warn", ImVec2(0, 46.0f * base_scale), true);
        ImGui::TextColored(ImVec4(1.0f, 0.58f, 0.58f, 1.0f), "%s",
                           BbSettings::MenuText(
                               "Respec is disabled while Online Co-op is active (Offline only).",
                               "Респек отключён в сетевом коопе (только оффлайн)."));
        ImGui::EndChild();
        ImGui::PopStyleColor();
        return;
    }

    if (!snap.hooks_ready) {
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.45f, 1.0f), "%s",
                           BbSettings::MenuText(
                               "Respec requires Bloodborne v1.09 (eboot.bin mismatch).",
                               "Респек требует Bloodborne v1.09 (несовпадение eboot.bin)."));
        return;
    }

    if (!catalog.loaded || catalog.origins.size() < BbRespec::kOriginCount) {
        ImGui::TextColored(ImVec4(1.0f, 0.78f, 0.38f, 1.0f), "%s",
                           BbSettings::MenuText(
                               "Could not load Origin tables from local gameparam.parambnd.dcx.",
                               "Не удалось загрузить таблицу происхождений из gameparam.parambnd.dcx."));
        return;
    }

    const bool can_edit = snap.in_world && !snap.online_blocked;
    if (!snap.in_world) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.28f, 0.22f, 0.08f, 0.70f));
        ImGui::BeginChild("respec_wait_world", ImVec2(0, 40.0f * base_scale), true);
        ImGui::TextColored(ImVec4(1.0f, 0.86f, 0.48f, 1.0f), "%s",
                           BbSettings::MenuText(
                               "Load into a character first — Respec is disabled on Title and Loading screens.",
                               "Сначала загрузите персонажа — Респек недоступен на титульном экране и загрузке."));
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::Spacing();
    }

    // Draft editor state synced automatically whenever character loads or a commit finishes.
    static bool draft_initialized = false;
    static bool last_in_world = false;
    static std::uint64_t synced_gen = ~0ull;
    static std::uint8_t draft_origin = 0;
    static std::array<std::int32_t, BbRespec::StatCount> draft_stats = {10, 10, 10, 10, 10, 10};
    static int draft_mode = static_cast<int>(BbRespec::Mode::HonestEchoes);

    auto sync_from_snapshot = [&]() {
        draft_origin = snap.origin < catalog.origins.size() ? snap.origin : 0;
        draft_stats = snap.stats;
        draft_initialized = true;
        synced_gen = snap.generation;
    };

    if (snap.in_world && (!draft_initialized || !last_in_world || snap.generation != synced_gen)) {
        sync_from_snapshot();
    }
    last_in_world = snap.in_world;

    // Live character header strip.
    if (snap.in_world) {
        const auto& cur_org = catalog.origins[snap.origin < catalog.origins.size() ? snap.origin : 0];
        const std::string& cur_org_name = is_ru ? cur_org.name_ru : cur_org.name_en;
        ImGui::TextColored(ImVec4(0.92f, 0.85f, 0.65f, 1.0f), "%s: %s  |  %s %d  |  %s: %d",
                           BbSettings::MenuText("Current", "Текущий"), cur_org_name.c_str(),
                           BbSettings::MenuText("BL", "Ур."), snap.level,
                           BbSettings::MenuText("Echoes", "Отголоски"), snap.echoes);
        ImGui::Spacing();
    }

    ImGui::BeginDisabled(!can_edit);

    // 1. Mode selector: Honest (Echoes Refund / Cost) vs Free Edit (Unrestricted Sandbox).
    ImGui::TextDisabled("%s", BbSettings::MenuText("Respec Mode", "Режим респека"));
    ImGui::RadioButton(BbSettings::MenuText("Honest (Echoes Refund / Cost)",
                                            "Честный (возврат / оплата отголосками)"),
                       &draft_mode, static_cast<int>(BbRespec::Mode::HonestEchoes));
    ImGui::SameLine();
    ImGui::RadioButton(BbSettings::MenuText("Free Edit (Sandbox)",
                                            "Свободный (бесплатно)"),
                       &draft_mode, static_cast<int>(BbRespec::Mode::FreeEdit));

    ImGui::Spacing();

    // 2. Origin (Starting Class) switcher.
    if (draft_origin >= catalog.origins.size()) {
        draft_origin = 0;
    }
    const auto& sel_org = catalog.origins[draft_origin];
    char origin_preview[160];
    std::snprintf(origin_preview, sizeof(origin_preview), "%s (%s %d)",
                  (is_ru ? sel_org.name_ru : sel_org.name_en).c_str(),
                  BbSettings::MenuText("Base BL", "Баз. ур."), sel_org.base_level);

    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::BeginCombo("##respec_origin", origin_preview)) {
        for (std::size_t i = 0; i < catalog.origins.size(); ++i) {
            const auto& o = catalog.origins[i];
            char item_lbl[200];
            std::snprintf(item_lbl, sizeof(item_lbl),
                          "%s (BL %d: %d/%d/%d/%d/%d/%d)##org_%zu",
                          (is_ru ? o.name_ru : o.name_en).c_str(), o.base_level,
                          o.base_stats[0], o.base_stats[1], o.base_stats[2],
                          o.base_stats[3], o.base_stats[4], o.base_stats[5], i);
            const bool selected = (draft_origin == i);
            if (ImGui::Selectable(item_lbl, selected)) {
                draft_origin = static_cast<std::uint8_t>(i);
                for (std::size_t s = 0; s < BbRespec::StatCount; ++s) {
                    draft_stats[s] = std::max(draft_stats[s], o.base_stats[s]);
                }
                PlayOverlaySfx(BbUiSfx::Sound::Select);
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
        }
        ImGui::EndCombo();
    }
    const std::string& org_desc = is_ru ? sel_org.desc_ru : sel_org.desc_en;
    if (!org_desc.empty()) {
        ImGui::TextDisabled("%s", org_desc.c_str());
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // 3. Attribute editors (VIT / END / STR / SKL / BLT / ARC).
    static constexpr const char* kStatNamesEn[BbRespec::StatCount] = {
        "Vitality", "Endurance", "Strength", "Skill", "Bloodtinge", "Arcane",
    };
    static constexpr const char* kStatNamesRu[BbRespec::StatCount] = {
        "Живучесть", "Выносливость", "Сила", "Ловкость", "Оттенок крови", "Тайна",
    };

    const auto& cur_org_sel = catalog.origins[draft_origin];
    const float label_col_w = 138.0f * base_scale;
    const float btn_sm_w = 28.0f * base_scale;
    const float btn_md_w = 34.0f * base_scale;
    const float delta_col_w = 54.0f * base_scale;

    for (std::size_t i = 0; i < BbRespec::StatCount; ++i) {
        const int min_v = cur_org_sel.base_stats[i];
        int val = std::clamp(draft_stats[i], min_v, BbRespec::kMaxStatValue);
        draft_stats[i] = val;
        const int diff = val - snap.stats[i];

        ImGui::PushID(static_cast<int>(i));
        ImGui::AlignTextToFramePadding();
        ImGui::Text("%s", is_ru ? kStatNamesRu[i] : kStatNamesEn[i]);
        ImGui::SameLine(label_col_w);
        ImGui::TextDisabled("[%2d]", min_v);
        ImGui::SameLine();

        if (ImGui::Button("-10", ImVec2(btn_md_w, 0))) {
            draft_stats[i] = std::max(min_v, val - 10);
        }
        ImGui::SameLine(0.0f, 3.0f * base_scale);
        if (ImGui::Button("-", ImVec2(btn_sm_w, 0))) {
            draft_stats[i] = std::max(min_v, val - 1);
        }
        ImGui::SameLine(0.0f, 4.0f * base_scale);

        const float avail = ImGui::GetContentRegionAvail().x - btn_sm_w - btn_md_w - delta_col_w -
                            18.0f * base_scale;
        ImGui::SetNextItemWidth(std::max(80.0f * base_scale, avail));
        if (ImGui::SliderInt("##stat", &draft_stats[i], min_v, BbRespec::kMaxStatValue)) {
            draft_stats[i] = std::clamp(draft_stats[i], min_v, BbRespec::kMaxStatValue);
        }

        ImGui::SameLine(0.0f, 4.0f * base_scale);
        if (ImGui::Button("+", ImVec2(btn_sm_w, 0))) {
            draft_stats[i] = std::min(BbRespec::kMaxStatValue, val + 1);
        }
        ImGui::SameLine(0.0f, 3.0f * base_scale);
        if (ImGui::Button("+10", ImVec2(btn_md_w, 0))) {
            draft_stats[i] = std::min(BbRespec::kMaxStatValue, val + 10);
        }
        ImGui::SameLine(0.0f, 6.0f * base_scale);
        if (diff > 0) {
            ImGui::TextColored(ImVec4(0.55f, 0.96f, 0.65f, 1.0f), "(+%d)", diff);
        } else if (diff < 0) {
            ImGui::TextColored(ImVec4(1.0f, 0.76f, 0.42f, 1.0f), "(%d)", diff);
        } else {
            ImGui::TextDisabled("  -");
        }
        ImGui::PopID();
    }

    ImGui::Spacing();

    // Quick helper buttons: Reset to Origin Base, Max All (99), & Revert.
    if (ImGui::Button(BbSettings::MenuText("Reset to Origin Base##respec_base",
                                           "Сбросить до базы класса##respec_base"))) {
        draft_stats = cur_org_sel.base_stats;
        PlayOverlaySfx(BbUiSfx::Sound::Select);
    }
    ImGui::SameLine();
    if (ImGui::Button(BbSettings::MenuText("Max All (99)##respec_max99",
                                           "Все по 99##respec_max99"))) {
        draft_stats.fill(BbRespec::kMaxStatValue);
        PlayOverlaySfx(BbUiSfx::Sound::Select);
    }
    ImGui::SameLine();
    if (ImGui::Button(BbSettings::MenuText("Revert##respec_rev", "Отменить##respec_rev"))) {
        sync_from_snapshot();
        PlayOverlaySfx(BbUiSfx::Sound::Select);
    }

    ImGui::Spacing();

    // 4. Live evaluation & preview card.
    const auto mode_enum = static_cast<BbRespec::Mode>(draft_mode);
    const auto plan = BbRespec::EvaluatePlan(catalog, mode_enum, snap.level, snap.echoes,
                                             draft_origin, draft_stats);
    const bool has_changes =
        (draft_origin != snap.origin) || (draft_stats != snap.stats);

    ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.11f, 0.11f, 0.14f, 0.85f));
    ImGui::PushStyleColor(ImGuiCol_Border,
                          plan.valid ? ImVec4(0.55f, 0.46f, 0.24f, 0.9f)
                                     : ImVec4(0.65f, 0.28f, 0.28f, 0.9f));
    ImGui::BeginChild("respec_preview", ImVec2(0, 96.0f * base_scale), true);
    ImGui::TextColored(ImVec4(0.95f, 0.86f, 0.58f, 1.0f), "%s: %d -> %d    |    HP: %d -> %d    |    %s: %d -> %d",
                       BbSettings::MenuText("Blood Level", "Уровень"), snap.level, plan.new_level,
                       snap.base_max_hp, plan.preview_base_hp,
                       BbSettings::MenuText("Stamina", "Выносл."),
                       snap.base_max_stamina, plan.preview_base_stamina);

    if (mode_enum == BbRespec::Mode::FreeEdit) {
        ImGui::TextColored(ImVec4(0.58f, 0.96f, 0.68f, 1.0f), "%s",
                           BbSettings::MenuText("Free Edit: 0 Blood Echoes spent or refunded.",
                                                "Свободный режим: 0 отголосков (без трат и возврата)."));
    } else {
        if (plan.echo_delta > 0) {
            ImGui::TextColored(ImVec4(0.58f, 0.96f, 0.68f, 1.0f),
                               BbSettings::MenuText("Blood Echoes Refund: +%lld (exact level-up cost)",
                                                    "Возврат отголосков крови: +%lld (точная стоимость уровней)"),
                               static_cast<long long>(plan.echo_delta));
        } else if (plan.echo_delta < 0) {
            const bool can_afford = (-plan.echo_delta <= static_cast<std::int64_t>(snap.echoes));
            ImGui::TextColored(can_afford ? ImVec4(1.0f, 0.84f, 0.46f, 1.0f)
                                          : ImVec4(1.0f, 0.48f, 0.48f, 1.0f),
                               BbSettings::MenuText("Blood Echoes Cost: -%lld (have %d)",
                                                    "Стоимость в отголосках: -%lld (есть %d)"),
                               static_cast<long long>(-plan.echo_delta), snap.echoes);
        } else {
            ImGui::TextColored(ImVec4(0.58f, 0.96f, 0.68f, 1.0f), "%s",
                               BbSettings::MenuText("Same Blood Level: 0 Blood Echoes cost (free respec).",
                                                    "Тот же уровень крови: 0 отголосков (бесплатный перенос статов)."));
        }
    }

    if (!plan.valid && !plan.error_en.empty()) {
        ImGui::TextColored(ImVec4(1.0f, 0.50f, 0.50f, 1.0f), "%s",
                           (is_ru ? plan.error_ru : plan.error_en).c_str());
    } else if (draft_origin != snap.origin) {
        ImGui::TextColored(ImVec4(0.74f, 0.88f, 1.0f, 1.0f), "%s: %s -> %s",
                           BbSettings::MenuText("Origin switch", "Смена класса"),
                           (is_ru ? catalog.origins[snap.origin].name_ru
                                  : catalog.origins[snap.origin].name_en).c_str(),
                           (is_ru ? cur_org_sel.name_ru : cur_org_sel.name_en).c_str());
    }
    ImGui::EndChild();
    ImGui::PopStyleColor(2);

    ImGui::Spacing();

    // 5. Apply button.
    ImGui::BeginDisabled(!plan.valid || !has_changes);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.46f, 0.34f, 0.14f, 0.95f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.64f, 0.48f, 0.18f, 1.0f));
    if (ImGui::Button(BbSettings::MenuText("Apply Respec##apply_respec",
                                           "Применить респек##apply_respec"),
                      ImVec2(-1.0f, 34.0f * base_scale))) {
        if (BbRespec::QueueApplyRespec(mode_enum, draft_origin, draft_stats)) {
            PlayOverlaySfx(BbUiSfx::Sound::Confirm);
            ShowToast(BbSettings::MenuText("Respec applied!", "Респек применён!"), 2.5f);
        }
    }
    ImGui::PopStyleColor(2);
    ImGui::EndDisabled();

    ImGui::EndDisabled(); // !can_edit

    const std::string& last_msg = is_ru ? snap.last_message_ru : snap.last_message_en;
    if (!last_msg.empty()) {
        ImGui::Spacing();
        ImGui::TextColored(
            snap.last_error ? ImVec4(1.0f, 0.52f, 0.52f, 1.0f) : ImVec4(0.62f, 0.96f, 0.72f, 1.0f),
            "%s", last_msg.c_str());
    }
}

void DrawTravelTab() {
    const bool is_ru = (BbSettings::Get().menu_language == BbSettings::MenuLanguage::Russian);
    if (ImGui::IsWindowAppearing() || (ImGui::GetFrameCount() % 15) == 0) {
        BbCheats::RequestStatusRefresh();
    }
    const auto status = BbCheats::GetStatus();
    const bool can_warp = status.hooks_ready && status.in_world && !status.online_blocked;

    if (status.online_blocked) {
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.45f, 1.0f), "%s",
                           BbSettings::MenuText(
                               "Fast Travel is disabled during Online Co-op.",
                               "Быстрое перемещение отключено во время сетевого коопа."));
        ImGui::Separator();
    } else if (!status.hooks_ready) {
        ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.45f, 1.0f), "%s",
                           BbSettings::MenuText(
                               "Fast Travel requires Bloodborne v1.09 (eboot.bin mismatch).",
                               "Быстрое перемещение требует Bloodborne v1.09 (несовпадение eboot.bin)."));
        ImGui::Separator();
    } else if (!status.in_world) {
        ImGui::TextColored(ImVec4(0.95f, 0.85f, 0.48f, 1.0f), "%s",
                           BbSettings::MenuText(
                               "Load into a character first — Travel activates in-game (Offline only).",
                               "Сначала загрузите персонажа — перемещение работает только в игре (офлайн)."));
        ImGui::Separator();
    } else {
        ImGui::TextDisabled("%s", BbSettings::MenuText(
            "Instant loading-screen warp to any lamp (no animation). Auto-disables Fly/Noclip & heals on arrival.",
            "Мгновенный переход к любой лампе через экран загрузки (без анимации). Сбрасывает Fly/Noclip и лечит."));
    }

    auto trigger_warp = [&](std::int32_t bonfire_id, const char* name_en, const char* name_ru) {
        if (!can_warp) {
            return;
        }
        if (BbCheats::QueueWarpToLamp(bonfire_id)) {
            PlayOverlaySfx(BbUiSfx::Sound::Confirm);
            char toast[192];
            std::snprintf(toast, sizeof(toast),
                          BbSettings::MenuText("Warping to %s...", "Перемещение: %s..."),
                          is_ru ? name_ru : name_en);
            ShowToast(toast, 2.5f);
            SetOpen(false);
        }
    };

    ImGui::BeginDisabled(!can_warp);
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.32f, 0.25f, 0.14f, 0.92f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.48f, 0.38f, 0.20f, 1.0f));
    if (ImGui::Button(BbSettings::MenuText(
                          "Warp to Hunter's Dream (Instant Escape)##tr_dream",
                          "В Сон Охотника (аварийный выход)##tr_dream"),
                      ImVec2(-1.0f, 32.0f * base_scale))) {
        trigger_warp(BbLampBonfire::kDreamDefaultBonfireId, "Hunter's Dream", "Сон Охотника");
    }
    ImGui::PopStyleColor(2);
    ImGui::EndDisabled();

    ImGui::Spacing();

    // Exact Coordinate Teleport (supports pasting `[Loc] ... [mXX_YY] | Pos=(x, y, z)` log lines
    // or manual Map + X/Y/Z input; instant on current map, auto-warps + snaps on another map).
    if (ImGui::CollapsingHeader(
            BbSettings::MenuText("Coordinate Teleport (Exact Pos / [Loc] Paste)###tr_coord_hdr",
                                 "Телепорт по координатам (X/Y/Z или вставка [Loc])###tr_coord_hdr"),
            ImGuiTreeNodeFlags_DefaultOpen)) {
        struct MapOption {
            std::uint32_t packed;
            const char* code;
            const char* name_en;
            const char* name_ru;
        };
        static constexpr std::array<MapOption, 17> kMapOptions{{
            {0x00000000u, "Current", "Current Map (Instant)",           "Текущая карта (мгновенно)"},
            {0x15000000u, "m21_00",  "Hunter's Dream",                  "Сон Охотника"},
            {0x15010000u, "m21_01",  "Abandoned Old Workshop",          "Заброшенная мастерская"},
            {0x16000000u, "m22_00",  "Hemwick Charnel Lane",            "Переулок Хемвик"},
            {0x17000000u, "m23_00",  "Old Yharnam",                     "Старый Ярнам"},
            {0x18000000u, "m24_00",  "Cathedral Ward",                  "Соборный округ"},
            {0x18010000u, "m24_01",  "Central Yharnam",                 "Центральный Ярнам"},
            {0x18020000u, "m24_02",  "Upper Cathedral Ward",            "Верхний Соборный округ"},
            {0x19000000u, "m25_00",  "Forsaken Cainhurst Castle",       "Замок Кейнхёрст"},
            {0x1A000000u, "m26_00",  "Nightmare of Mensis",             "Кошмар Менсиса"},
            {0x1B000000u, "m27_00",  "Forbidden Woods",                 "Запретный лес"},
            {0x1C000000u, "m28_00",  "Yahar'gul, Unseen Village",       "Яаарг'ул"},
            {0x20000000u, "m32_00",  "Byrgenwerth / Lecture / Lake",    "Бюргенверт / Лекторий / Озеро"},
            {0x21000000u, "m33_00",  "Nightmare Frontier",              "Граница кошмара"},
            {0x22000000u, "m34_00",  "Hunter's Nightmare (DLC)",        "Кошмар охотника (DLC)"},
            {0x23000000u, "m35_00",  "Research Hall (DLC)",             "Зал исследований (DLC)"},
            {0x24000000u, "m36_00",  "Fishing Hamlet (DLC)",            "Рыбацкая деревня (DLC)"},
        }};

        static char paste_buf[256] = {};
        static int map_opt_idx = 0;
        static float tp_x = 0.0f;
        static float tp_y = 0.0f;
        static float tp_z = 0.0f;
        static float tp_yaw = 0.0f;
        static float tp_pitch = 0.0f;
        static float tp_rot = 0.0f;
        static bool tp_set_cam = false;
        static bool tp_set_rot = false;
        static bool tp_initialized = false;

        if (!tp_initialized && status.has_pos) {
            tp_x = status.current_pos[0];
            tp_y = status.current_pos[1];
            tp_z = status.current_pos[2];
            if (status.has_cam) {
                tp_yaw = status.current_cam_yaw_deg;
                tp_pitch = status.current_cam_pitch_deg;
                tp_set_cam = true;
            }
            if (status.has_char_rot) {
                tp_rot = status.current_char_rot_deg;
                tp_set_rot = true;
            }
            tp_initialized = true;
        }

        // Live current position + camera angle + body facing readout + Copy [Loc] button
        if (status.in_world && status.has_pos) {
            const std::uint32_t pm = status.current_packed_map;
            const std::uint32_t area = (pm >> 24) & 0xFFu;
            const std::uint32_t blk = (pm >> 16) & 0xFFu;
            char cur_line[224]{};
            if (status.has_cam && status.has_char_rot) {
                std::snprintf(
                    cur_line, sizeof(cur_line),
                    "[m%02u_%02u] | Pos=(%.2f, %.2f, %.2f) Cam=(yaw=%.2f, pitch=%+.2f, rot=%.2f)",
                    area, blk, status.current_pos[0], status.current_pos[1], status.current_pos[2],
                    status.current_cam_yaw_deg, status.current_cam_pitch_deg,
                    status.current_char_rot_deg);
            } else if (status.has_cam) {
                std::snprintf(cur_line, sizeof(cur_line),
                              "[m%02u_%02u] | Pos=(%.2f, %.2f, %.2f) Cam=(yaw=%.2f, pitch=%+.2f)",
                              area, blk, status.current_pos[0], status.current_pos[1],
                              status.current_pos[2], status.current_cam_yaw_deg,
                              status.current_cam_pitch_deg);
            } else {
                std::snprintf(cur_line, sizeof(cur_line), "[m%02u_%02u] | Pos=(%.2f, %.2f, %.2f)",
                              area, blk, status.current_pos[0], status.current_pos[1],
                              status.current_pos[2]);
            }
            ImGui::TextDisabled("%s %s", BbSettings::MenuText("Current:", "Текущая:"), cur_line);
            ImGui::SameLine();
            if (ImGui::SmallButton(BbSettings::MenuText("Copy##tr_copy_pos", "Копир.##tr_copy_pos"))) {
                SDL_SetClipboardText(cur_line);
                ImGui::SetClipboardText(cur_line);
                PlayOverlaySfx(BbUiSfx::Sound::Select);
                ShowToast(BbSettings::MenuText("Copied current [Loc] position & camera angle.",
                                               "Текущие координаты и угол камеры [Loc] скопированы."),
                          1.8f);
            }
            ImGui::SameLine();
            if (ImGui::SmallButton(BbSettings::MenuText("Use##tr_use_pos", "Взять##tr_use_pos"))) {
                tp_x = status.current_pos[0];
                tp_y = status.current_pos[1];
                tp_z = status.current_pos[2];
                if (status.has_cam) {
                    tp_yaw = status.current_cam_yaw_deg;
                    tp_pitch = status.current_cam_pitch_deg;
                    tp_set_cam = true;
                }
                if (status.has_char_rot) {
                    tp_rot = status.current_char_rot_deg;
                    tp_set_rot = true;
                } else {
                    tp_set_rot = false;
                }
                map_opt_idx = 0;
                paste_buf[0] = '\0';
                PlayOverlaySfx(BbUiSfx::Sound::Select);
            }
        }

        auto apply_parsed_text = [&](const char* txt) -> bool {
            BbCheats::TeleportTarget parsed{};
            if (!BbCheats::ParseTeleportInput(txt, parsed)) {
                return false;
            }
            tp_x = parsed.x;
            tp_y = parsed.y;
            tp_z = parsed.z;
            if (parsed.has_cam) {
                tp_yaw = parsed.cam_yaw_deg;
                tp_pitch = parsed.cam_pitch_deg;
                tp_set_cam = true;
            } else {
                tp_set_cam = false;
            }
            if (parsed.has_char_rot) {
                tp_rot = parsed.char_rot_deg;
                tp_set_rot = true;
            } else {
                tp_set_rot = false;
            }
            map_opt_idx = 0;
            if (parsed.has_map) {
                for (int k = 1; k < int(kMapOptions.size()); ++k) {
                    if (kMapOptions[std::size_t(k)].packed == parsed.packed_map) {
                        map_opt_idx = k;
                        break;
                    }
                }
            }
            return true;
        };

        // Quick paste bar: live-parses immediately on Ctrl+V or typing (no Enter required).
        ImGui::BeginDisabled(!can_warp);
        ImGui::SetNextItemWidth(-156.0f * base_scale);
        if (ImGui::InputTextWithHint(
                "##tr_coord_paste",
                BbSettings::MenuText("Paste [Loc] line (Pos + Cam) or X, Y, Z...",
                                     "Вставьте строку [Loc] (Pos + Cam) или X, Y, Z..."),
                paste_buf, sizeof(paste_buf))) {
            (void)apply_parsed_text(paste_buf);
        }
        ImGui::SameLine();
        if (ImGui::Button(BbSettings::MenuText("Paste##tr_paste_btn", "Вставить##tr_paste_btn"),
                          ImVec2(74.0f * base_scale, 0.0f))) {
            const char* clip = ImGui::GetClipboardText();
            char* sdl_clip = nullptr;
            if (!clip || !*clip) {
                sdl_clip = SDL_GetClipboardText();
                clip = sdl_clip;
            }
            if (clip && *clip) {
                std::snprintf(paste_buf, sizeof(paste_buf), "%s", clip);
                if (apply_parsed_text(paste_buf)) {
                    PlayOverlaySfx(BbUiSfx::Sound::Select);
                    ShowToast(BbSettings::MenuText("Parsed map, coordinates & camera.",
                                                   "Карта, координаты и камера распознаны."),
                              2.0f);
                } else {
                    ShowToast(BbSettings::MenuText("Clipboard does not contain 3 coordinates.",
                                                   "В буфере не найдены 3 координаты."),
                              2.0f);
                }
            }
            if (sdl_clip) {
                SDL_free(sdl_clip);
            }
        }
        ImGui::SameLine();
        if (ImGui::Button(BbSettings::MenuText("Parse##tr_parse_btn", "Разбор##tr_parse_btn"),
                          ImVec2(-1.0f, 0.0f))) {
            if (apply_parsed_text(paste_buf)) {
                PlayOverlaySfx(BbUiSfx::Sound::Select);
            } else {
                ShowToast(BbSettings::MenuText("Could not parse X, Y, Z.",
                                               "Не удалось распознать X, Y, Z."),
                          2.0f);
            }
        }

        // Map selector + X / Y / Z fields + Teleport button
        const auto& cur_opt = kMapOptions[std::size_t(map_opt_idx)];
        char map_lbl[96]{};
        if (map_opt_idx == 0) {
            std::snprintf(map_lbl, sizeof(map_lbl), "%s",
                          is_ru ? cur_opt.name_ru : cur_opt.name_en);
        } else {
            std::snprintf(map_lbl, sizeof(map_lbl), "[%s] %s", cur_opt.code,
                          is_ru ? cur_opt.name_ru : cur_opt.name_en);
        }
        ImGui::SetNextItemWidth(250.0f * base_scale);
        if (ImGui::BeginCombo("##tr_coord_map", map_lbl)) {
            for (int k = 0; k < int(kMapOptions.size()); ++k) {
                const auto& opt = kMapOptions[std::size_t(k)];
                char opt_lbl[96]{};
                if (k == 0) {
                    std::snprintf(opt_lbl, sizeof(opt_lbl), "%s",
                                  is_ru ? opt.name_ru : opt.name_en);
                } else {
                    std::snprintf(opt_lbl, sizeof(opt_lbl), "[%s] %s", opt.code,
                                  is_ru ? opt.name_ru : opt.name_en);
                }
                if (ImGui::Selectable(opt_lbl, map_opt_idx == k)) {
                    map_opt_idx = k;
                    PlayOverlaySfx(BbUiSfx::Sound::Select);
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        const float coord_w = 82.0f * base_scale;
        bool manual_edit = false;
        ImGui::SetNextItemWidth(coord_w);
        manual_edit |= ImGui::InputFloat("X##tr_x", &tp_x, 0.0f, 0.0f, "%.2f");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(coord_w);
        manual_edit |= ImGui::InputFloat("Y##tr_y", &tp_y, 0.0f, 0.0f, "%.2f");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(coord_w);
        manual_edit |= ImGui::InputFloat("Z##tr_z", &tp_z, 0.0f, 0.0f, "%.2f");

        // Optional exact camera orientation (Yaw / Pitch in degrees, matching `[Loc]` telemetry)
        ImGui::Checkbox(BbSettings::MenuText("Set Camera##tr_set_cam", "Угол камеры##tr_set_cam"),
                        &tp_set_cam);
        ImGui::BeginDisabled(!tp_set_cam);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(coord_w);
        manual_edit |= ImGui::InputFloat("Yaw##tr_yaw", &tp_yaw, 0.0f, 0.0f, "%.2f");
        ImGui::SameLine();
        ImGui::SetNextItemWidth(coord_w);
        manual_edit |= ImGui::InputFloat("Pitch##tr_pitch", &tp_pitch, 0.0f, 0.0f, "%.2f");
        ImGui::EndDisabled();
        if (manual_edit) {
            paste_buf[0] = '\0';
        }

        ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.34f, 0.44f, 0.92f));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.24f, 0.46f, 0.60f, 1.0f));
        if (ImGui::Button(
                BbSettings::MenuText("Teleport to Coordinates##tr_tp_go",
                                     "Телепортироваться по координатам##tr_tp_go"),
                ImVec2(-1.0f, 28.0f * base_scale))) {
            const std::uint32_t dst_packed = kMapOptions[std::size_t(map_opt_idx)].packed;
            if (BbCheats::QueueTeleportToPosition(tp_x, tp_y, tp_z, dst_packed, 0, tp_set_cam,
                                                  tp_yaw, tp_pitch, tp_set_cam && tp_set_rot,
                                                  tp_rot)) {
                PlayOverlaySfx(BbUiSfx::Sound::Confirm);
                char toast[224]{};
                if (dst_packed != 0u &&
                    (dst_packed & 0xFFFF0000u) != (status.current_packed_map & 0xFFFF0000u)) {
                    std::snprintf(
                        toast, sizeof(toast),
                        BbSettings::MenuText("Warping to %s -> (%.2f, %.2f, %.2f)...",
                                             "Переход в %s -> (%.2f, %.2f, %.2f)..."),
                        kMapOptions[std::size_t(map_opt_idx)].code, tp_x, tp_y, tp_z);
                } else if (tp_set_cam) {
                    std::snprintf(
                        toast, sizeof(toast),
                        BbSettings::MenuText(
                            "Teleported to (%.2f, %.2f, %.2f) Cam=(yaw=%.2f, pitch=%+.2f).",
                            "Телепорт в (%.2f, %.2f, %.2f) Cam=(yaw=%.2f, pitch=%+.2f)."),
                        tp_x, tp_y, tp_z, tp_yaw, tp_pitch);
                } else {
                    std::snprintf(toast, sizeof(toast),
                                  BbSettings::MenuText("Teleported to (%.2f, %.2f, %.2f).",
                                                       "Телепорт в (%.2f, %.2f, %.2f)."),
                                  tp_x, tp_y, tp_z);
                }
                ShowToast(toast, 2.5f);
                SetOpen(false);
            }
        }
        ImGui::PopStyleColor(2);
        ImGui::EndDisabled();
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // Headstone filter & Search
    static int selected_hs = -1; // -1 = All, 0..4 = Headstone
    static bool lit_only = false;
    static char search_buf[128] = {};

    const char* hs_all_lbl = BbSettings::MenuText("All Lamps (44)", "Все лампы (44)");
    const char* cur_hs_lbl =
        (selected_hs >= 0 && selected_hs < int(BbLampBonfire::kHeadstones.size()))
            ? BbSettings::MenuText(BbLampBonfire::kHeadstones[std::size_t(selected_hs)].name_en,
                                   BbLampBonfire::kHeadstones[std::size_t(selected_hs)].name_ru)
            : hs_all_lbl;
    ImGui::SetNextItemWidth(250.0f * base_scale);
    if (ImGui::BeginCombo("##tr_headstone", cur_hs_lbl)) {
        if (ImGui::Selectable(hs_all_lbl, selected_hs == -1)) {
            selected_hs = -1;
            PlayOverlaySfx(BbUiSfx::Sound::Select);
        }
        for (int h = 0; h < int(BbLampBonfire::kHeadstones.size()); ++h) {
            const auto& hs = BbLampBonfire::kHeadstones[std::size_t(h)];
            if (ImGui::Selectable(BbSettings::MenuText(hs.name_en, hs.name_ru), selected_hs == h)) {
                selected_hs = h;
                PlayOverlaySfx(BbUiSfx::Sound::Select);
            }
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::Checkbox(BbSettings::MenuText("Lit Only##tr_lit", "Только открытые##tr_lit"), &lit_only)) {
        PlayOverlaySfx(BbUiSfx::Sound::Select);
    }

    ImGui::SetNextItemWidth(-70.0f * base_scale);
    ImGui::InputTextWithHint("##tr_search",
                             BbSettings::MenuText("Search lamp or area (EN / RU)...",
                                                  "Поиск лампы или локации (EN / RU)..."),
                             search_buf, sizeof(search_buf));
    ImGui::SameLine();
    if (ImGui::Button(BbSettings::MenuText("Clear##tr_clr", "Сброс##tr_clr"), ImVec2(-1.0f, 0.0f))) {
        search_buf[0] = '\0';
    }

    ImGui::Spacing();
    const std::string folded_q = BbItemSpawner::FoldUtf8Lower(search_buf);

    ImGui::BeginDisabled(!can_warp);
    if (ImGui::BeginChild("##tr_lamp_scroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_Borders)) {
        int shown = 0;
        for (std::size_t i = 0; i < BbLampBonfire::kLamps.size(); ++i) {
            const auto& lmp = BbLampBonfire::kLamps[i];
            if (selected_hs >= 0 && int(lmp.headstone) != selected_hs) {
                continue;
            }
            const bool is_lit = (status.unlocked_lamp_mask & (1ull << i)) != 0ull;
            if (lit_only && !is_lit) {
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
            ++shown;
            ImGui::PushID(int(i));
            if (ImGui::Button(BbSettings::MenuText("Warp", "Перейти"), ImVec2(78.0f * base_scale, 0.0f))) {
                trigger_warp(lmp.bonfire_id, lmp.name_en, lmp.name_ru);
            }
            ImGui::SameLine();
            if (status.in_world) {
                ImGui::TextColored(
                    is_lit ? ImVec4(0.55f, 0.94f, 0.65f, 1.0f) : ImVec4(0.56f, 0.56f, 0.60f, 1.0f),
                    "%s", is_lit ? BbSettings::MenuText("[Lit]  ", "[Откр.]")
                                 : BbSettings::MenuText("[Unlit]", "[Закр.]"));
                ImGui::SameLine();
            }
            ImGui::TextUnformatted(BbSettings::MenuText(lmp.name_en, lmp.name_ru));
            if (selected_hs < 0) {
                const auto& hs = BbLampBonfire::kHeadstones[lmp.headstone];
                ImGui::SameLine();
                ImGui::TextDisabled("(%s)", BbSettings::MenuText(hs.short_en, hs.short_ru));
            }
            ImGui::PopID();
        }
        if (shown == 0) {
            ImGui::TextDisabled("%s", BbSettings::MenuText("No lamps match your filter.",
                                                           "По фильтру лампы не найдены."));
        }
    }
    ImGui::EndChild();
    ImGui::EndDisabled();
}

void DrawCheatsTab() {
    static long long last_poll_ns = 0;
    const long long now_ns = SteadyNowNs();
    if (now_ns - last_poll_ns > 120'000'000ll) {
        last_poll_ns = now_ns;
        BbCheats::RequestStatusRefresh();
    }

    const bool is_ru = (BbSettings::Get().menu_language == BbSettings::MenuLanguage::Russian);
    const auto status = BbCheats::GetStatus();

    if (status.online_blocked) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.32f, 0.10f, 0.10f, 0.75f));
        ImGui::BeginChild("cheats_online_warn", ImVec2(0, 46.0f * base_scale), true);
        ImGui::TextColored(ImVec4(1.0f, 0.58f, 0.58f, 1.0f), "%s",
                           BbSettings::MenuText(
                               "Cheats are locked and automatically reverted during Online Co-op.",
                               "Читы заблокированы и автоматически сброшены во время сетевого коопа."));
        ImGui::EndChild();
        ImGui::PopStyleColor();
        return;
    }

    if (!status.hooks_ready) {
        ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.45f, 1.0f), "%s",
                           BbSettings::MenuText(
                               "Cheats require Bloodborne v1.09 (eboot.bin mismatch).",
                               "Читы требуют Bloodborne v1.09 (несовпадение eboot.bin)."));
        return;
    }

    const bool can_use = status.in_world && !status.online_blocked;
    if (!status.in_world) {
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0.28f, 0.22f, 0.08f, 0.70f));
        ImGui::BeginChild("cheats_wait_world", ImVec2(0, 40.0f * base_scale), true);
        ImGui::TextColored(ImVec4(1.0f, 0.86f, 0.48f, 1.0f), "%s",
                           BbSettings::MenuText(
                               "Load into a character first — Cheats activate only in-game (Offline only).",
                               "Сначала загрузите персонажа — читы работают только в мире (только оффлайн)."));
        ImGui::EndChild();
        ImGui::PopStyleColor();
        ImGui::Spacing();
    } else {
        ImGui::TextDisabled("%s: %d / %d  |  %s: %d  |  %s: %d",
                            BbSettings::MenuText("HP", "ОЗ"), status.current_hp, status.max_hp,
                            BbSettings::MenuText("Insight", "Озарение"), status.current_insight,
                            BbSettings::MenuText("Echoes", "Отголоски"), status.current_echoes);
        ImGui::Spacing();
    }

    ImGui::BeginDisabled(!can_use);

    BbCheats::ToggleState t = status.toggles;
    bool changed = false;

    ImGui::TextColored(ImVec4(0.92f, 0.82f, 0.55f, 1.0f), "%s",
                       BbSettings::MenuText("Survivability", "Выживаемость"));
    changed |= ImGui::Checkbox(
        BbSettings::MenuText("God Mode (Never Die — HP stops at 1)",
                             "Бессмертие (God Mode — ОЗ не падает ниже 1)"),
        &t.god_mode);
    changed |= ImGui::Checkbox(
        BbSettings::MenuText("Invincible (No Damage taken)",
                             "Неуязвимость (0 входящего урона)"),
        &t.no_damage);
    changed |= ImGui::Checkbox(
        BbSettings::MenuText("Untouchable (No Hit / No Stagger)",
                             "Неосязаемость (удары не проходят и не сбивают)"),
        &t.no_hit);

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::TextColored(ImVec4(0.92f, 0.82f, 0.55f, 1.0f), "%s",
                       BbSettings::MenuText("Combat & Resources", "Бой и ресурсы"));
    changed |= ImGui::Checkbox(
        BbSettings::MenuText("One-Shot Kill (Player hits kill instantly)",
                             "Ваншот (любой удар игрока убивает врага)"),
        &t.one_shot_kill);
    changed |= ImGui::Checkbox(
        BbSettings::MenuText("Infinite Stamina",
                             "Бесконечная выносливость"),
        &t.inf_stamina);
    changed |= ImGui::Checkbox(
        BbSettings::MenuText("Infinite Bullets & Consumables (Vials, Tools, Paper)",
                             "Бесконечные пули и расходники (фляги, инструменты, бумага)"),
        &t.inf_consumables);
    changed |= ImGui::Checkbox(
        BbSettings::MenuText("Freeze Blood Echoes (never decrease on spend/death)",
                             "Заморозка отголосков крови (не тратятся и не теряются)"),
        &t.freeze_echoes);

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    ImGui::TextColored(ImVec4(0.92f, 0.82f, 0.55f, 1.0f), "%s",
                       BbSettings::MenuText("Stealth & World AI", "Скрытность и ИИ врагов"));
    changed |= ImGui::Checkbox(
        BbSettings::MenuText("Stealth (Invisible & Silent to enemies)",
                             "Невидимость и бесшумность (враги не видят и не слышат)"),
        &t.stealth);
    changed |= ImGui::Checkbox(
        BbSettings::MenuText("Freeze Enemy AI",
                             "Заморозить ИИ врагов"),
        &t.freeze_ai);
    changed |= ImGui::Checkbox(
        BbSettings::MenuText("Disable Enemy Attacks",
                             "Отключить атаки врагов"),
        &t.no_enemy_attack);
    changed |= ImGui::Checkbox(
        BbSettings::MenuText("Unlock All Lamps / Portals (Hunter's Dream, incl. DLC)",
                             "Открыть все лампы / порталы (Сон Охотника, вкл. DLC)"),
        &t.unlock_all_lamps);

    // 3-item Flight & Noclip row: Fly ON/OFF | No Map Hit ON/OFF | Fly Hotkey
    ImGui::Spacing();
    {
        bool cap_cleared = false;
        BbCheats::PollFlyHotkeyCapture(cap_cleared);
        changed |= ImGui::Checkbox(
            BbSettings::MenuText("Fly##cl_fly", "Полёт##cl_fly"), &t.fly);
        ImGui::SameLine();
        changed |= ImGui::Checkbox(
            BbSettings::MenuText("No Map Hit (Fly)##cl_nomaphit", "Сквозь стены (полёт)##cl_nomaphit"),
            &t.no_map_hit);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
            ImGui::BeginTooltip();
            ImGui::TextUnformatted(BbSettings::MenuText(
                "Pass through walls & floors ONLY while Flight is ON.\n"
                "Automatically restores solid floor/wall collision the instant Flight turns OFF.",
                "Прохождение сквозь стены и пол работает ТОЛЬКО во время полёта.\n"
                "При выключении полёта коллизия сразу восстанавливается."));
            ImGui::EndTooltip();
        }
        ImGui::EndDisabled(); // Allow configuring/disabling Fly Hotkey even before entering world
        ImGui::SameLine();
        const bool capturing = BbCheats::IsCapturingFlyHotkey();
        const std::string hk = BbSettings::GetFlyHotkey();
        char hk_lbl[64];
        if (capturing) {
            std::snprintf(hk_lbl, sizeof(hk_lbl), "%s##cl_fly_hk",
                          BbSettings::MenuText("Press key...", "Нажмите..."));
        } else if (hk.empty()) {
            std::snprintf(hk_lbl, sizeof(hk_lbl), "%s##cl_fly_hk",
                          BbSettings::MenuText("Fly Key: Off", "Хоткей: Выкл"));
        } else {
            std::snprintf(hk_lbl, sizeof(hk_lbl), "%s: %s##cl_fly_hk",
                          BbSettings::MenuText("Fly Key", "Хоткей"), hk.c_str());
        }
        if (CompactButton(hk_lbl)) {
            if (capturing) {
                BbCheats::SetCapturingFlyHotkey(false);
            } else {
                BbCheats::BeginFlyHotkeyCapture();
            }
        }
        if (ImGui::IsItemHovered()) {
            if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                BbCheats::SetCapturingFlyHotkey(false);
                BbSettings::SetFlyHotkey("");
                BbSettings::Save();
            }
            ImGui::BeginTooltip();
            ImGui::TextUnformatted(BbSettings::MenuText(
                "WASD: Fly along camera | Shift: Fast | Alt/Walk: Slow | Space/Ctrl: Up/Down\n"
                "LMB: Bind Fly toggle hotkey | RMB or Esc/Delete: Disable hotkey",
                "WASD: Полёт по камере | Shift: Быстро | Alt/Шаг: Медленно | Space/Ctrl: Вверх/Вниз\n"
                "ЛКМ: Назначить хоткей полёта | ПКМ или Esc/Delete: Отключить хоткей"));
            ImGui::EndTooltip();
        }
        ImGui::BeginDisabled(!can_use);
    }

    if (changed) {
        BbCheats::SetToggles(t);
        PlayOverlaySfx(BbUiSfx::Sound::Select);
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // Insight Editor (0..99).
    static int insight_input = 0;
    static bool insight_synced = false;
    if (status.in_world && !insight_synced) {
        insight_input = std::clamp(status.current_insight, 0, 99);
        insight_synced = true;
    } else if (!status.in_world) {
        insight_synced = false;
    }

    ImGui::TextColored(ImVec4(0.92f, 0.82f, 0.55f, 1.0f), "%s",
                       BbSettings::MenuText("Insight Editor (0 - 99)", "Озарение (0 - 99)"));
    ImGui::SetNextItemWidth(200.0f * base_scale);
    ImGui::SliderInt("##cheat_insight", &insight_input, 0, 99);
    ImGui::SameLine();
    if (ImGui::Button(BbSettings::MenuText("Apply##set_ins", "Задать##set_ins"))) {
        if (BbCheats::QueueSetInsight(insight_input)) {
            PlayOverlaySfx(BbUiSfx::Sound::Confirm);
        }
    }
    ImGui::SameLine();
    for (int preset : {0, 15, 40, 99}) {
        char plbl[24];
        std::snprintf(plbl, sizeof(plbl), "%d##ins_%d", preset, preset);
        if (ImGui::SmallButton(plbl)) {
            insight_input = preset;
            if (BbCheats::QueueSetInsight(preset)) {
                PlayOverlaySfx(BbUiSfx::Sound::Confirm);
            }
        }
        if (preset != 99) {
            ImGui::SameLine();
        }
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::Spacing();

    // Quick Actions.
    ImGui::TextColored(ImVec4(0.92f, 0.82f, 0.55f, 1.0f), "%s",
                       BbSettings::MenuText("Instant Actions", "Мгновенные действия"));
    if (ImGui::Button(BbSettings::MenuText("Full Heal & Cure Status##cheat_heal",
                                           "Полное лечение и снятие статусов##cheat_heal"))) {
        if (BbCheats::QueueFullRecover()) {
            PlayOverlaySfx(BbUiSfx::Sound::Confirm);
            ShowToast(BbSettings::MenuText("Fully healed!", "Полностью восстановлено!"), 2.0f);
        }
    }
    ImGui::SameLine();
    if (ImGui::Button(BbSettings::MenuText("Kill Nearby Enemies (35m)##cheat_kill",
                                           "Убить врагов рядом (35м)##cheat_kill"))) {
        if (BbCheats::QueueKillNearbyEnemies(35.0f)) {
            PlayOverlaySfx(BbUiSfx::Sound::Confirm);
        }
    }
    ImGui::TextDisabled("%s", BbSettings::MenuText(
                                  "Kill Nearby targets hostile enemies only — friendly NPCs are untouched.",
                                  "«Убить врагов рядом» бьёт только по враждебным мобам — мирные NPC в безопасности."));

    ImGui::Spacing();

    // Panic / Reset button.
    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.45f, 0.14f, 0.14f, 0.90f));
    ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.62f, 0.20f, 0.20f, 1.0f));
    if (ImGui::Button(BbSettings::MenuText("Disable All Cheats##cheat_reset",
                                           "Отключить все читы##cheat_reset"),
                      ImVec2(-1.0f, 30.0f * base_scale))) {
        BbCheats::DisableAll();
        PlayOverlaySfx(BbUiSfx::Sound::Select);
        ShowToast(BbSettings::MenuText("All cheats disabled.", "Все читы отключены."), 2.0f);
    }
    ImGui::PopStyleColor(2);

    ImGui::EndDisabled(); // !can_use

    const std::string& last_msg = is_ru ? status.last_message_ru : status.last_message_en;
    if (!last_msg.empty()) {
        ImGui::Spacing();
        ImGui::TextColored(
            status.last_error ? ImVec4(1.0f, 0.52f, 0.52f, 1.0f) : ImVec4(0.62f, 0.96f, 0.72f, 1.0f),
            "%s", last_msg.c_str());
    }
}


} // namespace BbOverlay::Detail

// SPDX-License-Identifier: GPL-2.0-or-later
// Native Bloodborne Open Grimoire 5-tab Multiplayer Menu (bbport_grimoire_lobby.h).
#include "bbport_grimoire_lobby.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "../../bbcoop/vendor/bbcoop/lobby_rows.h"
#include "../bbport_game_menu.h"
#include "../bbport_menu_focus.h"
#include "../bbport_overlay.h"
#include "../bbport_settings.h"
#include "../bbport_ui_sfx.h"
#include "bbport_grimoire_art.h"
#include "imgui.h"
#include "imgui_internal.h"

extern "C" int runtime_pad_prompt_device(void);

namespace BbGrimoireLobby {
namespace {

using BbGrimoireArt::ColBright;
using BbGrimoireArt::ColCrimson;
using BbGrimoireArt::ColDim;
using BbGrimoireArt::ColGold;
using BbGrimoireArt::ColOnlineDot;
using BbGrimoireArt::ColPlain;
using BbGrimoireArt::ColReady;
using BbGrimoireArt::ColRgba;
using BbGrimoireArt::ColWarn;
using BbGrimoireArt::DrawButtonVisual;
using BbGrimoireArt::DrawDivider;
using BbGrimoireArt::DrawHunterSlotVisual;
using BbGrimoireArt::DrawMessengers;
using BbGrimoireArt::DrawNineSlice;
using BbGrimoireArt::DrawOpenGrimoireCanvas;
using BbGrimoireArt::DrawPiece;
using BbGrimoireArt::DrawRuledJournalBox;
using BbGrimoireArt::DrawTitleUnderline;
using BbGrimoireArt::FitText;
using BbGrimoireArt::GrimoireLayout;
using BbGrimoireArt::HunterSlotDesc;
using BbGrimoireArt::Piece;

enum class Tab : int {
    Lobby = 0,
    Friends,
    World,
    Duels,
    Rules,
    Count
};

const char* T(const char* en, const char* ru) {
    return BbSettings::MenuText(en, ru);
}

float FontRatio(float layout_scale) {
    const float main_scale = std::max(ImGui::GetStyle().FontScaleMain, 0.5f);
    return layout_scale / main_scale;
}

std::string ToLower(const char* s) {
    std::string out(s ? s : "");
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string TrimCopy(const char* s) {
    if (!s) return {};
    const char* b = s;
    while (*b && std::isspace(static_cast<unsigned char>(*b))) ++b;
    const char* e = b + std::strlen(b);
    while (e > b && std::isspace(static_cast<unsigned char>(*(e - 1)))) --e;
    return std::string(b, static_cast<size_t>(e - b));
}

// -----------------------------------------------------------------------------
// Team Rules helpers (parity with bbport_coop_hud.cpp TeamRules)
// -----------------------------------------------------------------------------
struct TeamRules {
    bool scale = true, rot = false, travel = false, vote = false;
    int tempo = 0;
    float hp = 3.0f, damage = 1.5f, poise = 3.0f;
    bool friendly_fire = false;
    bool operator==(const TeamRules&) const = default;
};

TeamRules LobbyRules(const bbcoop_lobby& lobby) {
    return TeamRules{
        .scale = lobby.rule_scale != 0,
        .rot = lobby.rule_rot != 0,
        .travel = lobby.rule_travel != 0,
        .vote = lobby.rule_travel != 0 && lobby.rule_vote != 0,
        .tempo = lobby.rule_tempo,
        .hp = lobby.rule_hp,
        .damage = lobby.rule_damage,
        .poise = lobby.rule_poise,
        .friendly_fire = lobby.rule_friendly_fire != 0,
    };
}

struct StrengthPreset {
    float hp, damage, poise;
    const char* en;
    const char* ru;
};

constexpr StrengthPreset kStrengths[] = {
    {1.0f, 1.0f, 1.0f, "Game's own", "Как в игре"},
    {2.0f, 1.25f, 2.0f, "Mild", "Умеренная"},
    {3.0f, 1.5f, 3.0f, "Standard", "Стандартная"},
    {4.0f, 2.0f, 4.0f, "Hard", "Высокая"},
    {6.0f, 2.5f, 6.0f, "Brutal", "Жестокая"},
};

int StrengthIndex(const TeamRules& r) {
    for (int i = 0; i < int(std::size(kStrengths)); ++i) {
        if (kStrengths[i].hp == r.hp && kStrengths[i].damage == r.damage && kStrengths[i].poise == r.poise) {
            return i;
        }
    }
    return -1;
}

std::string StrengthShortName(const TeamRules& r) {
    const int idx = StrengthIndex(r);
    return idx < 0 ? T("Custom", "Свои") : T(kStrengths[idx].en, kStrengths[idx].ru);
}

std::string StrengthText(const TeamRules& r, bool custom) {
    const int idx = custom ? -1 : StrengthIndex(r);
    char buf[160];
    std::snprintf(buf, sizeof(buf), "%s  (HP x%g, %s x%g, %s x%g)",
                  idx < 0 ? T("Custom", "Свои значения") : T(kStrengths[idx].en, kStrengths[idx].ru),
                  double(r.hp), T("dmg", "урон"), double(r.damage), T("poise", "стойк."), double(r.poise));
    return buf;
}

bool NextStrength(TeamRules& r, bool& custom) {
    const int idx = custom ? -1 : StrengthIndex(r);
    if (idx == int(std::size(kStrengths)) - 1) {
        custom = true;
        return false;
    }
    custom = false;
    const StrengthPreset& nxt = kStrengths[idx < 0 ? 0 : idx + 1];
    const bool changed = r.hp != nxt.hp || r.damage != nxt.damage || r.poise != nxt.poise;
    r.hp = nxt.hp;
    r.damage = nxt.damage;
    r.poise = nxt.poise;
    return changed;
}

constexpr float kCustomRates[] = {1.0f, 1.25f, 1.5f, 1.75f, 2.0f, 2.5f, 3.0f, 4.0f, 5.0f, 6.0f, 8.0f, 10.0f};

float NextCustomRate(float rate) {
    for (const float step : kCustomRates) {
        if (step > rate) return step;
    }
    return kCustomRates[0];
}

std::string EncodeRules(const TeamRules& r) {
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%d,%d,%d,%d,%d,%g,%g,%g%s",
                  r.rot ? 1 : 0, r.travel ? 1 : 0, (r.travel && r.vote) ? 1 : 0, r.scale ? 1 : 0,
                  r.tempo, double(r.hp), double(r.damage), double(r.poise), r.friendly_fire ? ",1" : "");
    return buf;
}

const char* DuelTeamName(int team) {
    switch (team) {
    case BBCOOP_DUEL_TEAM_YHARNAMITES: return T("The Yharnamites", "Ярнамцы");
    case BBCOOP_DUEL_TEAM_HUNTERS:     return T("The Hunters", "Охотники");
    case BBCOOP_DUEL_TEAM_GREAT_ONES:  return T("The Great Ones", "Великие");
    default:                           return T("Not in this duel", "Не участвует");
    }
}

ImU32 DuelTeamColor(int team, float alpha = 1.0f) {
    switch (team) {
    case BBCOOP_DUEL_TEAM_YHARNAMITES: return ImGui::GetColorU32(ImVec4(0.84f, 0.70f, 0.42f, alpha));
    case BBCOOP_DUEL_TEAM_HUNTERS:     return ImGui::GetColorU32(ImVec4(0.86f, 0.28f, 0.28f, alpha));
    case BBCOOP_DUEL_TEAM_GREAT_ONES:  return ImGui::GetColorU32(ImVec4(0.62f, 0.68f, 0.96f, alpha));
    default:                           return ColDim(0.75f * alpha);
    }
}

// -----------------------------------------------------------------------------
// Persistent UI state for the 5-tab Open Grimoire screen
// -----------------------------------------------------------------------------
struct State {
    Tab tab = Tab::Lobby;

    // Focus / navigation
    int focus_idx = 0;
    int items = 0;
    BbMenuFocus::Dir move = BbMenuFocus::Dir::None;
    bool activate = false;
    bool fresh = true;
    bool page_switched = false;
    bool mouse_active = true;
    bool was_in_team = false;
    std::string focus_id;
    std::string prev_focus_id;
    std::vector<std::string> ids;
    std::vector<BbMenuFocus::Item> rects;
    int pointed = -1;

    // Inline inputs (zero modal popups!)
    char online_filter[64] = {};
    char invite_name_buf[64] = {};
    char join_code_buf[32] = {};
    char server_ip_buf[96] = {};
    char friend_query[40] = {};
    bool invite_inline_open = false;
    bool focus_invite_next = false;
    bool focus_code_next = false;
    bool focus_server_next = false;
    bool any_typing = false;

    // Scroll positions
    int online_scroll = 0;
    int invite_scroll = 0;
    int friend_scroll = 0;
    int req_scroll = 0;
    int search_scroll = 0;
    int world_scroll = 0;

    // World picker state (rows 0..world_count-1 = existing worlds, row world_count = "+ Create a New World")
    int selected_world_row = 0;
    bool world_moved = false;
    std::string saved_last_world_id;
    bool explicit_new_world = false;
    bool auto_world_applied = false;
    double world_click_hold_until = 0.0;
    std::string forget_armed;
    double forget_armed_at = 0.0;
    std::string reset_armed;
    double reset_armed_at = 0.0;

    // Friends double-click confirm
    std::string removing_friend;
    double removing_friend_at = 0.0;

    // Duel setup state
    bool duel_teams = false;
    int duel_count = 0;
    bbcoop_duel_candidate duel_hunters[BBCOOP_DUEL_CANDIDATES]{};
    int duel_team[BBCOOP_DUEL_CANDIDATES]{};
    double duel_refreshed_at = -10.0;

    // Team rules optimistic echo
    int opt_join = -1, opt_invaders = -1, opt_deaths = -1;
    std::optional<TeamRules> opt_rules;
    double opt_pressed_at = 0.0;
    bool rules_custom = false;
    std::string hovered_rule_id = "set_join";

    // Quick match pulse & live auto-refresh
    double quick_pressed_at = -100.0;
    double last_auto_refresh_at = -10.0;
    double refresh_spin_at = -10.0;

    // Host/Server connection badge & live Join-by-IP state
    bool conn_loaded = false;
    bool is_host_mode = true;
    std::string local_lan_ip;
    std::string display_ip;
    std::string active_server_host;
    int last_sign_in_status = BBCOOP_SIGN_IN_OK;
    std::string last_sign_in_reason;
    std::string ini_path;

    // Title-Screen Character Picker & Direct Launch state (read live from GameDataMan RAM)
    std::vector<BbGameMenu::SaveSlotInfo> save_slots;
    int selected_slot = -1;
    bool char_picker_open = false;
    ImVec2 char_picker_anchor{};
    float char_picker_w = 0.0f;
    bool title_ready_armed = false;
    bool title_launch_fired = false;

    // Smooth Bloodborne slide+fade animation state (open, close, tab page-turn)
    float open_anim = 1.0f;    // 0 -> 1 over kOpenDuration
    float close_anim = 0.0f;   // 0 -> 1 over kCloseDuration while closing
    bool closing = false;
    bool render_only = false;  // true while drawing non-interactive closing animation
    float tab_anim = 1.0f;     // 0 -> 1 over kTabDuration on tab switch
    bool has_snapshot = false;
    bbcoop_lobby last_lobby{};
    bool last_in_world = false;
};

State g{};
std::atomic<bool> g_suppress_open_sfx{false};
std::atomic<bool> g_animating_out{false};
std::atomic<bool> g_has_snapshot_atomic{false};
std::atomic<bool> g_created_char_notify{false};
std::atomic<int> g_created_char_slot{-1};

constexpr float kOpenDuration = 0.21f;
constexpr float kCloseDuration = 0.155f;
constexpr float kTabDuration = 0.14f;

float EaseOutCubic(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    const float u = 1.0f - t;
    return 1.0f - u * u * u;
}

float EaseInOutQuad(float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    return t < 0.5f ? (2.0f * t * t) : (1.0f - (-2.0f * t + 2.0f) * (-2.0f * t + 2.0f) * 0.5f);
}

void RefreshSaveSlots() {
    int last_slot = -1;
    BbGameMenu::ReadSaveSlots(g.save_slots, last_slot);
    bool kept = false;
    if (g.selected_slot >= 0) {
        for (const auto& s : g.save_slots) {
            if (s.slot == g.selected_slot) {
                kept = true;
                break;
            }
        }
    }
    if (!kept) {
        g.selected_slot = last_slot;
    }
}

const BbGameMenu::SaveSlotInfo* SelectedSlotInfo() {
    for (const auto& s : g.save_slots) {
        if (s.slot == g.selected_slot) {
            return &s;
        }
    }
    return g.save_slots.empty() ? nullptr : &g.save_slots.front();
}

std::string FormatPlaytime(uint32_t sec) {
    const uint32_t h = sec / 3600u;
    const uint32_t m = (sec / 60u) % 60u;
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%u:%02u", h, m);
    return buf;
}

void SendTitleReady(const BbGameMenu::SaveSlotInfo& slot_info) {
    char payload[96];
    std::snprintf(payload, sizeof(payload), "%d|%s", slot_info.slot, slot_info.name.c_str());
    bbcoop_lobby_request(BBCOOP_TEAM_TITLE_READY, payload);
    g.title_ready_armed = true;
}

void TriggerTitleLaunch(const char* mode) {
    const BbGameMenu::SaveSlotInfo* slot_info = SelectedSlotInfo();
    if (!slot_info) {
        BbOverlay::ShowToast(T("Create a character via New Game first", "Сначала создайте персонажа в «Новой игре»"),
                             2.4f);
        return;
    }
    g.title_launch_fired = true;
    g.char_picker_open = false;
    char payload[128];
    std::snprintf(payload, sizeof(payload), "%d:%s|%s", slot_info->slot, mode, slot_info->name.c_str());
    bbcoop_lobby_request(BBCOOP_TEAM_TITLE_LAUNCH, payload);
    if (BbGameMenu::IsDirectTitleLaunchReady() && BbGameMenu::RequestDirectTitleLaunch(slot_info->slot)) {
        BbGrimoireLobby::RequestClose();
    } else {
        // Fallback if opened via F2 shortcut directly on Title Screen instead of Title -> Multiplayer.
        BbGameMenu::SetSelectedSaveSlot(slot_info->slot);
        BbGrimoireLobby::RequestClose();
        char msg[128];
        std::snprintf(msg, sizeof(msg), T("Selected %s — press Continue to enter", "Выбран %s — нажмите «Продолжить»"),
                      slot_info->name.c_str());
        BbOverlay::ShowToast(msg, 3.0f);
    }
}

std::string StripServerPort(const std::string& raw) {
    std::string s = TrimCopy(raw.c_str());
    if (s.rfind("http://", 0) == 0) s.erase(0, 7);
    else if (s.rfind("https://", 0) == 0) s.erase(0, 8);
    if (const size_t slash = s.find('/'); slash != std::string::npos) s.resize(slash);
    if (const size_t colon = s.rfind(':'); colon != std::string::npos) s.resize(colon);
    return s;
}

bool LooksLikeServerHost(const std::string& s) {
    if (s.size() < 7 || s.size() > 64) return false;
    int dots = 0;
    bool has_digit = false;
    for (char c : s) {
        if (c == '.') ++dots;
        else if (c >= '0' && c <= '9') has_digit = true;
        else if (c == ':' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-') continue;
        else return false;
    }
    return dots >= 2 && has_digit;
}

void SaveCoopServerToIni(bool host_mode, const std::string& server_ip) {
    if (g.ini_path.empty()) return;
    std::ifstream in(g.ini_path);
    std::vector<std::string> lines;
    bool wrote_mode = false;
    bool wrote_srv = false;
    if (in) {
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const size_t eq = line.find('=');
            if (eq != std::string::npos) {
                const std::string k = TrimCopy(line.substr(0, eq).c_str());
                if (k == "coop_mode") {
                    lines.push_back(std::string("coop_mode=") + (host_mode ? "host" : "join"));
                    wrote_mode = true;
                    continue;
                }
                if (k == "coop_server_ip" && !host_mode && !server_ip.empty()) {
                    lines.push_back("coop_server_ip=" + server_ip);
                    wrote_srv = true;
                    continue;
                }
            }
            lines.push_back(std::move(line));
        }
    }
    if (!wrote_mode) lines.push_back(std::string("coop_mode=") + (host_mode ? "host" : "join"));
    if (!wrote_srv && !host_mode && !server_ip.empty()) lines.push_back("coop_server_ip=" + server_ip);
    std::ofstream out(g.ini_path, std::ios::trunc);
    if (!out) return;
    for (const auto& l : lines) out << l << "\n";
}

void SaveLastWorldToIni(const std::string& world_id) {
    if (g.ini_path.empty()) return;
    std::ifstream in(g.ini_path);
    std::vector<std::string> lines;
    bool wrote = false;
    if (in) {
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const size_t eq = line.find('=');
            if (eq != std::string::npos) {
                const std::string k = TrimCopy(line.substr(0, eq).c_str());
                if (k == "coop_last_world") {
                    if (!world_id.empty()) {
                        lines.push_back("coop_last_world=" + world_id);
                    }
                    wrote = true;
                    continue;
                }
            }
            lines.push_back(std::move(line));
        }
    }
    if (!wrote && !world_id.empty()) {
        lines.push_back("coop_last_world=" + world_id);
    }
    std::ofstream out(g.ini_path, std::ios::trunc);
    if (!out) return;
    for (const auto& l : lines) out << l << "\n";
}

bool CanPickWorld(const bbcoop_lobby& lobby);

void SyncRememberedWorld(const bbcoop_lobby& lobby) {
    if (!lobby.signed_in) {
        g.auto_world_applied = false;
        return;
    }
    if (lobby.playing || !CanPickWorld(lobby)) return;
    const double now = ImGui::GetTime();
    // Never overwrite or clear explicit user clicks while their WORLD packet is still in flight!
    if (now < g.world_click_hold_until) {
        return;
    }
    if (lobby.world >= 0 && lobby.world < lobby.world_count) {
        g.auto_world_applied = true;
        const char* cur_id = lobby.worlds[lobby.world].id;
        if (cur_id[0] != '\0' && !g.explicit_new_world && g.saved_last_world_id != cur_id) {
            g.saved_last_world_id = cur_id;
            SaveLastWorldToIni(cur_id);
        }
        return;
    }
    // Auto-select ONCE per sign-in/server-connection when the server defaulted to "A New World"
    // ("") even though existing worlds exist. Never fight an explicit "+ Create a New World" click!
    if (lobby.world_count <= 0 || g.explicit_new_world || g.auto_world_applied) return;
    g.auto_world_applied = true;

    const char* pick_id = nullptr;
    if (!g.saved_last_world_id.empty()) {
        for (int i = 0; i < lobby.world_count; ++i) {
            if (!lobby.worlds[i].busy && g.saved_last_world_id == lobby.worlds[i].id) {
                pick_id = lobby.worlds[i].id;
                break;
            }
        }
    }
    if (!pick_id) {
        for (int i = 0; i < lobby.world_count; ++i) {
            if (!lobby.worlds[i].busy) {
                pick_id = lobby.worlds[i].id;
                break;
            }
        }
    }
    if (pick_id && pick_id[0] != '\0') {
        g.world_click_hold_until = now + 1.0;
        bbcoop_lobby_request(BBCOOP_TEAM_WORLD, pick_id);
    }
}

void RefreshLiveServerStatus() {
    char srv[96] = {};
    char reason[128] = {};
    g.last_sign_in_status = bbcoop_sign_in_problem(srv, sizeof(srv), reason, sizeof(reason));
    g.last_sign_in_reason = reason;
    const std::string host = StripServerPort(srv);
    if (!host.empty()) {
        g.active_server_host = host;
        g.is_host_mode = (host == "127.0.0.1" || host == "localhost");
        if (g.is_host_mode) {
            g.display_ip = !g.local_lan_ip.empty() ? g.local_lan_ip : "127.0.0.1";
        } else {
            g.display_ip = host;
        }
    }
}

void RequestLiveServerSwitch(const std::string& raw_target, bool persist_ini) {
    const std::string cleaned = TrimCopy(raw_target.c_str());
    const std::string host_only = StripServerPort(cleaned);
    const bool to_local = host_only.empty() || host_only == "127.0.0.1" || host_only == "localhost" ||
                          host_only == "local";
    const std::string target = to_local ? std::string("127.0.0.1") : cleaned;
    bbcoop_lobby_request(BBCOOP_TEAM_SWITCH_SERVER, target.c_str());
    g.is_host_mode = to_local;
    g.active_server_host = to_local ? "127.0.0.1" : host_only;
    g.display_ip = to_local ? (!g.local_lan_ip.empty() ? g.local_lan_ip : "127.0.0.1") : host_only;
    g.title_ready_armed = false;
    g.title_launch_fired = false;
    g.explicit_new_world = false;
    g.auto_world_applied = false;
    g.world_click_hold_until = 0.0;
    g.world_moved = false;
    if (persist_ini) {
        SaveCoopServerToIni(to_local, to_local ? std::string{} : host_only);
    }
    char msg[128];
    if (to_local) {
        std::snprintf(msg, sizeof(msg), "%s",
                      T("Switched to your local host server", "Переключено на ваш локальный сервер"));
    } else {
        std::snprintf(msg, sizeof(msg), T("Connecting to %s...", "Подключение к %s..."), host_only.c_str());
    }
    BbOverlay::ShowToast(msg, 2.2f);
}

void LoadConnectionBadge() {
    g.conn_loaded = true;
    g.is_host_mode = true;
    g.display_ip.clear();
    g.local_lan_ip.clear();
    g.ini_path.clear();

    const char* env_cfg = std::getenv("BB_CONFIG");
    const std::string paths[] = {
        env_cfg ? std::string(env_cfg) : std::string(),
        "bbport.ini",
        "../bbport.ini",
        "user/bbport.ini",
    };

    std::string coop_mode, host_ip, server_ip;
    for (const auto& p : paths) {
        if (p.empty()) continue;
        std::ifstream f(p);
        if (!f) continue;
        g.ini_path = p;
        std::string line;
        while (std::getline(f, line)) {
            const auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = TrimCopy(line.substr(0, eq).c_str());
            const std::string v = TrimCopy(line.substr(eq + 1).c_str());
            if (k == "coop_mode") coop_mode = v;
            else if (k == "coop_host_ip") host_ip = v;
            else if (k == "coop_server_ip") server_ip = v;
            else if (k == "coop_last_world") g.saved_last_world_id = v;
        }
        break;
    }

    g.local_lan_ip = !host_ip.empty() ? host_ip : "127.0.0.1";
    g.is_host_mode = (coop_mode != "join");
    if (!server_ip.empty() && server_ip != "127.0.0.1" && g.server_ip_buf[0] == '\0') {
        std::snprintf(g.server_ip_buf, sizeof(g.server_ip_buf), "%s", server_ip.c_str());
    }
    if (g.is_host_mode) {
        g.display_ip = g.local_lan_ip;
    } else {
        g.display_ip = !server_ip.empty() ? server_ip : "127.0.0.1";
    }
    RefreshLiveServerStatus();
}

void DealDuelTeams(bool shuffle) {
    std::vector<int> order(static_cast<size_t>(g.duel_count));
    for (int i = 0; i < g.duel_count; ++i) order[static_cast<size_t>(i)] = i;
    if (shuffle) {
        static std::mt19937 rng{std::random_device{}()};
        std::shuffle(order.begin(), order.end(), rng);
    }
    for (int k = 0; k < g.duel_count; ++k) {
        g.duel_team[order[static_cast<size_t>(k)]] =
            (k % 2 == 0) ? BBCOOP_DUEL_TEAM_YHARNAMITES : BBCOOP_DUEL_TEAM_HUNTERS;
    }
}

void RefreshDuelCandidates() {
    const int prev = g.duel_count;
    g.duel_count = bbcoop_duel_candidates(g.duel_hunters, BBCOOP_DUEL_CANDIDATES);
    g.duel_refreshed_at = ImGui::GetTime();
    if (g.duel_count != prev || prev == 0) {
        DealDuelTeams(false);
    }
}

const char* DuelTeamsProblem() {
    bool used[4]{};
    for (int i = 0; i < g.duel_count; ++i) {
        if (g.duel_hunters[i].self && g.duel_team[i] == 0) {
            return T("Put yourself on a team.", "Выберите себе команду.");
        }
        if (g.duel_team[i] >= 0 && g.duel_team[i] < 4) {
            used[g.duel_team[i]] = true;
        }
    }
    if (int(used[1]) + int(used[2]) + int(used[3]) < 2) {
        return T("Assign hunters to at least two teams.", "Распределите охотников хотя бы в две команды.");
    }
    return "";
}

bool CanPickWorld(const bbcoop_lobby& lobby) {
    return lobby.signed_in && (lobby.in_team ? (lobby.leader && !lobby.started) : true);
}

void SwitchTab(Tab target, const bbcoop_lobby& lobby) {
    if (g.tab == target) return;
    g.tab = target;
    g.tab_anim = 0.0f;
    g.page_switched = true;
    g.invite_inline_open = false;
    g.char_picker_open = false;
    g.activate = false;
    BbUiSfx::Play(BbUiSfx::Sound::TabSwitch);
    if (target == Tab::Friends) {
        std::snprintf(g.friend_query, sizeof(g.friend_query), "%s", lobby.search_query);
        g.removing_friend.clear();
    } else if (target == Tab::World) {
        g.world_moved = false;
        g.forget_armed.clear();
        g.reset_armed.clear();
    } else if (target == Tab::Duels) {
        RefreshDuelCandidates();
    } else if (target == Tab::Rules) {
        g.rules_custom = false;
    }
}

// -----------------------------------------------------------------------------
// Focus & Interactive Widget Helpers
// -----------------------------------------------------------------------------
bool Press(const char* id, ImVec2 at, ImVec2 size, bool enabled, bool& focused,
           BbUiSfx::Sound sfx = BbUiSfx::Sound::Select) {
    if (g.render_only) {
        focused = enabled && !g.focus_id.empty() && g.focus_id == id;
        return false;
    }
    const int idx = g.items++;
    g.ids.emplace_back(id);
    g.rects.push_back({at.x, at.y, at.x + size.x, at.y + size.y, enabled});
    ImGui::SetCursorScreenPos(at);
    ImGui::PushID(id);
    const bool clicked = ImGui::InvisibleButton("##grb", size) && enabled;
    const bool hovered = ImGui::IsItemHovered();
    ImGui::PopID();
    const bool mouse_hover = hovered && enabled && g.mouse_active;
    if (clicked || mouse_hover) {
        g.pointed = idx;
    }
    focused = mouse_hover || (g.focus_id.empty() ? g.focus_idx == idx : g.focus_id == id);
    const bool pressed = clicked || (enabled && focused && g.activate);
    if (pressed && sfx != BbUiSfx::Sound::Count) {
        BbUiSfx::Play(sfx);
    }
    return pressed;
}

bool GrimoireButton(ImDrawList* draw, const char* id, const char* label, Piece icon,
                    ImVec2 at, ImVec2 size, float scale, ImFont* font, float font_px,
                    bool enabled = true, bool primary = false,
                    BbUiSfx::Sound sfx = BbUiSfx::Sound::Select, bool crimson = false) {
    bool focused = false;
    const bool pressed = Press(id, at, size, enabled, focused, sfx);
    DrawButtonVisual(draw, at, ImVec2(at.x + size.x, at.y + size.y), label, icon, primary,
                     focused, enabled, scale, font, font_px, crimson);
    return pressed;
}

bool StyledInputBox(ImDrawList* draw, const char* id, const char* hint, char* buf, size_t buf_sz,
                    ImVec2 at, ImVec2 size, float scale, ImFont* font, float font_px,
                    bool* out_active = nullptr, bool force_focus = false) {
    const ImVec2 end(at.x + size.x, at.y + size.y);
    DrawNineSlice(draw, Piece::RowNormal, at, end, 12.0f, 9.0f * scale, 0.96f);

    if (g.render_only) {
        ImGui::PushFont(font, font_px * FontRatio(scale));
        const bool has_text = (buf && buf[0] != '\0');
        const char* shown = has_text ? buf : (hint ? hint : "");
        const std::string fit = FitText(shown, std::max(16.0f, size.x - 24.0f * scale));
        const ImVec2 ts = ImGui::CalcTextSize(fit.c_str());
        draw->AddText(ImVec2(at.x + 14.0f * scale, at.y + (size.y - ts.y) * 0.5f),
                      has_text ? ColPlain(0.96f) : ColDim(0.85f), fit.c_str());
        ImGui::PopFont();
        if (out_active) *out_active = false;
        return false;
    }

    ImGui::PushFont(font, font_px * FontRatio(scale));
    const float frame_h = ImGui::GetFrameHeight();
    ImGui::SetCursorScreenPos(ImVec2(at.x + 8.0f * scale, at.y + (size.y - frame_h) * 0.5f));
    ImGui::SetNextItemWidth(std::max(24.0f, size.x - 16.0f * scale));
    if (force_focus) {
        ImGui::SetKeyboardFocusHere();
    }
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBgActive, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.94f, 0.90f, 0.82f, 1.0f));
    ImGui::PushStyleColor(ImGuiCol_TextDisabled, ImVec4(0.56f, 0.54f, 0.50f, 0.85f));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(6.0f * scale, 4.0f * scale));
    const bool entered = ImGui::InputTextWithHint(id, hint, buf, buf_sz, ImGuiInputTextFlags_EnterReturnsTrue);
    const bool active = ImGui::IsItemActive();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(6);
    ImGui::PopFont();

    if (active) {
        g.any_typing = true;
        draw->AddRect(ImVec2(at.x + 1.0f, at.y + 1.0f), ImVec2(end.x - 1.0f, end.y - 1.0f),
                      ColGold(0.88f), 0.0f, 0, std::max(1.2f, 1.4f * scale));
    }
    if (out_active) *out_active = active;
    return entered;
}

void DrawWrappedText(ImDrawList* draw, ImVec2 pos, float max_w, ImU32 col, const char* text) {
    if (!text || text[0] == '\0' || max_w <= 20.0f) return;
    const float line_h = ImGui::GetTextLineHeightWithSpacing();
    std::string s(text);
    size_t i = 0;
    float y = pos.y;
    while (i < s.size()) {
        while (i < s.size() && s[i] == ' ') ++i;
        if (i >= s.size()) break;
        std::string line;
        while (i < s.size() && s[i] != '\n') {
            size_t end = s.find_first_of(" \n", i);
            if (end == std::string::npos) end = s.size();
            std::string word = s.substr(i, end - i);
            std::string cand = line.empty() ? word : (line + " " + word);
            if (!line.empty() && ImGui::CalcTextSize(cand.c_str()).x > max_w) {
                break;
            }
            line = std::move(cand);
            i = end;
            while (i < s.size() && s[i] == ' ') ++i;
        }
        if (i < s.size() && s[i] == '\n') ++i;
        draw->AddText(ImVec2(pos.x, y), col, line.c_str());
        y += line_h;
    }
}

void SettleFocus() {
    if (g.page_switched) {
        g.page_switched = false;
        g.prev_focus_id = g.focus_id;
        return;
    }
    if (g.items <= 0) return;
    int current = -1;
    for (int i = 0; i < g.items; ++i) {
        if (g.ids[static_cast<size_t>(i)] == g.focus_id) {
            current = i;
            break;
        }
    }
    if (current < 0) {
        current = std::clamp(g.focus_idx, 0, g.items - 1);
    }
    g.focus_idx = BbMenuFocus::Settle(g.rects, current, g.pointed, g.move);
    g.focus_id = g.ids[static_cast<size_t>(g.focus_idx)];
    if (!g.prev_focus_id.empty() && g.focus_id != g.prev_focus_id) {
        BbUiSfx::Play(BbUiSfx::Sound::Hover);
    }
    g.prev_focus_id = g.focus_id;
}

const char* MemberStateWord(const bbcoop_lobby_entry& e, bool in_team) {
    if (e.state == BBCOOP_LOBBY_PLAYING) return T("In the hunt", "На охоте");
    if (e.state == BBCOOP_LOBBY_OFFLINE) return T("Away", "Не в сети");
    if (in_team && e.ready) return T("Ready", "Готов");
    return T("Character selected", "Персонаж выбран");
}

std::string TeamStateSummary(const bbcoop_lobby& lobby, const bbcoop_lobby_entry& e) {
    if (e.in_my_team) return T("In your team", "В вашей команде");
    if (e.team_leader[0] == '\0' || e.state == BBCOOP_LOBBY_OFFLINE) {
        if (e.state == BBCOOP_LOBBY_PLAYING) return T("Solo · In Yharnam", "Один · В Ярнаме");
        if (e.state == BBCOOP_LOBBY_OFFLINE) return T("Away", "Не в сети");
        return T("Solo · Title / Lobby", "Один · В меню");
    }
    const int cap = lobby.team_size > 0 ? lobby.team_size : BBCOOP_LOBBY_TEAM;
    char buf[128];
    if (e.team_started && e.state == BBCOOP_LOBBY_PLAYING) {
        std::snprintf(buf, sizeof(buf), T("Hunting · %s (%d/%d)", "Охота · %s (%d/%d)"),
                      e.team_leader, e.team_members, cap);
    } else if (e.team_open && e.team_members < cap) {
        std::snprintf(buf, sizeof(buf), T("Open Team (%d/%d) · %s", "Открыта (%d/%d) · %s"),
                      e.team_members, cap, e.team_leader);
    } else {
        std::snprintf(buf, sizeof(buf), T("%s's team (%d/%d)", "Команда %s (%d/%d)"),
                      e.team_leader, e.team_members, cap);
    }
    return buf;
}

// -----------------------------------------------------------------------------
// Unified Open Grimoire Header Bar (Title + 5 Tabs + Live Connection Pill)
// -----------------------------------------------------------------------------
void DrawHeader(ImDrawList* draw, const GrimoireLayout& l, const bbcoop_lobby& lobby, ImFont* font) {
    const float sc = l.scale;
    const float fr = FontRatio(sc);
    const float hy = l.header_y;

    // Left: Beckoning Bell in gold-rim square socket + Multiplayer title
    const float ic_box = l.S(58.0f);
    DrawPiece(draw, Piece::SlotSel, ImVec2(l.inner_x0, hy), ImVec2(l.inner_x0 + ic_box, hy + ic_box));
    DrawPiece(draw, Piece::IconBeckoning,
              ImVec2(l.inner_x0 + l.S(6.0f), hy + l.S(6.0f)),
              ImVec2(l.inner_x0 + ic_box - l.S(6.0f), hy + ic_box - l.S(6.0f)));

    const float title_x = l.inner_x0 + ic_box + l.S(14.0f);
    ImGui::PushFont(font, 35.0f * fr);
    draw->AddText(ImVec2(title_x, hy + l.S(2.0f)), ColGold(1.0f), T("Multiplayer", "Мультиплеер"));
    ImGui::PopFont();
    ImGui::PushFont(font, 13.0f * fr);
    draw->AddText(ImVec2(title_x + l.S(2.0f), hy + l.S(42.0f)), ColGold(0.76f),
                  T("THE HUNT TOGETHER", "СОВМЕСТНАЯ ОХОТА"));
    ImGui::PopFont();

    // Right: Live Connection Status Pill (positioned cleanly before top-right Hunter's Mark)
    RefreshLiveServerStatus();
    const float pill_w = l.S(284.0f);
    const float pill_h = l.S(42.0f);
    const float pill_x = l.inner_x1 - pill_w - l.S(8.0f);
    const float pill_y = hy + l.S(8.0f);
    {
        const ImVec2 p0(pill_x, pill_y), p1(pill_x + pill_w, pill_y + pill_h);
        bool pill_focused = false;
        const bool is_offline_err =
            !lobby.signed_in &&
            (g.last_sign_in_status == BBCOOP_SIGN_IN_NO_ANSWER ||
             g.last_sign_in_status == BBCOOP_SIGN_IN_REFUSED ||
             g.last_sign_in_status == BBCOOP_SIGN_IN_WRONG_LOGIN ||
             g.last_sign_in_status == BBCOOP_SIGN_IN_OTHER);
        const bool is_connecting = !lobby.signed_in && !is_offline_err;
        if (Press("conn_pill", p0, ImVec2(pill_w, pill_h), true, pill_focused, BbUiSfx::Sound::Select)) {
            if (lobby.signed_in && !g.display_ip.empty()) {
                SDL_SetClipboardText(g.display_ip.c_str());
                char msg[128];
                std::snprintf(msg, sizeof(msg), T("Server IP copied: %s", "IP сервера скопирован: %s"),
                              g.display_ip.c_str());
                BbOverlay::ShowToast(msg, 2.2f);
            } else {
                SwitchTab(Tab::Lobby, lobby);
                g.focus_server_next = true;
            }
        }
        DrawNineSlice(draw, pill_focused ? Piece::RowSelected : Piece::RowNormal, p0, p1, 12.0f,
                      l.S(10.0f), 0.90f);
        const float pulse = 0.60f + 0.40f * std::sin(float(ImGui::GetTime() * 5.0));
        const ImU32 dot_col = lobby.signed_in ? ColOnlineDot(1.0f)
                              : is_connecting ? ColGold(pulse)
                                              : ColCrimson(1.0f);
        draw->AddCircleFilled(ImVec2(p0.x + l.S(16.0f), p0.y + pill_h * 0.5f), l.S(5.0f), dot_col, 16);

        char pill_txt[96];
        if (is_offline_err) {
            const char* lbl = g.last_sign_in_status == BBCOOP_SIGN_IN_REFUSED
                                  ? T("Refused", "Отказ")
                                  : T("No answer", "Нет ответа");
            std::snprintf(pill_txt, sizeof(pill_txt), "%s · %s", lbl, g.display_ip.c_str());
        } else if (is_connecting) {
            std::snprintf(pill_txt, sizeof(pill_txt), "%s · %s...",
                          T("Connecting", "Подключение"), g.display_ip.c_str());
        } else if (g.is_host_mode) {
            std::snprintf(pill_txt, sizeof(pill_txt), "%s · %s [%s]",
                          T("Host", "Хост"), g.display_ip.c_str(), T("Copy", "Коп."));
        } else {
            std::snprintf(pill_txt, sizeof(pill_txt), "%s · %s [%s]",
                          T("Server", "Сервер"), g.display_ip.c_str(), T("Copy", "Коп."));
        }
        ImGui::PushFont(font, 14.0f * fr);
        const std::string fit = FitText(pill_txt, pill_w - l.S(34.0f));
        const ImVec2 ts = ImGui::CalcTextSize(fit.c_str());
        draw->AddText(ImVec2(p0.x + l.S(28.0f), p0.y + (pill_h - ts.y) * 0.5f),
                      pill_focused ? ColBright() : ColPlain(0.92f), fit.c_str());
        ImGui::PopFont();
    }

    // Center: 5 Navigation Tabs dynamically fitted between Title and Connection Pill
    const float tabs_x0 = l.inner_x0 + l.S(318.0f);
    const float tabs_x1 = pill_x - l.S(16.0f);
    const float tab_gap = l.S(8.0f);
    const float tab_w = std::max(l.S(112.0f), (tabs_x1 - tabs_x0 - 4.0f * tab_gap) / 5.0f);
    const float tab_h = l.S(44.0f);
    const float tab_y = hy + l.S(7.0f);

    const int cap = lobby.team_size > 0 ? lobby.team_size : BBCOOP_LOBBY_TEAM;
    char lobby_lbl[48], friends_lbl[48];
    if (lobby.in_team) {
        std::snprintf(lobby_lbl, sizeof(lobby_lbl), "%s (%d/%d)", T("Lobby", "Лобби"), lobby.member_count, cap);
    } else {
        std::snprintf(lobby_lbl, sizeof(lobby_lbl), "%s", T("Lobby", "Лобби"));
    }
    if (lobby.request_count > 0) {
        std::snprintf(friends_lbl, sizeof(friends_lbl), "%s (%d)", T("Friends", "Друзья"), lobby.request_count);
    } else {
        std::snprintf(friends_lbl, sizeof(friends_lbl), "%s", T("Friends", "Друзья"));
    }

    struct TabDef {
        Tab id;
        const char* key;
        const char* label;
        Piece icon;
        bool enabled;
        bool crimson;
    };
    const TabDef defs[5] = {
        {Tab::Lobby,   "tab_lobby",   lobby_lbl,                      Piece::IconBeckoning, true,                  false},
        {Tab::Friends, "tab_friends", friends_lbl,                    Piece::IconNotebook,  lobby.signed_in != 0,  false},
        {Tab::World,   "tab_world",   T("World", "Мир"),              Piece::IconLampLit,   lobby.signed_in != 0,  false},
        {Tab::Duels,   "tab_duels",   T("Duels & PvP", "Дуэли"),      Piece::IconSinister,  lobby.signed_in != 0,  true},
        {Tab::Rules,   "tab_rules",   T("Team Rules", "Правила"),     Piece::IconGear,      true,                  false},
    };

    for (int i = 0; i < 5; ++i) {
        const auto& td = defs[i];
        const bool active = (g.tab == td.id);
        const ImVec2 tp0(tabs_x0 + i * (tab_w + tab_gap), tab_y);
        if (GrimoireButton(draw, td.key, td.label, td.icon, tp0, ImVec2(tab_w, tab_h), sc, font, 17.0f,
                           td.enabled, active, BbUiSfx::Sound::Count, td.crimson && active)) {
            SwitchTab(td.id, lobby);
        }
    }

    // Loading Screen curled silver underline beneath header
    DrawTitleUnderline(draw, l.inner_x0, l.inner_x1 - l.S(6.0f), l.header_rule_y, sc, 0.94f);
}

bool DrawRefreshIconButton(ImDrawList* draw, const char* id, ImVec2 at, float sz, float sc) {
    bool focused = false;
    const bool clicked = Press(id, at, ImVec2(sz, sz), true, focused, BbUiSfx::Sound::Select);
    const ImVec2 p1(at.x + sz, at.y + sz);
    DrawNineSlice(draw, focused ? Piece::RowSelected : Piece::RowNormal, at, p1, 10.0f, 8.0f * sc,
                  focused ? 0.96f : 0.84f);
    const double elapsed = ImGui::GetTime() - g.refresh_spin_at;
    float spin = 0.0f;
    if (elapsed >= 0.0 && elapsed < 0.45) {
        spin = EaseOutCubic(float(elapsed / 0.45)) * 6.2831853f;
    }
    const ImVec2 c(at.x + sz * 0.5f, at.y + sz * 0.5f);
    const float r = sz * 0.27f;
    const float a0 = -1.25f + spin;
    const float a1 = a0 + 4.85f; // ~278 deg open circular arrow
    const ImU32 col = focused ? ColGold(1.0f) : ColPlain(0.86f);
    draw->PathClear();
    draw->PathArcTo(c, r, a0, a1, 18);
    draw->PathStroke(col, ImDrawFlags_None, std::max(1.5f, 2.0f * sc));
    // Crisp triangular arrowhead at the leading end of the arc (a1)
    const float tip_x = c.x + std::cos(a1) * r;
    const float tip_y = c.y + std::sin(a1) * r;
    const float tx = -std::sin(a1); // tangent along arc direction
    const float ty = std::cos(a1);
    const float rx = std::cos(a1);  // outward radial
    const float ry = std::sin(a1);
    const float ah = sz * 0.145f;
    const float aw = sz * 0.115f;
    const ImVec2 p_tip(tip_x + tx * ah * 0.85f, tip_y + ty * ah * 0.85f);
    const ImVec2 p_out(tip_x - tx * ah * 0.45f + rx * aw, tip_y - ty * ah * 0.45f + ry * aw);
    const ImVec2 p_in(tip_x - tx * ah * 0.45f - rx * aw, tip_y - ty * ah * 0.45f - ry * aw);
    draw->AddTriangleFilled(p_tip, p_out, p_in, col);
    return clicked;
}

// -----------------------------------------------------------------------------
// Tab 1: Lobby (Exact Open Grimoire v2 Layout)
// -----------------------------------------------------------------------------
void DrawTabLobby(ImDrawList* draw, const GrimoireLayout& l, const bbcoop_lobby& lobby, ImFont* font) {
    const float sc = l.scale;
    const float fr = FontRatio(sc);
    const float top = l.content_top;
    const int cap = std::clamp<int>(lobby.team_size > 0 ? lobby.team_size : int(BBCOOP_LOBBY_TEAM), 1, int(BBCOOP_LOBBY_TEAM));

    // ================= LEFT PAGE: ACTIVE HUNTING PARTY (5 SLOTS) =================
    const float lx0 = l.left_x0, lx1 = l.left_x1, lw = lx1 - lx0;
    ImGui::PushFont(font, 24.0f * fr);
    draw->AddText(ImVec2(lx0 + l.S(4.0f), top + l.S(2.0f)), ColGold(1.0f),
                  T("Active Hunting Party", "Активный отряд охоты"));
    ImGui::PopFont();
    DrawMessengers(draw, lobby.in_team ? std::max(1, lobby.member_count) : 1,
                   lx1 - l.S(4.0f), top - l.S(12.0f), l.S(46.0f), 0.96f);
    DrawTitleUnderline(draw, lx0, lx1, top + l.S(36.0f), sc, 0.72f);

    const float slot_y0 = top + l.S(58.0f);
    const float slot_gap = l.S(9.0f);
    const float code_area_top = l.footer_y - l.S(186.0f);
    const float avail_slots_h = std::max(l.S(260.0f), code_area_top - slot_y0 - l.S(12.0f));
    const float slot_h = std::min(l.S(84.0f), (avail_slots_h - (cap - 1) * slot_gap) / float(cap));

    for (int i = 0; i < cap; ++i) {
        const ImVec2 sp0(lx0, slot_y0 + i * (slot_h + slot_gap));
        const ImVec2 sp1(lx1, sp0.y + slot_h);
        const bool taken = lobby.in_team && i < lobby.member_count;
        HunterSlotDesc desc{};
        desc.occupied = taken;
        desc.empty_index = i + 1;

        if (taken) {
            const bbcoop_lobby_entry& m = lobby.members[i];
            const bool is_leader = (i == 0);
            const bool is_ready = (m.ready != 0 || m.state == BBCOOP_LOBBY_PLAYING);
            const bool is_offline = (m.state == BBCOOP_LOBBY_OFFLINE);
            const bool can_remove = lobby.leader && !is_leader;

            desc.is_leader = is_leader;
            desc.is_ready = is_ready;
            desc.is_selected = is_leader;
            desc.is_offline = is_offline;
            desc.role_icon = is_leader ? Piece::IconTopHat
                                       : (is_ready ? Piece::IconResonant : Piece::IconOldBell);
            desc.name = m.name;
            char sub[128];
            const char* role = is_leader ? T("Leader", "Лидер") : T("Cooperator", "Союзник");
            const bool is_me = (lobby.me[0] != '\0' && std::strcmp(m.id, lobby.me) == 0);
            if (is_me && lobby.menu && !lobby.playing) {
                const BbGameMenu::SaveSlotInfo* cur_char = SelectedSlotInfo();
                if (cur_char) {
                    if (is_ready) {
                        std::snprintf(sub, sizeof(sub), "%s · %s (%s · %s %u)", role,
                                      T("Ready", "Готов"), cur_char->name.c_str(), T("BL", "Ур."),
                                      cur_char->level);
                    } else {
                        std::snprintf(sub, sizeof(sub), "%s · %s: %s (%s %u)", role,
                                      T("Selected", "Выбран"), cur_char->name.c_str(), T("BL", "Ур."),
                                      cur_char->level);
                    }
                } else {
                    std::snprintf(sub, sizeof(sub), "%s · %s", role,
                                  T("No character", "Нет персонажа"));
                }
            } else {
                std::snprintf(sub, sizeof(sub), "%s · %s", role, MemberStateWord(m, true));
            }
            desc.subtitle = sub;
            desc.has_remove_slot = can_remove;

            DrawHunterSlotVisual(draw, sp0, sp1, desc, sc, font);

            if (can_remove) {
                const float rem_w = l.S(102.0f), rem_h = l.S(34.0f);
                const ImVec2 rp0(sp1.x - rem_w - l.S(14.0f), sp0.y + (slot_h - rem_h) * 0.5f);
                const std::string rid = std::string("remove_") + m.id;
                if (GrimoireButton(draw, rid.c_str(), T("Remove", "Убрать"), Piece::Count, rp0,
                                   ImVec2(rem_w, rem_h), sc, font, 15.0f, true, false,
                                   BbUiSfx::Sound::BellCancel, true)) {
                    bbcoop_lobby_request(BBCOOP_TEAM_REMOVE, m.id);
                }
            }
        } else {
            char etitle[64];
            std::snprintf(etitle, sizeof(etitle), T("Open Hunter Slot %d", "Свободный слот охотника %d"), i + 1);
            desc.empty_title = etitle;
            desc.empty_hint = lobby.in_team
                                  ? T("Invite a hunter on the right or share your team code",
                                      "Пригласите охотника справа или поделитесь кодом команды")
                                  : T("Create a team below or join by code on the right",
                                      "Создайте команду ниже или войдите по коду справа");
            bool slot_focused = false;
            const std::string sid = "empty_slot_" + std::to_string(i);
            const bool clicked = Press(sid.c_str(), sp0, ImVec2(lw, slot_h), lobby.signed_in != 0,
                                       slot_focused, BbUiSfx::Sound::Select);
            desc.is_selected = slot_focused;
            DrawHunterSlotVisual(draw, sp0, sp1, desc, sc, font);
            if (clicked) {
                if (!lobby.in_team) {
                    g.focus_code_next = true;
                } else {
                    g.invite_inline_open = true;
                    g.focus_invite_next = true;
                }
            }
        }
    }

    // Bottom of Left Page: Divider + Team Code + Active World / Rules Summary
    const float div_y = code_area_top;
    DrawDivider(draw, lx0 + l.S(10.0f), lx1 - l.S(10.0f), div_y, l.S(20.0f), 0.78f);

    const float code_lbl_y = div_y + l.S(22.0f);
    const float code_row_y = div_y + l.S(42.0f);
    const float code_h = l.S(42.0f);

    const double now_t = ImGui::GetTime();
    const int cur_join = (g.opt_join >= 0 && now_t - g.opt_pressed_at <= 2.0) ? g.opt_join : lobby.join;
    const char* access_short = cur_join == BBCOOP_JOIN_OPEN      ? T("Access: Open", "Доступ: Открыта")
                               : cur_join == BBCOOP_JOIN_FRIENDS ? T("Access: Friends", "Доступ: Друзья")
                               : cur_join == BBCOOP_JOIN_ASK     ? T("Access: Request", "Доступ: Запрос")
                                                                 : T("Access: Invite", "Доступ: Инвайт");

    if (lobby.in_team && lobby.leader && lobby.code[0] != '\0') {
        ImGui::PushFont(font, 13.5f * fr);
        draw->AddText(ImVec2(lx0 + l.S(4.0f), code_lbl_y), ColGold(0.88f),
                      T("TEAM CODE & ROOM ACCESS", "КОД КОМАНДЫ И ДОСТУП К КОМНАТЕ"));
        ImGui::PopFont();

        const float gap_c = l.S(10.0f);
        const float code_w = l.S(212.0f);
        const float new_w = l.S(120.0f);
        const float acc_w = std::max(l.S(150.0f), lw - code_w - new_w - 2.0f * gap_c);

        // Space out characters visually for crystal-clear readability
        std::string pretty;
        for (size_t k = 0; lobby.code[k] != '\0'; ++k) {
            if (k > 0) pretty.push_back(' ');
            pretty.push_back(lobby.code[k]);
        }

        const auto copy_code = [&]() {
            SDL_SetClipboardText(lobby.code);
            char msg[96];
            std::snprintf(msg, sizeof(msg), T("Team code copied: %s", "Код команды скопирован: %s"), lobby.code);
            BbOverlay::ShowToast(msg, 2.2f);
        };

        if (GrimoireButton(draw, "code_pill", pretty.c_str(), Piece::Count, ImVec2(lx0, code_row_y),
                           ImVec2(code_w, code_h), sc, font, 19.5f, true, true, BbUiSfx::Sound::Select)) {
            copy_code();
        }
        if (GrimoireButton(draw, "code_new", T("New Code", "Новый код"), Piece::Count,
                           ImVec2(lx0 + code_w + gap_c, code_row_y), ImVec2(new_w, code_h),
                           sc, font, 16.0f)) {
            bbcoop_lobby_request(BBCOOP_TEAM_NEW_CODE, "");
        }
        if (GrimoireButton(draw, "lobby_access", access_short, Piece::Count,
                           ImVec2(lx0 + code_w + new_w + 2.0f * gap_c, code_row_y), ImVec2(acc_w, code_h),
                           sc, font, 16.0f, true, cur_join == BBCOOP_JOIN_OPEN || cur_join == BBCOOP_JOIN_FRIENDS,
                           BbUiSfx::Sound::Select)) {
            g.opt_join = cur_join == BBCOOP_JOIN_OPEN      ? BBCOOP_JOIN_FRIENDS
                         : cur_join == BBCOOP_JOIN_FRIENDS ? BBCOOP_JOIN_ASK
                         : cur_join == BBCOOP_JOIN_ASK     ? BBCOOP_JOIN_INVITE_ONLY
                                                           : BBCOOP_JOIN_OPEN;
            g.opt_pressed_at = now_t;
            const char* code = g.opt_join == BBCOOP_JOIN_FRIENDS ? "3"
                               : g.opt_join == BBCOOP_JOIN_OPEN  ? "2"
                               : g.opt_join == BBCOOP_JOIN_ASK   ? "1"
                                                                 : "0";
            bbcoop_lobby_request(BBCOOP_TEAM_OPEN, code);
        }
    } else if (lobby.in_team) {
        ImGui::PushFont(font, 13.5f * fr);
        draw->AddText(ImVec2(lx0 + l.S(4.0f), code_lbl_y), ColGold(0.85f), T("PARTY STATUS", "СТАТУС ОТРЯДА"));
        ImGui::PopFont();
        char party_line[160];
        std::snprintf(party_line, sizeof(party_line),
                      lobby.started ? T("%s's Hunt · In Progress (%d/%d)", "Охота %s · Идёт (%d/%d)")
                                    : T("%s's Hunting Party · %d of %d Hunters", "Отряд %s · %d из %d охотников"),
                      lobby.members[0].name, lobby.member_count, cap);
        ImGui::PushFont(font, 19.0f * fr);
        draw->AddText(ImVec2(lx0 + l.S(4.0f), code_row_y + l.S(8.0f)),
                      lobby.started ? ColReady(0.98f) : ColBright(0.95f),
                      FitText(party_line, lw - l.S(8.0f)).c_str());
        ImGui::PopFont();
    } else {
        ImGui::PushFont(font, 13.5f * fr);
        draw->AddText(ImVec2(lx0 + l.S(4.0f), code_lbl_y), ColGold(0.85f),
                      T("GETTING STARTED", "НАЧАЛО ОХОТЫ"));
        ImGui::PopFont();
        ImGui::PushFont(font, 17.0f * fr);
        draw->AddText(ImVec2(lx0 + l.S(4.0f), code_row_y + l.S(10.0f)), ColDim(0.92f),
                      FitText(T("Create a team below, or join a friend's active room on the right.",
                                "Создайте команду ниже или войдите в комнату друга справа."),
                              lw - l.S(8.0f))
                          .c_str());
        ImGui::PopFont();
    }

    // Row 2 below Team Code: on Title Screen -> Native Character Picker + World Summary!
    // In-game -> compact 2-line World & Rules summary.
    const bbcoop_lobby_world* chosen_w =
        (lobby.world >= 0 && lobby.world < lobby.world_count) ? &lobby.worlds[lobby.world] : nullptr;
    const char* world_name = (chosen_w && chosen_w->name[0]) ? chosen_w->name : T("New World", "Новый мир");
    const float sum_y = code_row_y + code_h + l.S(12.0f);

    if (lobby.menu && !lobby.playing) {
        const BbGameMenu::SaveSlotInfo* cur_char = SelectedSlotInfo();
        const bool can_create_char = BbGameMenu::CanCreateTitleCharacter();
        const bool can_open_picker = !g.save_slots.empty() || can_create_char;
        const float pick_h = l.S(42.0f);
        const float pick_w = std::min(l.S(366.0f), lw * 0.62f);
        char char_btn[128];
        if (cur_char) {
            std::snprintf(char_btn, sizeof(char_btn), "%s: %s · BL %u  %s",
                          T("Hunter", "Охотник"), cur_char->name.c_str(), cur_char->level,
                          g.char_picker_open ? "▲" : "▼");
        } else if (can_create_char) {
            std::snprintf(char_btn, sizeof(char_btn), "%s  %s",
                          T("+ Create New Character", "+ Создать охотника"),
                          g.char_picker_open ? "▲" : "▼");
        } else {
            std::snprintf(char_btn, sizeof(char_btn), "%s",
                          T("No Saved Hunters (New Game)", "Нет персонажей (Новая игра)"));
        }
        g.char_picker_anchor = ImVec2(lx0, sum_y);
        g.char_picker_w = pick_w;
        if (GrimoireButton(draw, "char_picker_btn", char_btn, Piece::IconHuntersMark,
                           ImVec2(lx0, sum_y), ImVec2(pick_w, pick_h), sc, font, 16.5f,
                           can_open_picker, g.char_picker_open, BbUiSfx::Sound::Select)) {
            if (can_open_picker) {
                g.char_picker_open = !g.char_picker_open;
                if (g.char_picker_open) {
                    g.focus_id = (g.selected_slot >= 0) ? ("char_slot_" + std::to_string(g.selected_slot))
                                                        : "char_create_new";
                }
            }
        }
        // Compact World + Rules note cleanly to the right of the Character Picker
        const float wx = lx0 + pick_w + l.S(14.0f);
        const float ww = std::max(l.S(80.0f), lx1 - wx - l.S(4.0f));
        const TeamRules r = LobbyRules(lobby);
        char wline[128], rline[128];
        std::snprintf(wline, sizeof(wline), "%s: %s", T("World", "Мир"), world_name);
        std::snprintf(rline, sizeof(rline), "%s (%s) · %s",
                      r.scale ? T("Auto", "Авто") : T("Fixed", "Фикс."),
                      StrengthShortName(r).c_str(),
                      (lobby.in_team && lobby.death_mode == BBCOOP_DEATH_SPECTATE) ? T("Spectate", "Наблюд.")
                                                                                   : T("Revive", "Подъём"));
        ImGui::PushFont(font, 15.0f * fr);
        draw->AddText(ImVec2(wx, sum_y + l.S(2.0f)), ColPlain(0.90f), FitText(wline, ww).c_str());
        draw->AddText(ImVec2(wx, sum_y + l.S(22.0f)), ColDim(0.88f), FitText(rline, ww).c_str());
        ImGui::PopFont();
    } else {
        const char* join_mode = !lobby.in_team                     ? T("Open (Friends & LAN)", "Открыта (Друзья и LAN)")
                                : cur_join == BBCOOP_JOIN_OPEN     ? T("Open (Friends & LAN)", "Открыта (Друзья и LAN)")
                                : cur_join == BBCOOP_JOIN_FRIENDS  ? T("Friends Only", "Только друзья")
                                : cur_join == BBCOOP_JOIN_ASK      ? T("On Request", "По запросу")
                                                                   : T("Invite Only", "По приглашению");
        const TeamRules r = LobbyRules(lobby);
        char sum1[160], sum2[160];
        std::snprintf(sum1, sizeof(sum1), "%s: %s   ·   %s: %s",
                      T("World", "Мир"), world_name, T("Access", "Доступ"), join_mode);
        std::snprintf(sum2, sizeof(sum2), "%s: %s (%s)   ·   %s: %s   ·   %s: %s",
                      T("Difficulty", "Сложность"),
                      r.scale ? T("Auto", "Авто") : T("Fixed", "Фикс."),
                      StrengthShortName(r).c_str(),
                      T("Invasions", "Вторжения"),
                      (lobby.in_team && lobby.allow_invaders) ? T("On", "Вкл.") : T("Off", "Выкл."),
                      T("Death", "Смерть"),
                      (lobby.in_team && lobby.death_mode == BBCOOP_DEATH_SPECTATE) ? T("Spectate", "Наблюд.")
                                                                                   : T("Revive", "Подъём"));
        ImGui::PushFont(font, 15.5f * fr);
        draw->AddText(ImVec2(lx0 + l.S(4.0f), sum_y), ColPlain(0.86f), FitText(sum1, lw - l.S(8.0f)).c_str());
        draw->AddText(ImVec2(lx0 + l.S(4.0f), sum_y + l.S(24.0f)), ColDim(0.90f), FitText(sum2, lw - l.S(8.0f)).c_str());
        ImGui::PopFont();
    }

    // ================= RIGHT PAGE: HUNTERS ONLINE + INVITATIONS + INLINE CODE =================
    const float rx0 = l.right_x0, rx1 = l.right_x1, rw = rx1 - rx0;
    const float ref_sz = l.S(32.0f);
    ImGui::PushFont(font, 24.0f * fr);
    draw->AddText(ImVec2(rx0 + l.S(4.0f), top + l.S(2.0f)), ColGold(1.0f),
                  T("Hunters Online & Open Teams", "Охотники в сети и открытые команды"));
    ImGui::PopFont();
    if (DrawRefreshIconButton(draw, "lobby_refresh_btn", ImVec2(rx1 - ref_sz, top - l.S(1.0f)),
                              ref_sz, sc)) {
        const double now_t = ImGui::GetTime();
        g.refresh_spin_at = now_t;
        g.last_auto_refresh_at = now_t;
        bbcoop_lobby_request(BBCOOP_TEAM_REFRESH, "1");
    }
    DrawTitleUnderline(draw, rx0, rx1, top + l.S(36.0f), sc, 0.72f);

    float ry = top + l.S(58.0f);

    // Sign-in diagnostic alert banner if server unreachable
    BbGameMenu::SignInWords sign_in{};
    const bool sign_in_failed = !lobby.signed_in && BbGameMenu::SignInNotice(sign_in, false);
    if (sign_in_failed) {
        const float err_h = l.S(64.0f);
        draw->AddRectFilled(ImVec2(rx0, ry), ImVec2(rx1, ry + err_h), ColRgba(42, 20, 14, 185));
        draw->AddRect(ImVec2(rx0, ry), ImVec2(rx1, ry + err_h), ColWarn(0.75f), 0.0f, 0, 1.0f);
        ImGui::PushFont(font, 15.5f * fr);
        draw->AddText(ImVec2(rx0 + l.S(12.0f), ry + l.S(8.0f)), ColWarn(1.0f),
                      FitText(sign_in.what.c_str(), rw - l.S(24.0f)).c_str());
        draw->AddText(ImVec2(rx0 + l.S(12.0f), ry + l.S(34.0f)), ColPlain(0.84f),
                      FitText(sign_in.check.c_str(), rw - l.S(24.0f)).c_str());
        ImGui::PopFont();
        ry += err_h + l.S(10.0f);
    }

    // Search bar + Invite by Name button
    const float bar_h = l.S(40.0f);
    const float inv_btn_w = l.S(212.0f);
    const float search_w = rw - inv_btn_w - l.S(12.0f);
    const bool search_entered =
        StyledInputBox(draw, "##gr_online_filter", T("Search hunters online...", "Поиск охотников в сети..."),
                       g.online_filter, sizeof(g.online_filter), ImVec2(rx0, ry), ImVec2(search_w, bar_h),
                       sc, font, 16.5f);

    const bool can_invite_more = lobby.in_team && lobby.member_count < cap;
    if (GrimoireButton(draw, "invite_by_name",
                       g.invite_inline_open ? T("Cancel Invite", "Отмена") : T("Invite by Name", "Пригласить по имени"),
                       Piece::Count, ImVec2(rx0 + search_w + l.S(12.0f), ry), ImVec2(inv_btn_w, bar_h),
                       sc, font, 16.5f, can_invite_more, g.invite_inline_open)) {
        const std::string pre = TrimCopy(g.online_filter);
        if (!g.invite_inline_open && !pre.empty()) {
            bbcoop_lobby_request(BBCOOP_TEAM_INVITE_NAME, pre.c_str());
            BbUiSfx::Play(BbUiSfx::Sound::BellFriend);
            char msg[128];
            std::snprintf(msg, sizeof(msg), T("Invitation sent to %s", "Приглашение отправлено: %s"), pre.c_str());
            BbOverlay::ShowToast(msg, 2.0f);
            g.online_filter[0] = '\0';
        } else {
            g.invite_inline_open = !g.invite_inline_open;
            if (g.invite_inline_open) g.focus_invite_next = true;
        }
    }
    ry += bar_h + l.S(10.0f);

    // Optional inline Invite-by-Name entry row (zero modal!)
    if (g.invite_inline_open && can_invite_more) {
        const float send_w = l.S(130.0f);
        const bool inv_enter = StyledInputBox(
            draw, "##gr_invite_name", T("Type exact hunter nickname...", "Введите точный ник охотника..."),
            g.invite_name_buf, sizeof(g.invite_name_buf), ImVec2(rx0, ry),
            ImVec2(rw - send_w - l.S(10.0f), bar_h), sc, font, 16.5f, nullptr, g.focus_invite_next);
        g.focus_invite_next = false;
        const std::string target = TrimCopy(g.invite_name_buf);
        if ((GrimoireButton(draw, "send_inv_name", T("Send", "Позвать"), Piece::IconResonant,
                            ImVec2(rx1 - send_w, ry), ImVec2(send_w, bar_h), sc, font, 16.5f,
                            !target.empty(), true, BbUiSfx::Sound::BellFriend) ||
             (inv_enter && !target.empty()))) {
            bbcoop_lobby_request(BBCOOP_TEAM_INVITE_NAME, target.c_str());
            if (inv_enter) BbUiSfx::Play(BbUiSfx::Sound::BellFriend);
            char msg[128];
            std::snprintf(msg, sizeof(msg), T("Invitation sent to %s", "Приглашение отправлено: %s"), target.c_str());
            BbOverlay::ShowToast(msg, 2.0f);
            g.invite_name_buf[0] = '\0';
            g.invite_inline_open = false;
        }
        ry += bar_h + l.S(10.0f);
    }

    // Build unified Right-Top list: optional Quick Match + filtered Online Hunters + Open Teams (when solo)
    const std::string wanted = ToLower(g.online_filter);
    struct OnlineRowItem {
        enum Kind { QuickMatch, Player, OpenTeam } kind;
        int index = 0;
    };
    std::vector<OnlineRowItem> items;
    const bool show_quick = lobby.quick_match && (!lobby.in_team || lobby.quick_waiting);
    if (show_quick && wanted.empty()) {
        items.push_back({OnlineRowItem::QuickMatch, 0});
    }
    // Show joinable Active Rooms / Open Hunts FIRST when solo so friends' rooms are 1 click away!
    // Deduplicate: leaders already represented by a joinable OpenTeam row are merged into that
    // single row (preserving their Friend badge) instead of appearing twice with a disabled Invite.
    std::vector<const char*> shown_open_leaders;
    if (!lobby.in_team) {
        for (int i = 0; i < lobby.open_count; ++i) {
            if (wanted.empty() || ToLower(lobby.open_teams[i].name).find(wanted) != std::string::npos) {
                items.push_back({OnlineRowItem::OpenTeam, i});
                shown_open_leaders.push_back(lobby.open_teams[i].name);
            }
        }
    }
    for (int i = 0; i < lobby.player_count; ++i) {
        const bbcoop_lobby_entry& p = lobby.players[i];
        bool dup_open_leader = false;
        if (!lobby.in_team) {
            for (const char* lname : shown_open_leaders) {
                if (lname && std::strcmp(p.name, lname) == 0) {
                    dup_open_leader = true;
                    break;
                }
            }
        }
        if (dup_open_leader) {
            continue;
        }
        if (wanted.empty() || ToLower(p.name).find(wanted) != std::string::npos) {
            items.push_back({OnlineRowItem::Player, i});
        }
    }
    if (search_entered && !wanted.empty() && items.empty() && lobby.signed_in) {
        SwitchTab(Tab::Friends, lobby);
        std::snprintf(g.friend_query, sizeof(g.friend_query), "%s", g.online_filter);
        bbcoop_lobby_request(BBCOOP_TEAM_SEARCH, g.friend_query);
        return;
    }

    // Ruled Grimoire Journal Box for Online Hunters & Open Teams
    const float inv_sec_y = code_area_top - l.S(172.0f);
    const float list_h = std::max(l.S(132.0f), inv_sec_y - ry - l.S(16.0f));
    const float row_h = l.S(50.0f);
    const int vis_rows = std::max(2, int(list_h / row_h));
    const float box_h = vis_rows * row_h;

    DrawRuledJournalBox(draw, ImVec2(rx0, ry), ImVec2(rx1, ry + box_h), row_h);

    const int max_scroll = std::max(0, int(items.size()) - vis_rows);
    if (const float wheel = ImGui::GetIO().MouseWheel; wheel != 0.0f && max_scroll > 0) {
        const ImVec2 mp = ImGui::GetIO().MousePos;
        if (mp.x >= rx0 && mp.x <= rx1 && mp.y >= ry && mp.y <= ry + box_h) {
            g.online_scroll += wheel > 0.0f ? -1 : 1;
        }
    }
    g.online_scroll = std::clamp(g.online_scroll, 0, max_scroll);

    if (items.empty()) {
        ImGui::PushFont(font, 17.0f * fr);
        std::string empty_msg;
        ImU32 empty_col = ColDim(0.90f);
        if (!lobby.signed_in) {
            if (g.last_sign_in_status == BBCOOP_SIGN_IN_NO_ANSWER) {
                char ebuf[192];
                std::snprintf(ebuf, sizeof(ebuf),
                              T("No answer from %s — enter a host IP below or click My Host.",
                                "Нет ответа от %s — введите IP хоста ниже или нажмите «Мой хост»."),
                              g.display_ip.c_str());
                empty_msg = ebuf;
                empty_col = ColWarn(0.95f);
            } else if (g.last_sign_in_status == BBCOOP_SIGN_IN_REFUSED && !g.last_sign_in_reason.empty()) {
                empty_msg = g.last_sign_in_reason;
                empty_col = ColCrimson(0.96f);
            } else if (g.last_sign_in_status == BBCOOP_SIGN_IN_WRONG_LOGIN) {
                empty_msg = T("Server refused sign-in — check nickname or switch server below.",
                              "Сервер отклонил вход — проверьте ник или смените сервер ниже.");
                empty_col = ColCrimson(0.96f);
            } else {
                char ebuf[160];
                std::snprintf(ebuf, sizeof(ebuf),
                              T("Connecting to co-op server %s...", "Подключение к кооп-серверу %s..."),
                              g.display_ip.c_str());
                empty_msg = ebuf;
                empty_col = ColGold(0.92f);
            }
        } else if (wanted.empty()) {
            empty_msg = T("No other hunters online right now", "Сейчас других охотников в сети нет");
        } else {
            empty_msg = T("No matches here — press Enter to search the whole server",
                          "Нет совпадений — нажмите Enter для поиска по серверу");
        }
        draw->AddText(ImVec2(rx0 + l.S(18.0f), ry + l.S(16.0f)), empty_col,
                      FitText(empty_msg.c_str(), rw - l.S(36.0f)).c_str());
        ImGui::PopFont();
    } else {
        for (int n = 0; n < vis_rows && (g.online_scroll + n) < int(items.size()); ++n) {
            const auto& item = items[static_cast<size_t>(g.online_scroll + n)];
            const float r_y = ry + n * row_h;
            const float cy = r_y + row_h * 0.5f;
            const float btn_h = l.S(34.0f);
            const float btn_y = r_y + (row_h - btn_h) * 0.5f;

            if (item.kind == OnlineRowItem::QuickMatch) {
                const bool searching = !lobby.in_team && ImGui::GetTime() - g.quick_pressed_at < 4.0;
                DrawPiece(draw, Piece::IconOldBell, ImVec2(rx0 + l.S(12.0f), r_y + l.S(8.0f)),
                          ImVec2(rx0 + l.S(46.0f), r_y + l.S(42.0f)));
                char qbuf[128];
                if (lobby.in_team) {
                    std::snprintf(qbuf, sizeof(qbuf), T("Quick Match · Waiting for hunters (%d/%d)",
                                                        "Быстрый подбор · Ждём охотников (%d/%d)"),
                                  lobby.member_count, cap);
                } else {
                    std::snprintf(qbuf, sizeof(qbuf), "%s",
                                  searching ? T("Searching for an open hunt...", "Ищем открытую охоту...")
                                            : T("Quick Match · Join an open hunt near your level",
                                                "Быстрый подбор · Вступить в открытую охоту"));
                }
                const float bw = l.S(146.0f);
                ImGui::PushFont(font, 17.5f * fr);
                const std::string qt = FitText(qbuf, rw - bw - l.S(72.0f));
                const ImVec2 ts = ImGui::CalcTextSize(qt.c_str());
                draw->AddText(ImVec2(rx0 + l.S(54.0f), cy - ts.y * 0.5f), ColGold(0.96f), qt.c_str());
                ImGui::PopFont();
                if (lobby.in_team) {
                    if (GrimoireButton(draw, "quick_cancel", T("Cancel", "Отмена"), Piece::Count,
                                       ImVec2(rx1 - bw - l.S(12.0f), btn_y), ImVec2(bw, btn_h), sc, font, 16.0f,
                                       true, false, BbUiSfx::Sound::BellCancel)) {
                        bbcoop_lobby_request(BBCOOP_TEAM_LEAVE, "");
                    }
                } else if (GrimoireButton(draw, "quick_go", T("Quick Match", "Подбор"), Piece::Count,
                                          ImVec2(rx1 - bw - l.S(12.0f), btn_y), ImVec2(bw, btn_h), sc, font, 16.0f,
                                          lobby.signed_in && !searching, true, BbUiSfx::Sound::BellFriend)) {
                    g.quick_pressed_at = ImGui::GetTime();
                    bbcoop_lobby_request(BBCOOP_TEAM_QUICK_MATCH, "");
                }
            } else if (item.kind == OnlineRowItem::Player) {
                const bbcoop_lobby_entry& p = lobby.players[item.index];
                const bool is_fr = (p.relation == BBCOOP_FRIEND_YES);
                const float inv_w = l.S(106.0f);
                const float add_w = is_fr ? 0.0f : l.S(92.0f);
                const float buttons_total = inv_w + (is_fr ? 0.0f : (add_w + l.S(8.0f)));
                const float st_x = rx0 + l.S(212.0f);
                const float st_max = std::max(l.S(80.0f), (rx1 - buttons_total - l.S(22.0f)) - st_x);

                ImGui::PushFont(font, 18.5f * fr);
                const std::string nm = FitText(p.name, l.S(184.0f));
                const ImVec2 nsz = ImGui::CalcTextSize(nm.c_str());
                draw->AddText(ImVec2(rx0 + l.S(16.0f), cy - nsz.y * 0.5f),
                              is_fr ? ColGold(1.0f) : ColPlain(0.95f), nm.c_str());
                ImGui::PopFont();

                std::string st = TeamStateSummary(lobby, p);
                if (is_fr) st = std::string(T("Friend · ", "Друг · ")) + st;
                ImGui::PushFont(font, 15.5f * fr);
                const std::string stf = FitText(st.c_str(), st_max);
                const ImVec2 ssz = ImGui::CalcTextSize(stf.c_str());
                draw->AddText(ImVec2(st_x, cy - ssz.y * 0.5f),
                              p.in_my_team ? ColGold(0.95f) : ColDim(0.94f), stf.c_str());
                ImGui::PopFont();

                if (!is_fr) {
                    const char* add_lbl = p.relation == BBCOOP_FRIEND_SENT     ? T("Asked", "Ждём")
                                          : p.relation == BBCOOP_FRIEND_RECEIVED ? T("Accept", "Принять")
                                                                                 : T("+ Friend", "+ Друг");
                    const bool can_add = (p.relation == BBCOOP_FRIEND_NONE || p.relation == BBCOOP_FRIEND_RECEIVED);
                    const std::string aid = std::string("befr_") + p.id;
                    if (GrimoireButton(draw, aid.c_str(), add_lbl, Piece::Count,
                                       ImVec2(rx1 - inv_w - add_w - l.S(20.0f), btn_y), ImVec2(add_w, btn_h),
                                       sc, font, 14.5f, can_add, p.relation == BBCOOP_FRIEND_RECEIVED)) {
                        bbcoop_lobby_request(BBCOOP_TEAM_FRIEND_ADD, p.id);
                    }
                }
                const std::string iid = std::string("inv_") + p.id;
                const bool may_inv = LobbyRows::MayInvite(can_invite_more, p.in_my_team != 0, p.team_leader);
                if (GrimoireButton(draw, iid.c_str(), T("Invite", "Позвать"), Piece::Count,
                                   ImVec2(rx1 - inv_w - l.S(12.0f), btn_y), ImVec2(inv_w, btn_h),
                                   sc, font, 15.5f, may_inv, false, BbUiSfx::Sound::BellFriend)) {
                    bbcoop_lobby_request(BBCOOP_TEAM_INVITE, p.id);
                }
            } else {
                const bbcoop_lobby_open& tm = lobby.open_teams[item.index];
                const float bw = l.S(138.0f);
                const float st_x = rx0 + l.S(212.0f);
                const float st_max = std::max(l.S(80.0f), (rx1 - bw - l.S(24.0f)) - st_x);

                // Warm lamp/bell emblem for active joinable room
                DrawPiece(draw, tm.started ? Piece::IconLampLit : Piece::IconBeckoning,
                          ImVec2(rx0 + l.S(10.0f), r_y + l.S(10.0f)),
                          ImVec2(rx0 + l.S(40.0f), r_y + l.S(40.0f)));

                ImGui::PushFont(font, 18.5f * fr);
                const std::string nm = FitText(tm.name, l.S(160.0f));
                const ImVec2 nsz = ImGui::CalcTextSize(nm.c_str());
                draw->AddText(ImVec2(rx0 + l.S(48.0f), cy - nsz.y * 0.5f), ColGold(0.98f), nm.c_str());
                ImGui::PopFont();

                bool leader_is_friend = false;
                for (int pi = 0; pi < lobby.player_count; ++pi) {
                    if (std::strcmp(lobby.players[pi].name, tm.name) == 0 &&
                        lobby.players[pi].relation == BBCOOP_FRIEND_YES) {
                        leader_is_friend = true;
                        break;
                    }
                }
                char stbuf[112];
                const char* phase = tm.started ? T("In Hunt", "На охоте") : T("In Lobby", "В лобби");
                if (leader_is_friend) {
                    std::snprintf(stbuf, sizeof(stbuf), "%s · %s · %d/%d",
                                  T("Friend", "Друг"), phase, tm.members, cap);
                } else {
                    std::snprintf(stbuf, sizeof(stbuf), "%s · %d/%d", phase, tm.members, cap);
                }
                ImGui::PushFont(font, 15.5f * fr);
                const std::string stf = FitText(stbuf, st_max);
                const ImVec2 ssz = ImGui::CalcTextSize(stf.c_str());
                draw->AddText(ImVec2(st_x, cy - ssz.y * 0.5f),
                              tm.started ? ColReady(0.96f) : ColPlain(0.88f), stf.c_str());
                ImGui::PopFont();

                const char* jlbl = tm.open    ? (tm.started ? T("Join Hunt", "В охоту") : T("Join Room", "Войти"))
                                   : tm.asked ? T("Asked", "Отправлено")
                                              : T("Ask", "Запрос");
                const std::string jid = std::string("join_open_") + tm.id;
                if (GrimoireButton(draw, jid.c_str(), jlbl, Piece::Count,
                                   ImVec2(rx1 - bw - l.S(12.0f), btn_y), ImVec2(bw, btn_h),
                                   sc, font, 15.5f, true, tm.open || !tm.asked, BbUiSfx::Sound::BellFriend)) {
                    bbcoop_lobby_request(tm.asked && !tm.open ? BBCOOP_TEAM_ASK_CANCEL : BBCOOP_TEAM_ASK_JOIN, tm.id);
                }
            }
        }
    }

    if (max_scroll > 0) {
        char sc_buf[32];
        std::snprintf(sc_buf, sizeof(sc_buf), "%d-%d / %d", g.online_scroll + 1,
                      std::min<int>(int(items.size()), g.online_scroll + vis_rows), int(items.size()));
        ImGui::PushFont(font, 13.5f * fr);
        const ImVec2 sz = ImGui::CalcTextSize(sc_buf);
        draw->AddText(ImVec2(rx1 - ref_sz - l.S(10.0f) - sz.x, top + l.S(10.0f)), ColDim(0.85f), sc_buf);
        ImGui::PopFont();
    }

    // ---- INVITATIONS & JOIN REQUESTS (Cainhurst Summons wax-sealed letter!) ----
    bbcoop_lobby_entry discord_asks[4]{};
    const int discord_count = lobby.in_team ? bbcoop_discord_asks(discord_asks, 4) : 0;
    const int total_invs = lobby.invite_count + lobby.ask_count + discord_count;

    float iy = inv_sec_y;
    DrawPiece(draw, Piece::IconSummons, ImVec2(rx0, iy), ImVec2(rx0 + l.S(34.0f), iy + l.S(34.0f)));
    char inv_hdr[64];
    if (total_invs > 0) {
        std::snprintf(inv_hdr, sizeof(inv_hdr), "%s (%d)", T("Invitations", "Приглашения"), total_invs);
    } else {
        std::snprintf(inv_hdr, sizeof(inv_hdr), "%s", T("Invitations", "Приглашения"));
    }
    ImGui::PushFont(font, 21.0f * fr);
    draw->AddText(ImVec2(rx0 + l.S(44.0f), iy + l.S(5.0f)), ColGold(1.0f), inv_hdr);
    ImGui::PopFont();
    DrawTitleUnderline(draw, rx0, rx1, iy + l.S(38.0f), sc, 0.65f);
    iy += l.S(54.0f);

    const float inv_area_h = std::max(l.S(68.0f), div_y - iy - l.S(10.0f));
    if (total_invs == 0) {
        draw->AddRectFilled(ImVec2(rx0, iy), ImVec2(rx1, iy + l.S(60.0f)), ColRgba(10, 11, 13, 110));
        draw->AddRect(ImVec2(rx0, iy), ImVec2(rx1, iy + l.S(60.0f)), ColRgba(90, 86, 78, 88), 0.0f, 0, 1.0f);
        ImGui::PushFont(font, 16.5f * fr);
        draw->AddText(ImVec2(rx0 + l.S(18.0f), iy + l.S(20.0f)), ColDim(0.86f),
                      T("No pending invitations or join requests", "Нет активных приглашений и запросов"));
        ImGui::PopFont();
    } else {
        const float inv_row_h = total_invs > 1 ? std::min(l.S(56.0f), (inv_area_h - l.S(6.0f)) * 0.5f) : l.S(66.0f);
        const int inv_vis = std::max(1, int((inv_area_h + l.S(4.0f)) / (inv_row_h + l.S(6.0f))));
        const int max_inv_sc = std::max(0, total_invs - inv_vis);
        if (const float wheel = ImGui::GetIO().MouseWheel; wheel != 0.0f && max_inv_sc > 0) {
            const ImVec2 mp = ImGui::GetIO().MousePos;
            if (mp.x >= rx0 && mp.x <= rx1 && mp.y >= iy && mp.y <= iy + inv_area_h) {
                g.invite_scroll += wheel > 0.0f ? -1 : 1;
            }
        }
        g.invite_scroll = std::clamp(g.invite_scroll, 0, max_inv_sc);

        for (int n = 0; n < inv_vis && (g.invite_scroll + n) < total_invs; ++n) {
            const int idx = g.invite_scroll + n;
            const ImVec2 ip0(rx0, iy + n * (inv_row_h + l.S(6.0f)));
            const ImVec2 ip1(rx1, ip0.y + inv_row_h);
            DrawNineSlice(draw, Piece::RowSelected, ip0, ip1, 14.0f, l.S(12.0f), 0.96f);

            const float ic_sz = std::min(l.S(44.0f), inv_row_h - l.S(14.0f));
            DrawPiece(draw, Piece::IconResonant,
                      ImVec2(ip0.x + l.S(12.0f), ip0.y + (inv_row_h - ic_sz) * 0.5f),
                      ImVec2(ip0.x + l.S(12.0f) + ic_sz, ip0.y + (inv_row_h + ic_sz) * 0.5f));

            const float b1_w = l.S(96.0f), b2_w = l.S(102.0f), bh = std::min(l.S(38.0f), inv_row_h - l.S(14.0f));
            const float by = ip0.y + (inv_row_h - bh) * 0.5f;
            const float tx = ip0.x + l.S(22.0f) + ic_sz;
            const float tmax = std::max(l.S(60.0f), (ip1.x - b1_w - b2_w - l.S(30.0f)) - tx);

            std::string line, id_ok, id_no;
            bool ok_enabled = true;
            int mode = 0; // 0=invite, 1=ask, 2=discord
            const char* target_id = "";
            if (idx < lobby.invite_count) {
                const auto& inv = lobby.invites[idx];
                line = std::string(inv.name) + T(" rings the Beckoning Bell for you", " звонит в Призывающий колокол");
                id_ok = std::string("acc_inv_") + inv.id;
                id_no = std::string("dec_inv_") + inv.id;
                ok_enabled = !lobby.in_team;
                target_id = inv.id;
                mode = 0;
            } else if (idx < lobby.invite_count + lobby.ask_count) {
                const auto& ask = lobby.asks[idx - lobby.invite_count];
                line = std::string(ask.name) + T(" asks to join your hunt", " просится в вашу охоту");
                id_ok = std::string("acc_ask_") + ask.id;
                id_no = std::string("dec_ask_") + ask.id;
                ok_enabled = lobby.member_count < cap;
                target_id = ask.id;
                mode = 1;
            } else {
                const auto& ask = discord_asks[idx - lobby.invite_count - lobby.ask_count];
                line = std::string(ask.name) + T(" asks to join via Discord", " просится через Discord");
                id_ok = std::string("acc_dc_") + ask.id;
                id_no = std::string("dec_dc_") + ask.id;
                ok_enabled = lobby.member_count < cap;
                target_id = ask.id;
                mode = 2;
            }

            ImGui::PushFont(font, 17.5f * fr);
            const std::string fit = FitText(line.c_str(), tmax);
            const ImVec2 ts = ImGui::CalcTextSize(fit.c_str());
            draw->AddText(ImVec2(tx, ip0.y + (inv_row_h - ts.y) * 0.5f), ColBright(0.98f), fit.c_str());
            ImGui::PopFont();

            if (GrimoireButton(draw, id_ok.c_str(), mode == 0 ? T("Join", "Вступить") : T("Accept", "Принять"),
                               Piece::Count, ImVec2(ip1.x - b1_w - b2_w - l.S(20.0f), by), ImVec2(b1_w, bh),
                               sc, font, 16.0f, ok_enabled, true, BbUiSfx::Sound::BellFriend)) {
                if (mode == 0) {
                    if (lobby.playing) bbcoop_team_join_hunt(target_id);
                    else bbcoop_lobby_request(BBCOOP_TEAM_ACCEPT, target_id);
                } else if (mode == 1) {
                    bbcoop_lobby_request(BBCOOP_TEAM_ASK_ACCEPT, target_id);
                } else {
                    bbcoop_discord_answer(target_id, 1);
                }
            }
            if (GrimoireButton(draw, id_no.c_str(), T("Decline", "Отказать"), Piece::Count,
                               ImVec2(ip1.x - b2_w - l.S(12.0f), by), ImVec2(b2_w, bh),
                               sc, font, 16.0f, true, false, BbUiSfx::Sound::Cancel)) {
                if (mode == 0) bbcoop_lobby_request(BBCOOP_TEAM_DECLINE, target_id);
                else if (mode == 1) bbcoop_lobby_request(BBCOOP_TEAM_ASK_DECLINE, target_id);
                else bbcoop_discord_answer(target_id, 0);
            }
        }
    }

    // ---- BOTTOM OF RIGHT PAGE: INLINE QUICK JOIN BY TEAM CODE (ZERO POPUP!) ----
    DrawDivider(draw, rx0 + l.S(10.0f), rx1 - l.S(10.0f), div_y, l.S(20.0f), 0.78f);
    ImGui::PushFont(font, 14.0f * fr);
    draw->AddText(ImVec2(rx0 + l.S(4.0f), code_lbl_y), ColGold(0.88f),
                  T("QUICK JOIN BY TEAM CODE (INLINE · TYPE OR CTRL+V)",
                    "БЫСТРЫЙ ВХОД ПО КОДУ КОМАНДЫ (ВВОД ИЛИ CTRL+V)"));
    ImGui::PopFont();

    const float paste_w = l.S(136.0f);
    const float join_w = l.S(154.0f);
    const float code_in_w = rw - paste_w - join_w - l.S(24.0f);

    // Global Ctrl+V shortcut: smart-routes IP addresses to Server IP box, otherwise Team Code box.
    if (!g.any_typing && ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_V, false)) {
        if (char* clip = SDL_GetClipboardText()) {
            const std::string clean = TrimCopy(clip);
            SDL_free(clip);
            if (!clean.empty()) {
                if (LooksLikeServerHost(clean)) {
                    std::snprintf(g.server_ip_buf, sizeof(g.server_ip_buf), "%s", clean.c_str());
                    BbOverlay::ShowToast(T("Server IP pasted — click Connect", "IP вставлен — нажмите «Подкл.»"), 2.0f);
                } else {
                    std::snprintf(g.join_code_buf, sizeof(g.join_code_buf), "%s", clean.c_str());
                }
                BbUiSfx::Play(BbUiSfx::Sound::Select);
            }
        }
    }

    const bool code_entered = StyledInputBox(
        draw, "##gr_join_code", T("Enter team code...", "Введите код команды..."),
        g.join_code_buf, sizeof(g.join_code_buf), ImVec2(rx0, code_row_y), ImVec2(code_in_w, code_h),
        sc, font, 18.0f, nullptr, g.focus_code_next);
    g.focus_code_next = false;

    if (GrimoireButton(draw, "code_paste", T("Paste", "Вставить"), Piece::Count,
                       ImVec2(rx0 + code_in_w + l.S(12.0f), code_row_y), ImVec2(paste_w, code_h),
                       sc, font, 17.5f, true, false, BbUiSfx::Sound::Select)) {
        if (char* clip = SDL_GetClipboardText()) {
            const std::string clean = TrimCopy(clip);
            SDL_free(clip);
            if (!clean.empty()) {
                std::snprintf(g.join_code_buf, sizeof(g.join_code_buf), "%s", clean.c_str());
            } else {
                BbOverlay::ShowToast(T("Clipboard is empty", "Буфер обмена пуст"), 1.6f);
            }
        }
    }

    const std::string trimmed_code = TrimCopy(g.join_code_buf);
    const bool can_join_code = lobby.signed_in && !lobby.in_team && !trimmed_code.empty();
    if (GrimoireButton(draw, "code_join_go", T("Join Code", "Войти"), Piece::Count,
                       ImVec2(rx1 - join_w, code_row_y), ImVec2(join_w, code_h),
                       sc, font, 17.5f, can_join_code, can_join_code, BbUiSfx::Sound::BellFriend) ||
        (code_entered && can_join_code)) {
        if (code_entered) BbUiSfx::Play(BbUiSfx::Sound::BellFriend);
        bbcoop_lobby_request(BBCOOP_TEAM_JOIN_CODE, trimmed_code.c_str());
        g.join_code_buf[0] = '\0';
    }

    // ---- ROW 2 BELOW TEAM CODE: LIVE JOIN BY IP / MY HOST (ZERO RESTART!) ----
    const float srv_lbl_y = sum_y + l.S(1.0f);
    const float srv_row_y = sum_y + l.S(21.0f);
    const float srv_h = l.S(40.0f);
    const bool can_switch_srv = !(lobby.playing && lobby.in_team);

    ImGui::PushFont(font, 13.5f * fr);
    draw->AddText(ImVec2(rx0 + l.S(4.0f), srv_lbl_y), ColGold(0.88f),
                  can_switch_srv
                      ? T("JOIN BY SERVER IP (LIVE SWITCH · NO RESTART)",
                          "ПОДКЛЮЧЕНИЕ ПО IP СЕРВЕРА (БЕЗ ПЕРЕЗАПУСКА ИГРЫ)")
                      : T("SERVER IP (LEAVE ACTIVE HUNT TO SWITCH SERVER)",
                          "IP СЕРВЕРА (ПОКИНЬТЕ ОХОТУ, ЧТОБЫ СМЕНИТЬ СЕРВЕР)"));
    ImGui::PopFont();

    const float gap_s = l.S(8.0f);
    const float spaste_w = l.S(98.0f);
    const float sconn_w = l.S(124.0f);
    const float shost_w = l.S(112.0f);
    const float sip_w = std::max(l.S(140.0f), rw - spaste_w - sconn_w - shost_w - 3.0f * gap_s);

    const bool srv_entered = StyledInputBox(
        draw, "##gr_server_ip", T("Friend's IP (e.g. 26.x.x.x)...", "IP друга (напр. 26.x.x.x)..."),
        g.server_ip_buf, sizeof(g.server_ip_buf), ImVec2(rx0, srv_row_y), ImVec2(sip_w, srv_h),
        sc, font, 16.5f, nullptr, g.focus_server_next);
    g.focus_server_next = false;

    if (GrimoireButton(draw, "srv_ip_paste", T("Paste", "Встав."), Piece::Count,
                       ImVec2(rx0 + sip_w + gap_s, srv_row_y), ImVec2(spaste_w, srv_h),
                       sc, font, 16.0f, can_switch_srv, false, BbUiSfx::Sound::Select)) {
        if (char* clip = SDL_GetClipboardText()) {
            const std::string clean = TrimCopy(clip);
            SDL_free(clip);
            if (!clean.empty()) {
                std::snprintf(g.server_ip_buf, sizeof(g.server_ip_buf), "%s", clean.c_str());
            } else {
                BbOverlay::ShowToast(T("Clipboard is empty", "Буфер обмена пуст"), 1.6f);
            }
        }
    }

    const std::string trimmed_ip = TrimCopy(g.server_ip_buf);
    const bool can_connect_ip = can_switch_srv && !trimmed_ip.empty();
    if (GrimoireButton(draw, "srv_ip_connect", T("Connect", "Подкл."), Piece::Count,
                       ImVec2(rx0 + sip_w + spaste_w + 2.0f * gap_s, srv_row_y), ImVec2(sconn_w, srv_h),
                       sc, font, 16.0f, can_connect_ip, can_connect_ip && !lobby.signed_in,
                       BbUiSfx::Sound::BellFriend) ||
        (srv_entered && can_connect_ip)) {
        if (srv_entered) BbUiSfx::Play(BbUiSfx::Sound::BellFriend);
        RequestLiveServerSwitch(trimmed_ip, true);
    }

    const bool already_local = g.is_host_mode && lobby.signed_in;
    if (GrimoireButton(draw, "srv_my_host", T("My Host", "Мой хост"), Piece::Count,
                       ImVec2(rx1 - shost_w, srv_row_y), ImVec2(shost_w, srv_h),
                       sc, font, 15.5f, can_switch_srv && !already_local, already_local,
                       BbUiSfx::Sound::Select)) {
        RequestLiveServerSwitch("127.0.0.1", true);
    }
}

// -----------------------------------------------------------------------------
// Tab 2: Friends (2-Page Open Grimoire Spread)
// -----------------------------------------------------------------------------
void DrawTabFriends(ImDrawList* draw, const GrimoireLayout& l, const bbcoop_lobby& lobby, ImFont* font) {
    const float sc = l.scale;
    const float fr = FontRatio(sc);
    const float top = l.content_top;
    const int cap = std::clamp<int>(lobby.team_size > 0 ? lobby.team_size : int(BBCOOP_LOBBY_TEAM), 1, int(BBCOOP_LOBBY_TEAM));
    const bool can_invite = lobby.in_team && lobby.member_count < cap;

    // Top search bar across inner width
    const float bar_h = l.S(42.0f);
    const float sb_w = l.S(148.0f);
    const float in_w = (l.inner_x1 - l.inner_x0) - 2.0f * sb_w - l.S(24.0f);
    const bool entered = StyledInputBox(
        draw, "##gr_friend_search", T("Search any hunter on the server by nickname...",
                                      "Найти любого охотника на сервере по имени..."),
        g.friend_query, sizeof(g.friend_query), ImVec2(l.inner_x0, top), ImVec2(in_w, bar_h), sc, font, 18.0f);
    if (GrimoireButton(draw, "fr_search", T("Search", "Найти"), Piece::IconNotebook,
                       ImVec2(l.inner_x0 + in_w + l.S(12.0f), top), ImVec2(sb_w, bar_h),
                       sc, font, 17.0f, true, true) ||
        entered) {
        bbcoop_lobby_request(BBCOOP_TEAM_SEARCH, g.friend_query);
    }
    if (GrimoireButton(draw, "fr_clear", T("Clear", "Очистить"), Piece::Count,
                       ImVec2(l.inner_x1 - sb_w, top), ImVec2(sb_w, bar_h), sc, font, 17.0f,
                       g.friend_query[0] != '\0' || lobby.search_query[0] != '\0')) {
        g.friend_query[0] = '\0';
        bbcoop_lobby_request(BBCOOP_TEAM_SEARCH, "");
    }

    const float sec_y = top + bar_h + l.S(22.0f);
    const float bot_y = l.footer_y - l.S(16.0f);
    const float row_h = l.S(48.0f);

    // ---- LEFT PAGE: YOUR FRIENDS ----
    const float lx0 = l.left_x0, lx1 = l.left_x1, lw = lx1 - lx0;
    char ft[64];
    std::snprintf(ft, sizeof(ft), "%s (%d)", T("Your Friends", "Ваши друзья"), lobby.friend_count);
    ImGui::PushFont(font, 23.0f * fr);
    draw->AddText(ImVec2(lx0 + l.S(4.0f), sec_y), ColGold(1.0f), ft);
    ImGui::PopFont();
    DrawTitleUnderline(draw, lx0, lx1, sec_y + l.S(34.0f), sc, 0.70f);

    const float fl_y = sec_y + l.S(52.0f);
    const int f_vis = std::max(3, int((bot_y - fl_y) / row_h));
    const float fl_h = f_vis * row_h;
    DrawRuledJournalBox(draw, ImVec2(lx0, fl_y), ImVec2(lx1, fl_y + fl_h), row_h);

    const int f_max = std::max(0, lobby.friend_count - f_vis);
    if (const float wheel = ImGui::GetIO().MouseWheel; wheel != 0.0f && f_max > 0) {
        const ImVec2 mp = ImGui::GetIO().MousePos;
        if (mp.x >= lx0 && mp.x <= lx1 && mp.y >= fl_y && mp.y <= fl_y + fl_h) {
            g.friend_scroll += wheel > 0.0f ? -1 : 1;
        }
    }
    g.friend_scroll = std::clamp(g.friend_scroll, 0, f_max);

    if (lobby.friend_count == 0) {
        ImGui::PushFont(font, 17.5f * fr);
        draw->AddText(ImVec2(lx0 + l.S(18.0f), fl_y + l.S(16.0f)), ColDim(0.88f),
                      T("No friends yet — search for a hunter above", "Пока нет друзей — найдите охотника выше"));
        ImGui::PopFont();
    } else {
        const float bw = l.S(98.0f), bh = l.S(34.0f);
        for (int n = 0; n < f_vis && (g.friend_scroll + n) < lobby.friend_count; ++n) {
            const bbcoop_lobby_entry& f = lobby.friends[g.friend_scroll + n];
            const float y = fl_y + n * row_h;
            const float cy = y + row_h * 0.5f;
            const bool armed = (g.removing_friend == f.id && ImGui::GetTime() - g.removing_friend_at < 4.0);
            const bool online = (f.state != BBCOOP_LOBBY_OFFLINE);

            draw->AddCircleFilled(ImVec2(lx0 + l.S(16.0f), cy), l.S(4.5f),
                                  online ? ColOnlineDot(0.95f) : ColDim(0.45f), 12);

            ImGui::PushFont(font, 18.0f * fr);
            const std::string nm = FitText(f.name, l.S(190.0f));
            const ImVec2 nsz = ImGui::CalcTextSize(nm.c_str());
            draw->AddText(ImVec2(lx0 + l.S(30.0f), cy - nsz.y * 0.5f),
                          online ? ColGold(0.98f) : ColDim(0.75f), nm.c_str());
            ImGui::PopFont();

            const float st_x = lx0 + l.S(230.0f);
            const float st_max = std::max(l.S(60.0f), (lx1 - 2.0f * bw - l.S(30.0f)) - st_x);
            ImGui::PushFont(font, 15.0f * fr);
            const std::string st = FitText(TeamStateSummary(lobby, f).c_str(), st_max);
            const ImVec2 ssz = ImGui::CalcTextSize(st.c_str());
            draw->AddText(ImVec2(st_x, cy - ssz.y * 0.5f), online ? ColPlain(0.80f) : ColDim(0.65f), st.c_str());
            ImGui::PopFont();

            const bbcoop_lobby_open* joinable = nullptr;
            if (!lobby.in_team && online && f.team_leader[0] != '\0') {
                for (int oi = 0; oi < lobby.open_count; ++oi) {
                    if (std::strcmp(lobby.open_teams[oi].name, f.team_leader) == 0) {
                        joinable = &lobby.open_teams[oi];
                        break;
                    }
                }
            }
            if (joinable) {
                const char* jlbl = joinable->open    ? (joinable->started ? T("Join Hunt", "В охоту") : T("Join", "Войти"))
                                   : joinable->asked ? T("Asked", "Запрос...")
                                                     : T("Ask", "Запрос");
                if (GrimoireButton(draw, (std::string("fjoin_") + f.id).c_str(), jlbl, Piece::Count,
                                   ImVec2(lx1 - 2.0f * bw - l.S(18.0f), y + (row_h - bh) * 0.5f), ImVec2(bw, bh),
                                   sc, font, 15.0f, true, joinable->open || !joinable->asked,
                                   BbUiSfx::Sound::BellFriend)) {
                    bbcoop_lobby_request(joinable->asked && !joinable->open ? BBCOOP_TEAM_ASK_CANCEL
                                                                            : BBCOOP_TEAM_ASK_JOIN,
                                         joinable->id);
                }
            } else {
                const bool may_inv = LobbyRows::MayInvite(can_invite, f.in_my_team != 0, f.team_leader) && online;
                if (GrimoireButton(draw, (std::string("finv_") + f.id).c_str(), T("Invite", "Позвать"), Piece::Count,
                                   ImVec2(lx1 - 2.0f * bw - l.S(18.0f), y + (row_h - bh) * 0.5f), ImVec2(bw, bh),
                                   sc, font, 15.0f, may_inv, false, BbUiSfx::Sound::BellFriend)) {
                    bbcoop_lobby_request(BBCOOP_TEAM_INVITE, f.id);
                }
            }
            if (GrimoireButton(draw, (std::string("frem_") + f.id).c_str(),
                               armed ? T("Sure?", "Точно?") : T("Remove", "Удалить"), Piece::Count,
                               ImVec2(lx1 - bw - l.S(10.0f), y + (row_h - bh) * 0.5f), ImVec2(bw, bh),
                               sc, font, 15.0f, true, armed,
                               armed ? BbUiSfx::Sound::Cancel : BbUiSfx::Sound::Select, armed)) {
                if (armed) {
                    g.removing_friend.clear();
                    bbcoop_lobby_request(BBCOOP_TEAM_FRIEND_REMOVE, f.id);
                } else {
                    g.removing_friend = f.id;
                    g.removing_friend_at = ImGui::GetTime();
                }
            }
        }
    }

    // ---- RIGHT PAGE TOP: FRIEND REQUESTS ----
    const float rx0 = l.right_x0, rx1 = l.right_x1, rw = rx1 - rx0;
    const int total_reqs = lobby.request_count + lobby.sent_count;
    char rt[64];
    std::snprintf(rt, sizeof(rt), "%s (%d)", T("Friend Requests", "Заявки в друзья"), total_reqs);
    ImGui::PushFont(font, 22.0f * fr);
    draw->AddText(ImVec2(rx0 + l.S(4.0f), sec_y), ColGold(1.0f), rt);
    ImGui::PopFont();
    DrawTitleUnderline(draw, rx0, rx1, sec_y + l.S(34.0f), sc, 0.70f);

    const float req_y = sec_y + l.S(52.0f);
    const int req_vis = 4;
    const float req_h = req_vis * row_h;
    DrawRuledJournalBox(draw, ImVec2(rx0, req_y), ImVec2(rx1, req_y + req_h), row_h);

    const int req_max = std::max(0, total_reqs - req_vis);
    if (const float wheel = ImGui::GetIO().MouseWheel; wheel != 0.0f && req_max > 0) {
        const ImVec2 mp = ImGui::GetIO().MousePos;
        if (mp.x >= rx0 && mp.x <= rx1 && mp.y >= req_y && mp.y <= req_y + req_h) {
            g.req_scroll += wheel > 0.0f ? -1 : 1;
        }
    }
    g.req_scroll = std::clamp(g.req_scroll, 0, req_max);

    if (total_reqs == 0) {
        ImGui::PushFont(font, 17.0f * fr);
        draw->AddText(ImVec2(rx0 + l.S(18.0f), req_y + l.S(15.0f)), ColDim(0.86f),
                      T("No pending friend requests", "Нет заявок в друзья"));
        ImGui::PopFont();
    } else {
        const float bw = l.S(98.0f), bh = l.S(34.0f);
        for (int n = 0; n < req_vis && (g.req_scroll + n) < total_reqs; ++n) {
            const int idx = g.req_scroll + n;
            const float y = req_y + n * row_h;
            const float cy = y + row_h * 0.5f;
            if (idx < lobby.request_count) {
                const auto& r = lobby.requests[idx];
                ImGui::PushFont(font, 18.0f * fr);
                const ImVec2 nsz = ImGui::CalcTextSize(r.name);
                draw->AddText(ImVec2(rx0 + l.S(16.0f), cy - nsz.y * 0.5f), ColBright(),
                              FitText(r.name, rw - 2.0f * bw - l.S(150.0f)).c_str());
                ImGui::PopFont();
                ImGui::PushFont(font, 15.0f * fr);
                const char* s = T("Incoming request", "Входящая заявка");
                const ImVec2 ssz = ImGui::CalcTextSize(s);
                draw->AddText(ImVec2(rx0 + l.S(230.0f), cy - ssz.y * 0.5f), ColGold(0.90f), s);
                ImGui::PopFont();
                if (GrimoireButton(draw, (std::string("facc_") + r.id).c_str(), T("Accept", "Принять"), Piece::Count,
                                   ImVec2(rx1 - 2.0f * bw - l.S(18.0f), y + (row_h - bh) * 0.5f), ImVec2(bw, bh),
                                   sc, font, 15.0f, true, true, BbUiSfx::Sound::Confirm)) {
                    bbcoop_lobby_request(BBCOOP_TEAM_FRIEND_ADD, r.id);
                }
                if (GrimoireButton(draw, (std::string("fdec_") + r.id).c_str(), T("Decline", "Отказать"), Piece::Count,
                                   ImVec2(rx1 - bw - l.S(10.0f), y + (row_h - bh) * 0.5f), ImVec2(bw, bh),
                                   sc, font, 15.0f, true, false, BbUiSfx::Sound::Cancel)) {
                    bbcoop_lobby_request(BBCOOP_TEAM_FRIEND_DECLINE, r.id);
                }
            } else {
                const auto& s = lobby.sent[idx - lobby.request_count];
                ImGui::PushFont(font, 18.0f * fr);
                const ImVec2 nsz = ImGui::CalcTextSize(s.name);
                draw->AddText(ImVec2(rx0 + l.S(16.0f), cy - nsz.y * 0.5f), ColPlain(),
                              FitText(s.name, rw - bw - l.S(150.0f)).c_str());
                ImGui::PopFont();
                ImGui::PushFont(font, 15.0f * fr);
                const char* st = T("Sent", "Отправлено");
                const ImVec2 ssz = ImGui::CalcTextSize(st);
                draw->AddText(ImVec2(rx0 + l.S(230.0f), cy - ssz.y * 0.5f), ColDim(), st);
                ImGui::PopFont();
                if (GrimoireButton(draw, (std::string("fcan_") + s.id).c_str(), T("Cancel", "Отменить"), Piece::Count,
                                   ImVec2(rx1 - bw - l.S(10.0f), y + (row_h - bh) * 0.5f), ImVec2(bw, bh),
                                   sc, font, 15.0f, true, false, BbUiSfx::Sound::Cancel)) {
                    bbcoop_lobby_request(BBCOOP_TEAM_FRIEND_REMOVE, s.id);
                }
            }
        }
    }

    // ---- RIGHT PAGE BOTTOM: SEARCH RESULTS ----
    const float sr_hdr_y = req_y + req_h + l.S(24.0f);
    ImGui::PushFont(font, 22.0f * fr);
    draw->AddText(ImVec2(rx0 + l.S(4.0f), sr_hdr_y), ColGold(1.0f), T("Search Results", "Результаты поиска"));
    ImGui::PopFont();
    DrawTitleUnderline(draw, rx0, rx1, sr_hdr_y + l.S(34.0f), sc, 0.70f);

    const float sr_y = sr_hdr_y + l.S(52.0f);
    const int sr_vis = std::max(2, int((bot_y - sr_y) / row_h));
    const float sr_h = sr_vis * row_h;
    DrawRuledJournalBox(draw, ImVec2(rx0, sr_y), ImVec2(rx1, sr_y + sr_h), row_h);

    const int sr_max = std::max(0, lobby.search_count - sr_vis);
    if (const float wheel = ImGui::GetIO().MouseWheel; wheel != 0.0f && sr_max > 0) {
        const ImVec2 mp = ImGui::GetIO().MousePos;
        if (mp.x >= rx0 && mp.x <= rx1 && mp.y >= sr_y && mp.y <= sr_y + sr_h) {
            g.search_scroll += wheel > 0.0f ? -1 : 1;
        }
    }
    g.search_scroll = std::clamp(g.search_scroll, 0, sr_max);

    if (lobby.search_count == 0) {
        ImGui::PushFont(font, 17.0f * fr);
        draw->AddText(ImVec2(rx0 + l.S(18.0f), sr_y + l.S(15.0f)), ColDim(0.86f),
                      lobby.search_query[0] ? T("No hunter found by that name", "Охотник с таким именем не найден")
                                            : T("Type a nickname above and click Search",
                                                "Введите имя выше и нажмите «Найти»"));
        ImGui::PopFont();
    } else {
        const float bw = l.S(112.0f), bh = l.S(34.0f);
        for (int n = 0; n < sr_vis && (g.search_scroll + n) < lobby.search_count; ++n) {
            const auto& p = lobby.search[g.search_scroll + n];
            const float y = sr_y + n * row_h;
            const float cy = y + row_h * 0.5f;
            const bool self = (p.relation == BBCOOP_FRIEND_SELF);

            ImGui::PushFont(font, 18.0f * fr);
            const ImVec2 nsz = ImGui::CalcTextSize(p.name);
            draw->AddText(ImVec2(rx0 + l.S(16.0f), cy - nsz.y * 0.5f), ColPlain(),
                          FitText(p.name, l.S(200.0f)).c_str());
            ImGui::PopFont();

            ImGui::PushFont(font, 15.0f * fr);
            const std::string st = self ? T("You", "Вы") : TeamStateSummary(lobby, p);
            const ImVec2 ssz = ImGui::CalcTextSize(st.c_str());
            draw->AddText(ImVec2(rx0 + l.S(230.0f), cy - ssz.y * 0.5f), ColDim(0.92f),
                          FitText(st.c_str(), rw - bw - l.S(256.0f)).c_str());
            ImGui::PopFont();

            const char* lbl = p.relation == BBCOOP_FRIEND_YES        ? T("Friends", "Друзья")
                              : p.relation == BBCOOP_FRIEND_SENT     ? T("Asked", "Ждём")
                              : p.relation == BBCOOP_FRIEND_RECEIVED ? T("Accept", "Принять")
                              : self                                 ? "-"
                                                                     : T("Add Friend", "Добавить");
            const bool can = !self && (p.relation == BBCOOP_FRIEND_NONE || p.relation == BBCOOP_FRIEND_RECEIVED);
            if (GrimoireButton(draw, (std::string("sadd_") + p.id).c_str(), lbl, Piece::Count,
                               ImVec2(rx1 - bw - l.S(10.0f), y + (row_h - bh) * 0.5f), ImVec2(bw, bh),
                               sc, font, 15.0f, can, p.relation == BBCOOP_FRIEND_RECEIVED)) {
                bbcoop_lobby_request(BBCOOP_TEAM_FRIEND_ADD, p.id);
            }
        }
    }
}

// -----------------------------------------------------------------------------
// Tab 3: World Picker (2-Page Open Grimoire Spread)
// -----------------------------------------------------------------------------
void DrawTabWorld(ImDrawList* draw, const GrimoireLayout& l, const bbcoop_lobby& lobby, ImFont* font) {
    const float sc = l.scale;
    const float fr = FontRatio(sc);
    const float top = l.content_top;
    const float bot_y = l.footer_y - l.S(20.0f);
    const bool editable = CanPickWorld(lobby);
    const int new_world_row = lobby.world_count; // Existing worlds first; "+ Create a New World" at the end
    const int total_rows = lobby.world_count + 1;

    if (!g.world_moved) {
        g.selected_world_row = (lobby.world >= 0 && lobby.world < lobby.world_count) ? lobby.world : new_world_row;
    }
    g.selected_world_row = std::clamp(g.selected_world_row, 0, total_rows - 1);

    // ---- LEFT PAGE: SERVER WORLDS LIST ----
    const float lx0 = l.left_x0, lx1 = l.left_x1, lw = lx1 - lx0;
    ImGui::PushFont(font, 24.0f * fr);
    draw->AddText(ImVec2(lx0 + l.S(4.0f), top + l.S(2.0f)), ColGold(1.0f), T("Server Worlds", "Миры на сервере"));
    ImGui::PopFont();
    DrawTitleUnderline(draw, lx0, lx1, top + l.S(36.0f), sc, 0.72f);

    const float list_y = top + l.S(58.0f);
    const float row_h = l.S(82.0f), row_gap = l.S(8.0f);
    const int vis = std::max(3, int((bot_y - list_y + row_gap) / (row_h + row_gap)));
    const int max_sc = std::max(0, total_rows - vis);
    if (const float wheel = ImGui::GetIO().MouseWheel; wheel != 0.0f && max_sc > 0) {
        const ImVec2 mp = ImGui::GetIO().MousePos;
        if (mp.x >= lx0 && mp.x <= lx1 && mp.y >= list_y && mp.y <= bot_y) {
            g.world_scroll += wheel > 0.0f ? -1 : 1;
        }
    }
    g.world_scroll = std::clamp(g.world_scroll, 0, max_sc);

    for (int n = 0; n < vis && (g.world_scroll + n) < total_rows; ++n) {
        const int r = g.world_scroll + n;
        const bool is_new_row = (r == new_world_row);
        const bbcoop_lobby_world* w = is_new_row ? nullptr : &lobby.worlds[r];
        const bool is_chosen = is_new_row ? (lobby.world < 0) : (lobby.world == r);
        const bool is_selected = (g.selected_world_row == r);
        const bool busy = (w != nullptr && w->busy != 0);

        const ImVec2 rp0(lx0, list_y + n * (row_h + row_gap));
        const ImVec2 rp1(lx1, rp0.y + row_h);

        bool focused = false;
        const std::string id = "world_row_" + std::to_string(r);
        if (Press(id.c_str(), rp0, ImVec2(lw, row_h), true, focused, BbUiSfx::Sound::Select)) {
            g.selected_world_row = r;
            g.world_moved = true;
            if (editable && !busy) {
                g.explicit_new_world = is_new_row;
                g.auto_world_applied = true;
                g.world_click_hold_until = ImGui::GetTime() + 1.0;
                if (!is_new_row && w && w->id[0] != '\0') {
                    g.saved_last_world_id = w->id;
                    SaveLastWorldToIni(w->id);
                }
                bbcoop_lobby_request(BBCOOP_TEAM_WORLD, w ? w->id : "");
            }
        }
        if (focused && g.mouse_active && ImGui::IsItemHovered()) {
            g.selected_world_row = r;
            g.world_moved = true;
        }

        DrawNineSlice(draw, (is_selected || focused) ? Piece::RowSelected : Piece::RowNormal,
                      rp0, rp1, 16.0f, l.S(13.0f), busy ? 0.52f : 0.96f);

        const float ic_sz = l.S(48.0f);
        DrawPiece(draw, (is_chosen || (w && w->lamps > 0)) ? Piece::IconLampLit : Piece::IconLampUnlit,
                  ImVec2(rp0.x + l.S(14.0f), rp0.y + (row_h - ic_sz) * 0.5f),
                  ImVec2(rp0.x + l.S(14.0f) + ic_sz, rp0.y + (row_h + ic_sz) * 0.5f),
                  busy ? 0.45f : 0.98f);

        const float tx = rp0.x + l.S(76.0f);
        ImGui::PushFont(font, 21.0f * fr);
        const char* wname = w ? w->name : T("+ Create a New World", "+ Создать новый мир");
        draw->AddText(ImVec2(tx, rp0.y + l.S(14.0f)),
                      busy ? ColDim(0.75f) : (is_selected ? ColBright() : (is_new_row ? ColGold(0.92f) : ColPlain())),
                      FitText(wname, lw - l.S(200.0f)).c_str());
        if (is_chosen) {
            const char* tag = T("Active", "Выбран");
            const ImVec2 ts = ImGui::CalcTextSize(tag);
            draw->AddText(ImVec2(rp1.x - ts.x - l.S(18.0f), rp0.y + l.S(14.0f)), ColGold(1.0f), tag);
        }
        ImGui::PopFont();

        char sub[160];
        if (!w) {
            std::snprintf(sub, sizeof(sub), "%s",
                          T("Manual: creates a fresh world from the leader's save",
                            "Вручную: создаёт новый мир из сохранения лидера"));
        } else if (busy) {
            std::snprintf(sub, sizeof(sub), "%s", T("Busy — another team is hunting here", "Занят другой командой"));
        } else {
            std::snprintf(sub, sizeof(sub), "%s %d   ·   %s",
                          T("Lamps:", "Фонари:"), w->lamps,
                          w->when[0] ? w->when : T("Fresh", "Новый"));
        }
        ImGui::PushFont(font, 15.0f * fr);
        draw->AddText(ImVec2(tx, rp0.y + l.S(46.0f)), busy ? ColWarn(0.95f) : ColDim(0.92f),
                      FitText(sub, lw - l.S(96.0f)).c_str());
        ImGui::PopFont();
    }

    // ---- RIGHT PAGE: SELECTED WORLD DETAILS & ACTIONS ----
    const float rx0 = l.right_x0, rx1 = l.right_x1, rw = rx1 - rx0;
    const bool sel_is_new = (g.selected_world_row == new_world_row);
    const bbcoop_lobby_world* sel = sel_is_new ? nullptr : &lobby.worlds[g.selected_world_row];

    ImGui::PushFont(font, 24.0f * fr);
    draw->AddText(ImVec2(rx0 + l.S(4.0f), top + l.S(2.0f)), ColGold(1.0f),
                  T("Selected World Chronicle", "Хроника выбранного мира"));
    ImGui::PopFont();
    DrawTitleUnderline(draw, rx0, rx1, top + l.S(36.0f), sc, 0.72f);

    const float card_y = top + l.S(58.0f);
    const float card_h = l.S(320.0f);
    DrawRuledJournalBox(draw, ImVec2(rx0, card_y), ImVec2(rx1, card_y + card_h), l.S(52.0f));

    const float px = rx0 + l.S(22.0f);
    ImGui::PushFont(font, 25.0f * fr);
    draw->AddText(ImVec2(px, card_y + l.S(14.0f)), ColBright(),
                  FitText(sel ? sel->name : T("Create a New World", "Создать новый мир"), rw - l.S(44.0f)).c_str());
    ImGui::PopFont();

    ImGui::PushFont(font, 17.5f * fr);
    if (!sel) {
        DrawWrappedText(draw, ImVec2(px, card_y + l.S(70.0f)), rw - l.S(44.0f), ColPlain(0.90f),
                        T("Creates a dedicated world slot on the server initialized from the party leader's current "
                          "save file. Only used when you explicitly select it here.",
                          "Создаёт отдельный мир на сервере на основе текущего сохранения лидера. "
                          "Используется только при явном выборе вручную."));
    } else {
        char l1[128], l2[128], l3[128], l4[220];
        std::snprintf(l1, sizeof(l1), "%s:  %s", T("Last Played", "Последняя игра"),
                      sel->when[0] ? sel->when : T("Unknown", "Неизвестно"));
        std::snprintf(l2, sizeof(l2), "%s:  %s", T("Created", "Создан"),
                      sel->created[0] ? sel->created : T("Unknown", "Неизвестно"));
        std::snprintf(l3, sizeof(l3), "%s:  %d", T("Lamps Lit", "Зажжённых фонарей"), sel->lamps);
        std::snprintf(l4, sizeof(l4), "%s:  %s", T("Hunters", "Охотники"),
                      sel->characters[0] ? sel->characters : T("None yet", "Пока никого"));
        draw->AddText(ImVec2(px, card_y + l.S(68.0f)), ColPlain(0.92f), FitText(l1, rw - l.S(44.0f)).c_str());
        draw->AddText(ImVec2(px, card_y + l.S(120.0f)), ColPlain(0.86f), FitText(l2, rw - l.S(44.0f)).c_str());
        draw->AddText(ImVec2(px, card_y + l.S(172.0f)), ColGold(0.96f), FitText(l3, rw - l.S(44.0f)).c_str());
        draw->AddText(ImVec2(px, card_y + l.S(224.0f)), ColPlain(0.90f), FitText(l4, rw - l.S(44.0f)).c_str());
    }
    ImGui::PopFont();

    // Action buttons for the selected world
    const float act_y = card_y + card_h + l.S(28.0f);
    const float ab_h = l.S(48.0f);
    const bool can_act_world = editable && sel != nullptr && !sel->busy;
    const bool is_chosen = sel_is_new ? (lobby.world < 0) : (lobby.world == g.selected_world_row);

    if (GrimoireButton(draw, "world_select",
                       is_chosen ? (sel_is_new ? T("New World Selected", "Выбран новый мир")
                                               : T("Currently Active World", "Этот мир уже выбран"))
                                 : (sel_is_new ? T("Use a New World", "Создать новый мир")
                                               : T("Select This World", "Выбрать этот мир")),
                       Piece::IconLampLit, ImVec2(rx0, act_y), ImVec2(rw, ab_h), sc, font, 19.0f,
                       editable && !(sel && sel->busy) && !is_chosen, !is_chosen && editable,
                       BbUiSfx::Sound::Select)) {
        g.explicit_new_world = sel_is_new;
        g.auto_world_applied = true;
        g.world_click_hold_until = ImGui::GetTime() + 1.0;
        if (!sel_is_new && sel && sel->id[0] != '\0') {
            g.saved_last_world_id = sel->id;
            SaveLastWorldToIni(sel->id);
        }
        bbcoop_lobby_request(BBCOOP_TEAM_WORLD, sel ? sel->id : "");
    }

    const float sub_y = act_y + ab_h + l.S(14.0f);
    const float half_w = (rw - l.S(14.0f)) * 0.5f;
    const bool reset_armed = sel && g.reset_armed == sel->id && ImGui::GetTime() - g.reset_armed_at < 4.0;
    const bool forget_armed = sel && g.forget_armed == sel->id && ImGui::GetTime() - g.forget_armed_at < 4.0;

    if (GrimoireButton(draw, "world_reset",
                       reset_armed ? T("Confirm Reset Lamps?", "Точно сбросить фонари?")
                                   : T("Reset Lamps", "Сбросить фонари"),
                       Piece::IconLampUnlit, ImVec2(rx0, sub_y), ImVec2(half_w, ab_h), sc, font, 17.0f,
                       can_act_world, reset_armed,
                       reset_armed ? BbUiSfx::Sound::Confirm : BbUiSfx::Sound::Select)) {
        if (reset_armed) {
            g.reset_armed.clear();
            bbcoop_lobby_request(BBCOOP_TEAM_RESET_LAMPS, sel->id);
        } else {
            g.reset_armed = sel->id;
            g.reset_armed_at = ImGui::GetTime();
            g.forget_armed.clear();
        }
    }

    if (GrimoireButton(draw, "world_forget",
                       forget_armed ? T("Confirm Forget World?", "Точно забыть мир?")
                                    : T("Forget World", "Забыть мир"),
                       Piece::IconSilencing, ImVec2(rx0 + half_w + l.S(14.0f), sub_y), ImVec2(half_w, ab_h),
                       sc, font, 17.0f, can_act_world, forget_armed,
                       forget_armed ? BbUiSfx::Sound::BellCancel : BbUiSfx::Sound::Select, true)) {
        if (forget_armed) {
            g.forget_armed.clear();
            if (g.saved_last_world_id == sel->id) {
                g.saved_last_world_id.clear();
                SaveLastWorldToIni({});
            }
            g.explicit_new_world = false;
            g.auto_world_applied = false;
            g.world_click_hold_until = ImGui::GetTime() + 0.5;
            g.world_moved = false;
            bbcoop_lobby_request(BBCOOP_TEAM_FORGET_WORLD, sel->id);
        } else {
            g.forget_armed = sel->id;
            g.forget_armed_at = ImGui::GetTime();
            g.reset_armed.clear();
        }
    }

    if (!editable) {
        ImGui::PushFont(font, 15.5f * fr);
        DrawWrappedText(draw, ImVec2(rx0 + l.S(4.0f), sub_y + ab_h + l.S(18.0f)), rw - l.S(8.0f), ColDim(0.90f),
                        T("Worlds can be changed before starting the hunt by the party leader (or while solo).",
                          "Мир может менять лидер отряда до начала охоты (или в одиночку до входа)."));
        ImGui::PopFont();
    }
}

// -----------------------------------------------------------------------------
// Tab 4: Duels & PvP (Sinister Bell + Crimson Accents)
// -----------------------------------------------------------------------------
void DrawTabDuels(ImDrawList* draw, const GrimoireLayout& l, const bbcoop_lobby& lobby, ImFont* font) {
    const float sc = l.scale;
    const float fr = FontRatio(sc);
    const float top = l.content_top;

    if (ImGui::GetTime() - g.duel_refreshed_at > 1.5) {
        RefreshDuelCandidates();
    }

    bbcoop_duel duel{};
    bbcoop_duel_view(&duel);
    bbcoop_invasion inv{};
    const bool invading = (bbcoop_invasion_view(&inv) != 0 && inv.role == BBCOOP_INVASION_INVADER &&
                           inv.phase != BBCOOP_INVASION_ENDED);

    // ---- LEFT PAGE: TEAM DUEL SETUP ----
    const float lx0 = l.left_x0, lx1 = l.left_x1, lw = lx1 - lx0;
    DrawPiece(draw, Piece::IconSinister, ImVec2(lx0, top - l.S(4.0f)), ImVec2(lx0 + l.S(36.0f), top + l.S(32.0f)));
    ImGui::PushFont(font, 24.0f * fr);
    draw->AddText(ImVec2(lx0 + l.S(46.0f), top + l.S(2.0f)), ColCrimson(1.0f),
                  T("Team Duel Arena", "Арена дуэлей отряда"));
    ImGui::PopFont();
    DrawTitleUnderline(draw, lx0, lx1, top + l.S(36.0f), sc, 0.75f);

    float y = top + l.S(58.0f);
    const float half_w = (lw - l.S(12.0f)) * 0.5f;
    const float mode_h = l.S(46.0f);
    if (GrimoireButton(draw, "d_ffa", T("Free for All", "Все против всех"), Piece::IconSinister,
                       ImVec2(lx0, y), ImVec2(half_w, mode_h), sc, font, 18.0f, true, !g.duel_teams,
                       BbUiSfx::Sound::Select, !g.duel_teams)) {
        g.duel_teams = false;
    }
    if (GrimoireButton(draw, "d_teams", T("Faction Teams", "Команды фракций"), Piece::IconOldBell,
                       ImVec2(lx0 + half_w + l.S(12.0f), y), ImVec2(half_w, mode_h), sc, font, 18.0f,
                       true, g.duel_teams, BbUiSfx::Sound::Select, g.duel_teams)) {
        g.duel_teams = true;
    }
    y += mode_h + l.S(16.0f);

    const float row_h = l.S(54.0f);
    const float box_h = 5.0f * row_h;
    DrawRuledJournalBox(draw, ImVec2(lx0, y), ImVec2(lx1, y + box_h), row_h);

    if (g.duel_count < 2) {
        ImGui::PushFont(font, 17.5f * fr);
        DrawWrappedText(draw, ImVec2(lx0 + l.S(18.0f), y + l.S(18.0f)), lw - l.S(36.0f), ColDim(0.90f),
                        T("Stand together in the same area with at least one teammate to challenge your party to a duel.",
                          "Находитесь в одной локации хотя бы с одним союзником, чтобы бросить вызов на дуэль."));
        ImGui::PopFont();
    } else {
        for (int i = 0; i < g.duel_count && i < 5; ++i) {
            const auto& h = g.duel_hunters[i];
            const ImVec2 rp0(lx0 + l.S(6.0f), y + i * row_h + l.S(4.0f));
            const ImVec2 rp1(lx1 - l.S(6.0f), y + (i + 1) * row_h - l.S(4.0f));
            bool focused = false;
            const std::string did = "dh_" + std::to_string(i);
            if (Press(did.c_str(), rp0, ImVec2(rp1.x - rp0.x, rp1.y - rp0.y), g.duel_teams, focused)) {
                int& tm = g.duel_team[i];
                tm = h.self ? (tm % 3 + 1) : ((tm + 1) % 4);
            }
            if (focused && g.duel_teams) {
                DrawNineSlice(draw, Piece::RowSelected, rp0, rp1, 12.0f, l.S(10.0f), 0.90f);
            }
            const int team = g.duel_teams ? g.duel_team[i] : 0;
            draw->AddRectFilled(ImVec2(rp0.x + l.S(8.0f), rp0.y + l.S(8.0f)),
                                ImVec2(rp0.x + l.S(14.0f), rp1.y - l.S(8.0f)),
                                g.duel_teams ? DuelTeamColor(team) : ColCrimson(0.85f));
            std::string nm = h.name[0] ? h.name : h.member;
            if (h.self) nm += T(" (you)", " (вы)");
            ImGui::PushFont(font, 18.5f * fr);
            const ImVec2 nsz = ImGui::CalcTextSize(nm.c_str());
            draw->AddText(ImVec2(rp0.x + l.S(26.0f), (rp0.y + rp1.y - nsz.y) * 0.5f), ColPlain(),
                          FitText(nm.c_str(), lw * 0.52f).c_str());
            const char* tlbl = g.duel_teams ? DuelTeamName(team) : T("Fights everyone", "Против всех");
            const ImVec2 tsz = ImGui::CalcTextSize(tlbl);
            draw->AddText(ImVec2(rp1.x - tsz.x - l.S(16.0f), (rp0.y + rp1.y - tsz.y) * 0.5f),
                          g.duel_teams ? DuelTeamColor(team) : ColDim(), tlbl);
            ImGui::PopFont();
        }
    }

    const float act_y = y + box_h + l.S(18.0f);
    const char* prob = g.duel_teams ? DuelTeamsProblem() : "";
    const bool can_send = (duel.may_propose != 0 && g.duel_count >= 2 && prob[0] == '\0');
    if (duel.may_cancel) {
        if (GrimoireButton(draw, "duel_end", T("End Active Duel", "Завершить дуэль"), Piece::IconSilencing,
                           ImVec2(lx0, act_y), ImVec2(lw, l.S(50.0f)), sc, font, 19.0f, true, true,
                           BbUiSfx::Sound::BellCancel, true)) {
            bbcoop_duel_cancel();
            bbcoop_team_menu(0);
        }
    } else {
        const float shuf_w = g.duel_teams ? l.S(170.0f) : 0.0f;
        if (g.duel_teams) {
            if (GrimoireButton(draw, "duel_shuf", T("Shuffle", "Перемешать"), Piece::Count,
                               ImVec2(lx0, act_y), ImVec2(shuf_w, l.S(50.0f)), sc, font, 17.5f, g.duel_count >= 2)) {
                DealDuelTeams(true);
            }
        }
        const float send_x = lx0 + (g.duel_teams ? (shuf_w + l.S(12.0f)) : 0.0f);
        if (GrimoireButton(draw, "duel_send", T("Send Duel Challenge", "Бросить вызов"), Piece::IconSinister,
                           ImVec2(send_x, act_y), ImVec2(lx1 - send_x, l.S(50.0f)), sc, font, 19.0f,
                           can_send, can_send, BbUiSfx::Sound::InvasionOmen, true)) {
            if (g.duel_teams) bbcoop_duel_propose_teams(g.duel_hunters, g.duel_team, g.duel_count);
            else bbcoop_duel_propose();
            bbcoop_team_menu(0);
        }
    }
    if (prob[0]) {
        ImGui::PushFont(font, 15.5f * fr);
        draw->AddText(ImVec2(lx0 + l.S(4.0f), act_y + l.S(58.0f)), ColCrimson(0.96f), prob);
        ImGui::PopFont();
    }

    // ---- RIGHT PAGE: SINISTER BELL INVASIONS ----
    const float rx0 = l.right_x0, rx1 = l.right_x1, rw = rx1 - rx0;
    ImGui::PushFont(font, 24.0f * fr);
    draw->AddText(ImVec2(rx0 + l.S(4.0f), top + l.S(2.0f)), ColCrimson(1.0f),
                  T("Sinister Bell Invasions", "Вторжения Зловещего колокола"));
    ImGui::PopFont();
    DrawTitleUnderline(draw, rx0, rx1, top + l.S(36.0f), sc, 0.75f);

    const float icard_y = top + l.S(58.0f);
    const float icard_h = l.S(280.0f);
    DrawRuledJournalBox(draw, ImVec2(rx0, icard_y), ImVec2(rx1, icard_y + icard_h), l.S(52.0f));
    DrawPiece(draw, Piece::CrimsonGlow, ImVec2(rx0 + l.S(20.0f), icard_y + l.S(20.0f)),
              ImVec2(rx0 + l.S(112.0f), icard_y + l.S(112.0f)), 0.85f);
    DrawPiece(draw, Piece::IconSinister, ImVec2(rx0 + l.S(28.0f), icard_y + l.S(28.0f)),
              ImVec2(rx0 + l.S(104.0f), icard_y + l.S(104.0f)));

    ImGui::PushFont(font, 22.0f * fr);
    draw->AddText(ImVec2(rx0 + l.S(130.0f), icard_y + l.S(28.0f)), ColBright(),
                  invading ? T("Sinister Bell Resonating...", "Зловещий колокол звучит...")
                           : T("Hunt Other Worlds", "Охота в чужих мирах"));
    ImGui::PopFont();

    ImGui::PushFont(font, 16.5f * fr);
    DrawWrappedText(draw, ImVec2(rx0 + l.S(130.0f), icard_y + l.S(68.0f)), rw - l.S(152.0f), ColPlain(0.88f),
                    T("When playing solo in Yharnam, ring the Sinister Resonant Bell to invade another hunting "
                      "party's world as a crimson adversary (on servers that allow invasions).",
                      "Играя в одиночку в Ярнаме, позвоните в Зловещий колокол, чтобы вторгнуться в мир "
                      "другой команды как багровый противник (если сервер разрешает вторжения)."));
    ImGui::PopFont();

    const bool can_invade = (!lobby.in_team && lobby.playing && lobby.signed_in);
    if (GrimoireButton(draw, "pvp_invade",
                       invading ? T("Silence Bell (Leave Invasion)", "Покинуть вторжение")
                                : T("Ring Sinister Bell (Invade)", "Вторгнуться в охоту"),
                       invading ? Piece::IconSilencing : Piece::IconSinister,
                       ImVec2(rx0, icard_y + icard_h + l.S(22.0f)), ImVec2(rw, l.S(52.0f)),
                       sc, font, 19.0f, can_invade || invading, invading || can_invade,
                       invading ? BbUiSfx::Sound::BellCancel : BbUiSfx::Sound::InvasionOmen, true)) {
        bbcoop_invade(invading ? 0 : 1);
    }

    if (!can_invade && !invading) {
        ImGui::PushFont(font, 15.5f * fr);
        DrawWrappedText(draw, ImVec2(rx0 + l.S(4.0f), icard_y + icard_h + l.S(86.0f)), rw - l.S(8.0f), ColDim(0.90f),
                        T("To invade another party, load into Yharnam alone (not in a co-op team).",
                          "Для вторжения загрузитесь в Ярнам без команды (в одиночку)."));
        ImGui::PopFont();
    }
}

// -----------------------------------------------------------------------------
// Tab 5: Team Rules (Two-Page Balanced Layout + Live Rule Description Card)
// -----------------------------------------------------------------------------
const char* RuleDescription(const std::string& id, const bbcoop_lobby& lobby) {
    if (id == "set_join") {
        return T("Open (Friends & LAN): peers join in one click (default on LAN). Friends only: confirmed friends "
                 "join in one click. On request: leader approves requests. Invite only: invite or code only.",
                 "Открыта (Друзья и LAN): вход в один клик (по умолчанию в локалке). Только друзья: мгновенный вход "
                 "для друзей. По запросу: лидер одобряет заявки. По приглашению: только инвайт или код.");
    }
    if (id == "set_invaders") {
        return T("Allowed: solo hunters from other worlds may invade your party as red phantoms when the server "
                 "permits invasions.",
                 "Разрешены: охотники из других миров могут вторгаться в ваш мир красными фантомами "
                 "(если сервер разрешает вторжения).");
    }
    if (id == "deaths") {
        return (lobby.in_team && lobby.death_mode == BBCOOP_DEATH_SPECTATE)
                   ? T("Spectate: fallen hunters spectate teammates until a lamp is used or the boss falls, then wake "
                       "at their lamp. Full party wipe resets normally.",
                       "Наблюдение: павший охотник наблюдает за союзниками до лампы или победы над боссом, затем "
                       "очнётся у фонаря. Гибель всех — общий сброс.")
                   : T("Go down (revive): fallen hunters stay downed until a teammate strikes them back up, or give up.",
                       "Падение (подъём): павший охотник лежит, пока союзник не поднимет его ударами, или сдаётся.");
    }
    if (id == "rule_rot") {
        return T("A true death (not a revived down) adds a Rot penalty until resting at a lamp, leveling up, "
                 "or defeating a boss.",
                 "Настоящая смерть (не падение с подъёмом) накладывает штраф Гнили до отдыха у фонаря, "
                 "повышения уровня или победы над боссом.");
    }
    if (id == "rule_travel") {
        return T("Using a lamp or Hunter's Dream headstone brings the whole party along; with voting, one No cancels it.",
                 "Путь через фонарь или надгробие зовёт всю команду с собой; с голосованием одно «Нет» отменяет перенос.");
    }
    if (id == "rule_friendly") {
        return T("Hardcore hunt: teammates' weapon swings and shots hurt each other at all times.",
                 "Хардкорная охота: удары и выстрелы союзников всегда наносят урон друг другу.");
    }
    if (id == "rule_enemies") {
        return T("Auto: vanilla enemies when solo, scaling up with each teammate on the same map up to Enemy Strength. "
                 "Fixed: full multipliers active at all times.",
                 "Авто: обычные враги в одиночку, усиливаются с каждым союзником на карте до заданной силы. "
                 "Постоянно: множители активны всегда.");
    }
    if (id == "rule_strength" || id == "rule_hp" || id == "rule_damage" || id == "rule_poise") {
        return T("Multipliers applied to enemies' HP, damage, and poise consistently across every teammate's game.",
                 "Множители HP, урона и стойкости врагов, синхронизированные в игре каждого участника отряда.");
    }
    if (id == "rule_tempo") {
        return T("Higher boss tempo reduces recovery pauses between boss combos and increases turn speed.",
                 "Повышенный темп боссов сокращает паузы между сериями атак и ускоряет повороты.");
    }
    return T("Hover or select any rule to read how it shapes your hunting party.",
             "Наведите или выберите любое правило, чтобы увидеть его описание.");
}

bool DrawRuleRow(ImDrawList* draw, const char* id, const char* name, const char* value,
                 ImVec2 at, ImVec2 size, float scale, ImFont* font, bool enabled) {
    bool focused = false;
    const bool pressed =
        Press(id, at, size, true, focused, enabled ? BbUiSfx::Sound::Select : BbUiSfx::Sound::Count) && enabled;
    if (focused || ImGui::IsItemHovered()) {
        g.hovered_rule_id = id;
    }
    const ImVec2 end(at.x + size.x, at.y + size.y);
    DrawNineSlice(draw, focused ? Piece::RowSelected : Piece::RowNormal, at, end, 14.0f, 11.0f * scale,
                  enabled ? 0.96f : 0.62f);

    const float pad = 18.0f * scale;
    const float fr = FontRatio(scale);
    ImGui::PushFont(font, 17.5f * fr);
    const std::string ltxt = FitText(name, size.x * 0.46f - pad);
    const std::string rtxt = FitText(value, size.x * 0.54f - pad);
    const ImVec2 ls = ImGui::CalcTextSize(ltxt.c_str());
    const ImVec2 rs = ImGui::CalcTextSize(rtxt.c_str());
    draw->AddText(ImVec2(at.x + pad, at.y + (size.y - ls.y) * 0.5f),
                  ColGold(enabled ? 0.96f : 0.62f), ltxt.c_str());
    draw->AddText(ImVec2(end.x - pad - rs.x, at.y + (size.y - rs.y) * 0.5f),
                  focused ? ColBright() : ColPlain(enabled ? 0.96f : 0.68f), rtxt.c_str());
    ImGui::PopFont();
    return pressed;
}

void DrawTabRules(ImDrawList* draw, const GrimoireLayout& l, const bbcoop_lobby& lobby, ImFont* font) {
    const float sc = l.scale;
    const float fr = FontRatio(sc);
    const float top = l.content_top;
    const bool leads = (lobby.signed_in && lobby.in_team && lobby.leader);
    const double now = ImGui::GetTime();

    const int join_now = lobby.in_team ? lobby.join : BBCOOP_JOIN_INVITE_ONLY;
    const int inv_now = (lobby.in_team && lobby.allow_invaders) ? 1 : 0;
    const int death_now = (lobby.in_team && lobby.death_mode == BBCOOP_DEATH_SPECTATE) ? 1 : 0;
    if (now - g.opt_pressed_at > 2.0) {
        g.opt_join = g.opt_invaders = g.opt_deaths = -1;
    }
    if (g.opt_join == join_now) g.opt_join = -1;
    if (g.opt_invaders == inv_now) g.opt_invaders = -1;
    if (g.opt_deaths == death_now) g.opt_deaths = -1;

    const int join = (g.opt_join >= 0) ? g.opt_join : join_now;
    const int invaders = (g.opt_invaders >= 0) ? g.opt_invaders : inv_now;
    const int deaths = (g.opt_deaths >= 0) ? g.opt_deaths : death_now;

    TeamRules rules = (g.opt_rules && now - g.opt_pressed_at <= 2.0) ? *g.opt_rules : LobbyRules(lobby);
    if (g.opt_rules && (now - g.opt_pressed_at > 2.0 || *g.opt_rules == LobbyRules(lobby))) {
        g.opt_rules.reset();
    }
    const bool custom = g.rules_custom || StrengthIndex(rules) < 0;
    bool rules_changed = false;

    const float row_h = l.S(48.0f), gap = l.S(9.0f);

    // ---- LEFT PAGE: SESSION & SURVIVAL RULES ----
    const float lx0 = l.left_x0, lx1 = l.left_x1, lw = lx1 - lx0;
    ImGui::PushFont(font, 23.0f * fr);
    draw->AddText(ImVec2(lx0 + l.S(4.0f), top + l.S(2.0f)), ColGold(1.0f),
                  T("Session & Survival Rules", "Правила отряда и выживания"));
    ImGui::PopFont();
    DrawTitleUnderline(draw, lx0, lx1, top + l.S(36.0f), sc, 0.72f);

    float y = top + l.S(58.0f);
    const char* join_txt = join == BBCOOP_JOIN_OPEN      ? T("Open (Friends & LAN)", "Открыта (Друзья и LAN)")
                           : join == BBCOOP_JOIN_FRIENDS ? T("Friends only", "Только друзья")
                           : join == BBCOOP_JOIN_ASK     ? T("On request", "По запросу")
                                                         : T("Invite only", "По приглашению");
    if (DrawRuleRow(draw, "set_join", T("Joining", "Вступление"), join_txt, ImVec2(lx0, y), ImVec2(lw, row_h),
                    sc, font, leads)) {
        g.opt_join = join == BBCOOP_JOIN_OPEN      ? BBCOOP_JOIN_FRIENDS
                     : join == BBCOOP_JOIN_FRIENDS ? BBCOOP_JOIN_ASK
                     : join == BBCOOP_JOIN_ASK     ? BBCOOP_JOIN_INVITE_ONLY
                                                   : BBCOOP_JOIN_OPEN;
        g.opt_pressed_at = now;
        const char* code = g.opt_join == BBCOOP_JOIN_FRIENDS ? "3"
                           : g.opt_join == BBCOOP_JOIN_OPEN  ? "2"
                           : g.opt_join == BBCOOP_JOIN_ASK   ? "1"
                                                             : "0";
        bbcoop_lobby_request(BBCOOP_TEAM_OPEN, code);
    }
    y += row_h + gap;

    if (DrawRuleRow(draw, "set_invaders", T("Invaders", "Захватчики"),
                    invaders ? T("Allowed", "Разрешены") : T("Not allowed", "Запрещены"),
                    ImVec2(lx0, y), ImVec2(lw, row_h), sc, font, leads)) {
        g.opt_invaders = invaders ? 0 : 1;
        g.opt_pressed_at = now;
        bbcoop_team_allow_invaders(g.opt_invaders);
    }
    y += row_h + gap;

    if (DrawRuleRow(draw, "deaths", T("Death Mode", "Режим смерти"),
                    deaths ? T("Spectate teammates", "Наблюдение") : T("Go down (revive)", "Падение (подъём)"),
                    ImVec2(lx0, y), ImVec2(lw, row_h), sc, font, leads)) {
        g.opt_deaths = deaths ? 0 : 1;
        g.opt_pressed_at = now;
        bbcoop_lobby_request(BBCOOP_TEAM_DEATH_MODE, g.opt_deaths ? "1" : "0");
    }
    y += row_h + gap;

    if (DrawRuleRow(draw, "rule_rot", T("Rot Penalty", "Штраф Гнили"),
                    rules.rot ? T("On", "Вкл.") : T("Off", "Выкл."),
                    ImVec2(lx0, y), ImVec2(lw, row_h), sc, font, leads)) {
        rules.rot = !rules.rot;
        rules_changed = true;
    }
    y += row_h + gap;

    if (DrawRuleRow(draw, "rule_travel", T("Travel Together", "Путь вместе"),
                    !rules.travel ? T("Off", "Выкл.")
                    : rules.vote  ? T("On · Team votes", "Вкл. · Голосование")
                                  : T("On", "Вкл."),
                    ImVec2(lx0, y), ImVec2(lw, row_h), sc, font, leads)) {
        rules.vote = rules.travel && !rules.vote;
        rules.travel = !rules.travel || rules.vote;
        rules_changed = true;
    }
    y += row_h + gap;

    if (DrawRuleRow(draw, "rule_friendly", T("Friendly Fire", "Огонь по своим"),
                    rules.friendly_fire ? T("On", "Вкл.") : T("Off", "Выкл."),
                    ImVec2(lx0, y), ImVec2(lw, row_h), sc, font, leads)) {
        rules.friendly_fire = !rules.friendly_fire;
        rules_changed = true;
    }

    ImGui::PushFont(font, 15.5f * fr);
    const char* owner_note = !lobby.in_team ? T("Create a team to customize rules for your party.",
                                                "Создайте команду, чтобы настраивать правила отряда.")
                             : leads        ? T("As Party Leader, your changes apply immediately to the whole team.",
                                                "Как лидер отряда, вы меняете правила для всех участников сразу.")
                                            : T("Read-only: only the Party Leader can modify team rules.",
                                                "Только чтение: правила отряда может менять только лидер.");
    DrawWrappedText(draw, ImVec2(lx0 + l.S(4.0f), y + row_h + l.S(24.0f)), lw - l.S(8.0f), ColGold(0.85f), owner_note);
    ImGui::PopFont();

    // ---- RIGHT PAGE: COMBAT SCALING & RULE DESCRIPTION ----
    const float rx0 = l.right_x0, rx1 = l.right_x1, rw = rx1 - rx0;
    ImGui::PushFont(font, 23.0f * fr);
    draw->AddText(ImVec2(rx0 + l.S(4.0f), top + l.S(2.0f)), ColGold(1.0f),
                  T("Combat Scaling & Boss Tempo", "Сложность врагов и темп боссов"));
    ImGui::PopFont();
    DrawTitleUnderline(draw, rx0, rx1, top + l.S(36.0f), sc, 0.72f);

    float ry = top + l.S(58.0f);
    if (DrawRuleRow(draw, "rule_enemies", T("Enemy Scaling", "Масштаб врагов"),
                    rules.scale ? T("Auto (per hunter)", "Авто (от числа охотников)")
                                : T("Fixed (always)", "Постоянно"),
                    ImVec2(rx0, ry), ImVec2(rw, row_h), sc, font, leads)) {
        rules.scale = !rules.scale;
        rules_changed = true;
    }
    ry += row_h + gap;

    const std::string str_txt = StrengthText(rules, custom);
    if (DrawRuleRow(draw, "rule_strength", T("Enemy Strength", "Сила врагов"), str_txt.c_str(),
                    ImVec2(rx0, ry), ImVec2(rw, row_h), sc, font, leads)) {
        g.rules_custom = custom;
        rules_changed |= NextStrength(rules, g.rules_custom);
    }
    ry += row_h + gap;

    if (custom) {
        const float ch = l.S(42.0f);
        struct RateDef { const char* id; const char* name; float* ptr; };
        RateDef rates[3] = {
            {"rule_hp",     T("Custom Enemy HP", "Свой HP врагов"),          &rules.hp},
            {"rule_damage", T("Custom Enemy Damage", "Свой урон врагов"),    &rules.damage},
            {"rule_poise",  T("Custom Enemy Poise", "Своя стойкость врагов"), &rules.poise},
        };
        for (auto& rd : rates) {
            char vbuf[24];
            std::snprintf(vbuf, sizeof(vbuf), "x%g", double(*rd.ptr));
            if (DrawRuleRow(draw, rd.id, rd.name, vbuf, ImVec2(rx0, ry), ImVec2(rw, ch), sc, font, leads)) {
                *rd.ptr = NextCustomRate(*rd.ptr);
                g.rules_custom = true;
                rules_changed = true;
            }
            ry += ch + l.S(6.0f);
        }
    }

    if (DrawRuleRow(draw, "rule_tempo", T("Boss Tempo", "Темп боссов"),
                    rules.tempo == 2 ? T("Relentless", "Беспощадный")
                    : rules.tempo == 1 ? T("Aggressive", "Агрессивный")
                                       : T("Vanilla", "Обычный"),
                    ImVec2(rx0, ry), ImVec2(rw, row_h), sc, font, leads)) {
        rules.tempo = (rules.tempo + 1) % 3;
        rules_changed = true;
    }
    ry += row_h + l.S(22.0f);

    if (rules_changed) {
        g.opt_rules = rules;
        g.opt_pressed_at = now;
        bbcoop_lobby_request(BBCOOP_TEAM_RULES, EncodeRules(rules).c_str());
    }

    // Live ruled Rule Description Box at bottom of Right Page
    const float desc_h = std::max(l.S(118.0f), l.footer_y - ry - l.S(22.0f));
    DrawRuledJournalBox(draw, ImVec2(rx0, ry), ImVec2(rx1, ry + desc_h), l.S(44.0f));
    ImGui::PushFont(font, 16.5f * fr);
    DrawWrappedText(draw, ImVec2(rx0 + l.S(18.0f), ry + l.S(14.0f)), rw - l.S(36.0f), ColPlain(0.90f),
                    RuleDescription(g.hovered_rule_id, lobby));
    ImGui::PopFont();
}

// -----------------------------------------------------------------------------
// Bottom Action Bar + Server Notice + Footer Key Guide
// -----------------------------------------------------------------------------
void DrawFooterActions(ImDrawList* draw, const GrimoireLayout& l, const bbcoop_lobby& lobby,
                       ImFont* font, bool in_world) {
    const float sc = l.scale;
    const float fr = FontRatio(sc);
    const float ay = l.footer_y + l.S(14.0f);
    const float ah = l.S(52.0f);
    const float gap = l.S(16.0f);
    const bool leader_hosts = (lobby.leader && lobby.in_hunt && lobby.member_count > 1);

    // Optional server notice / error line right above the action bar
    if (lobby.notice[0] != '\0') {
        ImGui::PushFont(font, 16.5f * fr);
        const std::string fit = FitText(lobby.notice, l.inner_x1 - l.inner_x0);
        const ImVec2 ts = ImGui::CalcTextSize(fit.c_str());
        draw->AddText(ImVec2((l.display.x - ts.x) * 0.5f, l.footer_y - l.S(14.0f)), ColWarn(1.0f), fit.c_str());
        ImGui::PopFont();
    }

    bbcoop_invasion inv{};
    const bool invading = (bbcoop_invasion_view(&inv) != 0 && inv.role == BBCOOP_INVASION_INVADER &&
                           inv.phase != BBCOOP_INVASION_ENDED);

    const float w1 = l.S(228.0f);
    const float w2 = l.S(320.0f);
    const float w3 = l.S(236.0f);
    const float w4 = l.S(178.0f);
    const int btn_count = 4;
    const float total_w = w1 + w2 + w3 + w4 + (btn_count - 1) * gap;
    float bx = (l.display.x - total_w) * 0.5f;

    // 1. Create Team / Leave Team
    if (!lobby.in_team) {
        if (GrimoireButton(draw, "act_create", T("Create Team", "Создать команду"), Piece::IconBeckoning,
                           ImVec2(bx, ay), ImVec2(w1, ah), sc, font, 19.0f, lobby.signed_in != 0, false,
                           BbUiSfx::Sound::BellHost)) {
            bbcoop_lobby_request(BBCOOP_TEAM_CREATE, "");
        }
    } else {
        if (GrimoireButton(draw, "act_leave", T("Leave Team", "Покинуть команду"), Piece::IconSilencing,
                           ImVec2(bx, ay), ImVec2(w1, ah), sc, font, 19.0f, !leader_hosts, false,
                           BbUiSfx::Sound::BellCancel)) {
            bbcoop_lobby_request(BBCOOP_TEAM_LEAVE, "");
        }
    }
    bx += w1 + gap;

    // 2. Primary glowing action:
    //    - In Yharnam (lobby.playing): INVADE / JOIN THE HUNT / IN THE HUNT
    //    - On Title Screen (lobby.menu && !lobby.playing): BEGIN THE HUNT (leader) /
    //      JOIN THE HUNT (started team) / READY FOR HUNT (waiting member) / PLAY SOLO (no team)
    //    - Pre-hunt hold fallback (!lobby.menu): BEGIN THE HUNT / PLAY SOLO
    if (lobby.menu) {
        if (lobby.playing) {
            if (!lobby.in_team) {
                const char* lbl = invading ? T("LEAVE INVASION", "ПОКИНУТЬ ВТОРЖЕНИЕ")
                                           : T("INVADE A HUNT", "ВТОРГНУТЬСЯ В ОХОТУ");
                if (GrimoireButton(draw, "act_primary", lbl,
                                   invading ? Piece::IconSilencing : Piece::IconSinister,
                                   ImVec2(bx, ay), ImVec2(w2, ah), sc, font, 20.0f, lobby.signed_in != 0, true,
                                   invading ? BbUiSfx::Sound::BellCancel : BbUiSfx::Sound::InvasionOmen, true)) {
                    bbcoop_invade(invading ? 0 : 1);
                }
            } else {
                const char* lbl = lobby.in_hunt ? T("IN THE HUNT", "НА ОХОТЕ")
                                                : T("JOIN THE HUNT", "ВСТУПИТЬ В ОХОТУ");
                const bool can_join = !lobby.in_hunt;
                if (GrimoireButton(draw, "act_primary", lbl, Piece::IconBeckoning,
                                   ImVec2(bx, ay), ImVec2(w2, ah), sc, font, 20.5f, can_join, can_join,
                                   BbUiSfx::Sound::BellHost)) {
                    bbcoop_team_join_hunt("");
                }
            }
        } else {
            // Title-Screen Multiplayer: direct launch with the selected Hunter slot (0..9)!
            const BbGameMenu::SaveSlotInfo* cur_char = SelectedSlotInfo();
            const bool has_char = (cur_char != nullptr);
            if (!lobby.in_team) {
                if (GrimoireButton(draw, "act_primary", T("PLAY SOLO", "ИГРАТЬ ОДНОМУ"), Piece::IconHuntersMark,
                                   ImVec2(bx, ay), ImVec2(w2, ah), sc, font, 20.0f, has_char, has_char,
                                   BbUiSfx::Sound::Confirm)) {
                    TriggerTitleLaunch("solo");
                }
            } else if (lobby.leader) {
                if (GrimoireButton(draw, "act_primary", T("BEGIN THE HUNT", "НАЧАТЬ ОХОТУ"), Piece::IconBeckoning,
                                   ImVec2(bx, ay), ImVec2(w2, ah), sc, font, 20.5f, has_char, has_char,
                                   BbUiSfx::Sound::BellHost)) {
                    TriggerTitleLaunch("start");
                }
            } else if (lobby.started) {
                if (GrimoireButton(draw, "act_primary", T("JOIN THE HUNT", "ВСТУПИТЬ В ОХОТУ"), Piece::IconBeckoning,
                                   ImVec2(bx, ay), ImVec2(w2, ah), sc, font, 20.5f, has_char, has_char,
                                   BbUiSfx::Sound::BellHost)) {
                    TriggerTitleLaunch("join");
                }
            } else {
                // Waiting member in an unstarted team: toggle Ready with selected character!
                bool self_ready = g.title_ready_armed;
                for (int i = 0; i < lobby.member_count; ++i) {
                    if (std::strcmp(lobby.members[i].id, lobby.me) == 0) {
                        self_ready = (lobby.members[i].ready != 0);
                        break;
                    }
                }
                const char* rlbl = self_ready ? T("READY  (CANCEL)", "ГОТОВ  (ОТМЕНА)")
                                              : T("READY FOR HUNT", "ГОТОВ К ОХОТЕ");
                if (GrimoireButton(draw, "act_primary", rlbl,
                                   self_ready ? Piece::IconLampLit : Piece::IconResonant,
                                   ImVec2(bx, ay), ImVec2(w2, ah), sc, font, 20.0f, has_char, !self_ready,
                                   self_ready ? BbUiSfx::Sound::Cancel : BbUiSfx::Sound::BellFriend)) {
                    if (self_ready) {
                        bbcoop_lobby_request(BBCOOP_TEAM_TITLE_UNREADY, "");
                        g.title_ready_armed = false;
                    } else if (cur_char) {
                        SendTitleReady(*cur_char);
                    }
                }
            }
        }
    } else {
        const bool can_begin = (!lobby.in_team || lobby.leader);
        const char* lbl = lobby.in_team ? T("BEGIN THE HUNT", "НАЧАТЬ ОХОТУ")
                                        : T("PLAY SOLO", "ИГРАТЬ ОДНОМУ");
        if (GrimoireButton(draw, "act_primary", lbl, Piece::IconBeckoning,
                           ImVec2(bx, ay), ImVec2(w2, ah), sc, font, 20.5f, can_begin, can_begin,
                           lobby.in_team ? BbUiSfx::Sound::BellHost : BbUiSfx::Sound::Confirm)) {
            bbcoop_team_choose(lobby.in_team ? BBCOOP_TEAM_GO_START : BBCOOP_TEAM_GO_ALONE);
        }
    }
    bx += w2 + gap;

    // 3. World Map (M) when in Yharnam, else Choose World tab shortcut
    if (in_world) {
        if (GrimoireButton(draw, "act_map", T("World Map (M)", "Карта мира (M)"), Piece::IconLampLit,
                           ImVec2(bx, ay), ImVec2(w3, ah), sc, font, 19.0f, true, false,
                           BbUiSfx::Sound::Select)) {
            bbcoop_team_menu(0);
            bbcoop_map_menu(2);
        }
    } else {
        if (GrimoireButton(draw, "act_world", T("Choose World", "Выбрать мир"), Piece::IconLampLit,
                           ImVec2(bx, ay), ImVec2(w3, ah), sc, font, 19.0f, lobby.signed_in != 0,
                           g.tab == Tab::World, BbUiSfx::Sound::Count)) {
            SwitchTab(Tab::World, lobby);
        }
    }
    bx += w3 + gap;

    // 4. Close (F2 / Title / System menu) or Back (pre-hunt Continue/Load screen -> Title Menu)
    if (lobby.menu) {
        if (GrimoireButton(draw, "act_close", T("Close", "Закрыть"), Piece::Count,
                           ImVec2(bx, ay), ImVec2(w4, ah), sc, font, 19.0f, true, false,
                           BbUiSfx::Sound::Count)) {
            BbGrimoireLobby::RequestClose();
        }
    } else {
        if (GrimoireButton(draw, "act_back", T("Back", "Назад"), Piece::Count,
                           ImVec2(bx, ay), ImVec2(w4, ah), sc, font, 19.0f, true, false,
                           BbUiSfx::Sound::Count)) {
            BbGrimoireLobby::RequestCancelPreHunt();
        }
    }

    // Subtle keybind legend cleanly below the book bottom leather rim (adapts to KB/M vs Gamepad)
    ImGui::PushFont(font, 16.5f * fr);
    const int ctype = BbSettings::Get().control_type.load(std::memory_order_relaxed);
    const bool use_pad_legend =
        (ctype == BbSettings::ControlGamepadPS || ctype == BbSettings::ControlGamepadXbox) ||
        (ctype == BbSettings::ControlAuto && (runtime_pad_prompt_device() == 0 || runtime_pad_prompt_device() == 1));
    const char* footer_hint = use_pad_legend
        ? T("D-Pad Navigate   ·   Confirm / Back   ·   L1 / R1 Tabs   ·   F2 Multiplayer   ·   Hold Touchpad Map",
            "Крестовина Выбор   ·   Подтвердить / Назад   ·   L1 / R1 Вкладки   ·   F2 Мультиплеер   ·   Удерж. Touchpad Карта")
        : T("LMB Select   ·   RMB / Esc Back   ·   Wheel Scroll   ·   F2 Toggle Multiplayer   ·   M World Map",
            "ЛКМ Выбор   ·   ПКМ / Esc Назад   ·   Колесо Прокрутка   ·   F2 Мультиплеер   ·   M Карта");
    const std::string fit_hint = FitText(footer_hint, l.display.x - l.S(48.0f));
    const ImVec2 hsz = ImGui::CalcTextSize(fit_hint.c_str());
    draw->AddText(ImVec2((l.display.x - hsz.x) * 0.5f, l.hint_y - hsz.y * 0.5f), ColDim(0.92f), fit_hint.c_str());
    ImGui::PopFont();
}

void DrawGrimoireContents(const bbcoop_lobby& lobby, ImFont* font, bool in_world, float alpha,
                          float book_offset_y, float tab_offset_y, float tab_alpha, bool interactive) {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const GrimoireLayout l = BbGrimoireArt::ComputeLayout(display, book_offset_y);
    const GrimoireLayout tab_l = BbGrimoireArt::ComputeLayout(display, book_offset_y + tab_offset_y);

    // Always reuse the same ImGui window ("##bbport_team") for open and closing frames so Dear
    // ImGui never triggers a 1-frame HiddenFrames flash on a brand-new window, and keep style.Alpha
    // strictly > 0.0f while visible (ImGui sets HiddenFramesCanSkipItems = 1 if style.Alpha <= 0).
    const float clamped_alpha = std::clamp(alpha, 0.004f, 1.0f);
    ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
    ImGui::SetNextWindowSize(display, ImGuiCond_Always);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, clamped_alpha);
    ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                             ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollWithMouse |
                             ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoBringToFrontOnFocus;
    if (!interactive) {
        flags |= ImGuiWindowFlags_NoInputs;
    }
    ImGui::Begin("##bbport_team", nullptr, flags);

    ImDrawList* draw = ImGui::GetWindowDrawList();
    BbGrimoireArt::SetMasterAlpha(1.0f);
    // When the floating Character Picker dropdown is open, render the entire Grimoire beneath it
    // non-interactively so background slots/Invite/Access buttons never hover or click through!
    const bool has_picker_entries = !g.save_slots.empty() || BbGameMenu::CanCreateTitleCharacter();
    const bool picker_modal = interactive && g.char_picker_open && g.tab == Tab::Lobby &&
                              lobby.menu && !lobby.playing && has_picker_entries;
    g.render_only = !interactive || picker_modal;
    if (interactive) {
        g.items = 0;
        g.ids.clear();
        g.rects.clear();
        g.pointed = -1;
        // Lightweight live auto-refresh every 3 s while Grimoire is open (~75 B/s UDP).
        const double now_t = ImGui::GetTime();
        if (!g.closing && lobby.signed_in && (now_t - g.last_auto_refresh_at) >= 3.0) {
            g.last_auto_refresh_at = now_t;
            bbcoop_lobby_request(BBCOOP_TEAM_REFRESH, "0");
        }
    }

    // 1. Open Grimoire Book Background Canvas (Loading Screen aesthetic!)
    const bool over_game = (lobby.menu && lobby.playing);
    DrawOpenGrimoireCanvas(draw, l, over_game);

    // 2. Unified Header Bar (Title + 5 Tabs + Live Connection Pill + Curled Underline)
    DrawHeader(draw, l, lobby, font);

    // 3. Active Tab Content inside the Open Grimoire Pages (with gentle page-turn glide!)
    if (interactive && !picker_modal && bbcoop_team_world_list_asked() && CanPickWorld(lobby)) {
        SwitchTab(Tab::World, lobby);
    }
    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, std::clamp(clamped_alpha * tab_alpha, 0.004f, 1.0f));
    switch (g.tab) {
    case Tab::Lobby:   DrawTabLobby(draw, tab_l, lobby, font); break;
    case Tab::Friends: DrawTabFriends(draw, tab_l, lobby, font); break;
    case Tab::World:   DrawTabWorld(draw, tab_l, lobby, font); break;
    case Tab::Duels:   DrawTabDuels(draw, tab_l, lobby, font); break;
    case Tab::Rules:   DrawTabRules(draw, tab_l, lobby, font); break;
    default:           DrawTabLobby(draw, tab_l, lobby, font); break;
    }
    ImGui::PopStyleVar();

    // 4. Bottom Action Bar & Footer Key Legend
    DrawFooterActions(draw, l, lobby, font, in_world);

    // 5. Floating Title-Screen Character Picker dropdown (modal: drawn last, absorbs all clicks)
    const bool show_picker = interactive && g.char_picker_open && g.tab == Tab::Lobby &&
                             lobby.menu && !lobby.playing && has_picker_entries;
    if (show_picker) {
        const bool opened_this_frame = !picker_modal;
        draw->AddRectFilled(ImVec2(0.0f, 0.0f), l.display, ColRgba(6, 6, 8, 115));
        g.render_only = opened_this_frame;

        const float sc = l.scale;
        const float row_h = l.S(46.0f);
        const float pad = l.S(8.0f);
        const int n_rows = int(g.save_slots.size());
        const bool can_create_char = BbGameMenu::CanCreateTitleCharacter();
        const bool slots_full = (g.save_slots.size() >= 10);
        const bool show_create_row = (can_create_char || slots_full);
        const float sep_h = (n_rows > 0 && show_create_row) ? l.S(10.0f) : 0.0f;
        const float pop_h = float(n_rows + (show_create_row ? 1 : 0)) * row_h + sep_h + 2.0f * pad;
        const float px0 = g.char_picker_anchor.x;
        const float px1 = px0 + std::max(g.char_picker_w, l.S(390.0f));
        const float py1 = g.char_picker_anchor.y - l.S(6.0f);
        const float py0 = std::max(l.content_top + l.S(8.0f), py1 - pop_h);

        draw->AddRectFilled(ImVec2(px0, py0), ImVec2(px1, py1), ColRgba(16, 15, 18, 246));
        if (!DrawNineSlice(draw, Piece::GothicCard, ImVec2(px0, py0), ImVec2(px1, py1), 22.0f, l.S(18.0f), 0.98f)) {
            draw->AddRect(ImVec2(px0, py0), ImVec2(px1, py1), ColGold(0.80f), 0.0f, 0, 1.2f);
        }
        draw->AddRect(ImVec2(px0 + 1.0f, py0 + 1.0f), ImVec2(px1 - 1.0f, py1 - 1.0f),
                      ColGold(0.55f), 0.0f, 0, 1.0f);

        for (int i = 0; i < n_rows; ++i) {
            const auto& s = g.save_slots[static_cast<size_t>(i)];
            const float ry = py0 + pad + float(i) * row_h;
            const bool sel = (s.slot == g.selected_slot);
            char lbl[128];
            std::snprintf(lbl, sizeof(lbl), "%s   ·   BL %u   ·   %s",
                          s.name.c_str(), s.level, FormatPlaytime(s.playtime_sec).c_str());
            char bid[32];
            std::snprintf(bid, sizeof(bid), "char_slot_%d", s.slot);
            if (GrimoireButton(draw, bid, lbl, sel ? Piece::IconLampLit : Piece::IconHuntersMark,
                               ImVec2(px0 + pad, ry), ImVec2((px1 - px0) - 2.0f * pad, row_h - l.S(4.0f)),
                               sc, font, 16.5f, true, sel, BbUiSfx::Sound::Select)) {
                g.selected_slot = s.slot;
                BbGameMenu::SetSelectedSaveSlot(s.slot);
                g.char_picker_open = false;
                g.focus_id = "char_picker_btn";
                if (g.title_ready_armed && lobby.in_team && !lobby.leader && !lobby.started) {
                    SendTitleReady(s);
                }
            }
        }
        if (show_create_row) {
            float cy = py0 + pad + float(n_rows) * row_h;
            if (n_rows > 0) {
                draw->AddLine(ImVec2(px0 + pad + l.S(8.0f), cy + l.S(3.0f)),
                              ImVec2(px1 - pad - l.S(8.0f), cy + l.S(3.0f)), ColGold(0.38f), 1.0f);
                cy += sep_h;
            }
            const char* create_lbl = slots_full ? T("Max 10 Characters Reached", "Максимум 10 персонажей")
                                                : T("+ Create New Character", "+ Создать нового охотника");
            if (GrimoireButton(draw, "char_create_new", create_lbl, Piece::IconBeckoning,
                               ImVec2(px0 + pad, cy), ImVec2((px1 - px0) - 2.0f * pad, row_h - l.S(4.0f)),
                               sc, font, 16.5f, can_create_char, false, BbUiSfx::Sound::Confirm)) {
                g.char_picker_open = false;
                if (BbGameMenu::RequestTitleCreateCharacter()) {
                    RequestClose();
                }
            }
        }
        // Close dropdown on click outside its rect (including clicking the trigger button again)
        if (!opened_this_frame && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            const ImVec2 mp = ImGui::GetIO().MousePos;
            const bool in_pop = (mp.x >= px0 && mp.x <= px1 && mp.y >= py0 && mp.y <= py1);
            if (!in_pop) {
                g.char_picker_open = false;
                g.focus_id = "char_picker_btn";
                BbUiSfx::Play(BbUiSfx::Sound::Cancel);
            }
        }
    }

    g.render_only = false;
    if (interactive) {
        SettleFocus();
    }
    ImGui::End();
    ImGui::PopStyleVar(3);
    ImGui::PopStyleColor();
}

} // namespace

void OnOpen() {
    g.fresh = true;
    g.mouse_active = true;
    g.tab = Tab::Lobby;
    g.open_anim = 0.0f;
    g.close_anim = 0.0f;
    g.closing = false;
    g.render_only = false;
    g_animating_out.store(false, std::memory_order_release);
    g.tab_anim = 1.0f;
    g.invite_inline_open = false;
    g.focus_invite_next = false;
    g.focus_code_next = false;
    g.online_scroll = 0;
    g.invite_scroll = 0;
    g.friend_scroll = 0;
    g.req_scroll = 0;
    g.search_scroll = 0;
    g.world_scroll = 0;
    g.world_moved = false;
    g.forget_armed.clear();
    g.reset_armed.clear();
    g.removing_friend.clear();
    g.prev_focus_id.clear();
    g.char_picker_open = false;
    g.title_launch_fired = false;
    g.last_auto_refresh_at = ImGui::GetTime();
    bbcoop_lobby_request(BBCOOP_TEAM_REFRESH, "0");
    RefreshSaveSlots();
    LoadConnectionBadge();
}

void OnClose() {
    g.any_typing = false;
    g.invite_inline_open = false;
    g.char_picker_open = false;
    g.prev_focus_id.clear();
    if (g.has_snapshot) {
        if (!g.closing) {
            g.closing = true;
            g.close_anim = 0.0f;
        }
        g_animating_out.store(true, std::memory_order_release);
    } else {
        g.closing = false;
        g_animating_out.store(false, std::memory_order_release);
    }
}

void RequestClose() {
    if (g_has_snapshot_atomic.load(std::memory_order_acquire)) {
        g_animating_out.store(true, std::memory_order_release);
    }
    bbcoop_team_menu(0);
}

void RequestCancelPreHunt() {
    if (g_has_snapshot_atomic.load(std::memory_order_acquire)) {
        g_animating_out.store(true, std::memory_order_release);
    }
    bbcoop_team_choose(BBCOOP_TEAM_GO_CANCEL);
}

void SuppressNextOpenSfx() {
    g_suppress_open_sfx.store(true, std::memory_order_release);
}

bool ConsumeSuppressOpenSfx() {
    return g_suppress_open_sfx.exchange(false, std::memory_order_acq_rel);
}

bool IsAnimatingOut() {
    return g_animating_out.load(std::memory_order_acquire);
}

int SelectedSaveSlot() {
    return g.selected_slot;
}

void OnCharacterCreated(int new_slot) {
    g_created_char_slot.store(new_slot, std::memory_order_release);
    g_created_char_notify.store(true, std::memory_order_release);
}

void Draw(const bbcoop_lobby& lobby, ImFont* menu_font, float /*base_scale*/, bool in_world) {
    if (!g.conn_loaded) {
        LoadConnectionBadge();
    }
    if (g_created_char_notify.exchange(false, std::memory_order_acq_rel)) {
        const int created_slot = g_created_char_slot.load(std::memory_order_acquire);
        RefreshSaveSlots();
        if (created_slot >= 0) {
            g.selected_slot = created_slot;
            BbGameMenu::SetSelectedSaveSlot(created_slot);
        }
        if (const BbGameMenu::SaveSlotInfo* s = SelectedSlotInfo()) {
            char msg[128];
            std::snprintf(msg, sizeof(msg), T("Hunter created: %s", "Охотник создан: %s"), s->name.c_str());
            BbOverlay::ShowToast(msg, 2.8f);
            if (g.title_ready_armed && lobby.in_team && !lobby.leader && !lobby.started) {
                SendTitleReady(*s);
            }
        }
    }
    g.closing = false;
    g_animating_out.store(false, std::memory_order_release);
    g.last_lobby = lobby;
    g.last_in_world = in_world;
    g.has_snapshot = true;
    g_has_snapshot_atomic.store(true, std::memory_order_release);

    const float dt = std::clamp(ImGui::GetIO().DeltaTime, 0.0005f, 0.05f);
    g.open_anim = std::min(1.0f, g.open_anim + dt / kOpenDuration);
    g.tab_anim = std::min(1.0f, g.tab_anim + dt / kTabDuration);

    ImFont* font = menu_font ? menu_font : ImGui::GetFont();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float sc = std::clamp(std::min(display.x / 1920.0f, display.y / 1080.0f), 0.45f, 2.5f);

    // Track keyboard/gamepad directional navigation & mouse handoff
    const auto pressed_any = [](std::initializer_list<ImGuiKey> keys) {
        for (const ImGuiKey k : keys) {
            if (ImGui::IsKeyPressed(k, true)) return true;
        }
        return false;
    };
    using BbMenuFocus::Dir;
    g.move = pressed_any({ImGuiKey_UpArrow, ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadLStickUp})       ? Dir::Up
             : pressed_any({ImGuiKey_DownArrow, ImGuiKey_GamepadDpadDown, ImGuiKey_GamepadLStickDown}) ? Dir::Down
             : pressed_any({ImGuiKey_LeftArrow, ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadLStickLeft}) ? Dir::Left
             : pressed_any({ImGuiKey_RightArrow, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickRight})
                 ? Dir::Right
             : pressed_any({ImGuiKey_Tab}) ? Dir::Next
                                           : Dir::None;
    if (g.move != Dir::None) {
        g.mouse_active = false;
    } else if (ImGui::GetIO().MouseDelta.x != 0.0f || ImGui::GetIO().MouseDelta.y != 0.0f ||
               ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        g.mouse_active = true;
    }
    g.activate = ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) ||
                 ImGui::IsKeyPressed(ImGuiKey_Space, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false);

    const bool was_typing = g.any_typing;
    g.any_typing = false;
    if (was_typing) {
        g.move = Dir::None;
        g.activate = false;
    }

    // L1 / R1 gamepad tab switching (disabled while character picker modal is open)
    if (!was_typing && !g.char_picker_open) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false)) {
            int next = (int(g.tab) + int(Tab::Count) - 1) % int(Tab::Count);
            if (!lobby.signed_in && (next == int(Tab::Friends) || next == int(Tab::World) || next == int(Tab::Duels))) {
                next = int(Tab::Lobby);
            }
            SwitchTab(Tab(next), lobby);
        } else if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false)) {
            int next = (int(g.tab) + 1) % int(Tab::Count);
            if (!lobby.signed_in && (next == int(Tab::Friends) || next == int(Tab::World) || next == int(Tab::Duels))) {
                next = int(Tab::Rules);
            }
            SwitchTab(Tab(next), lobby);
        }
    }

    SyncRememberedWorld(lobby);
    if (!lobby.in_team || lobby.playing) {
        g.title_ready_armed = false;
    }
    // Auto-launch ready members the instant the Leader starts the hunt from Title-Screen Multiplayer!
    bool self_ready_in_lobby = g.title_ready_armed;
    if (lobby.in_team && !self_ready_in_lobby) {
        for (int i = 0; i < lobby.member_count; ++i) {
            if (std::strcmp(lobby.members[i].id, lobby.me) == 0 && lobby.members[i].ready != 0) {
                self_ready_in_lobby = true;
                break;
            }
        }
    }
    if (lobby.menu && !lobby.playing && lobby.in_team && !lobby.leader && lobby.started &&
        self_ready_in_lobby && !g.title_launch_fired) {
        TriggerTitleLaunch("join");
    }

    // Esc / Circle / RMB: close character picker or inline invite box first, or return to Lobby tab, or close menu!
    // Never early-return without drawing: render this frame non-interactively so there is zero
    // 1-frame empty gap before DrawClosing() takes over on the next frame.
    bool closing_now = false;
    if (!was_typing &&
        (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
         ImGui::IsMouseClicked(ImGuiMouseButton_Right))) {
        if (g.char_picker_open) {
            g.char_picker_open = false;
            BbUiSfx::Play(BbUiSfx::Sound::Cancel);
        } else if (g.invite_inline_open) {
            g.invite_inline_open = false;
            BbUiSfx::Play(BbUiSfx::Sound::Cancel);
        } else if (g.tab != Tab::Lobby) {
            SwitchTab(Tab::Lobby, lobby);
            BbUiSfx::Play(BbUiSfx::Sound::Cancel);
        } else if (lobby.menu) {
            RequestClose();
            closing_now = true;
        } else {
            RequestCancelPreHunt();
            closing_now = true;
        }
    }

    // Automatic focus jump to Primary action on fresh open or joining a team
    if (lobby.in_team && !g.was_in_team) {
        g.fresh = true;
    }
    g.was_in_team = (lobby.in_team != 0);
    if (g.fresh) {
        g.fresh = false;
        const bool title_primary_ready = (lobby.menu && !lobby.playing && SelectedSlotInfo() != nullptr);
        const bool ingame_primary_ready = (lobby.menu && lobby.playing && (!lobby.in_team || !lobby.in_hunt));
        g.focus_id = (!lobby.menu || title_primary_ready || ingame_primary_ready) ? "act_primary" : "act_close";
    }

    // Bloodborne-authentic entrance: gently glides upward (+24 px -> 0) while fading in (0 -> 1)
    const float open_e = EaseOutCubic(g.open_anim);
    const float tab_e = EaseOutCubic(g.tab_anim);
    const float book_off_y = (1.0f - open_e) * 24.0f * sc;
    const float tab_off_y = (1.0f - tab_e) * 10.0f * sc;
    const float tab_alpha = 0.25f + 0.75f * tab_e;

    DrawGrimoireContents(lobby, font, in_world, open_e, book_off_y, tab_off_y, tab_alpha, !closing_now);
}

void DrawClosing(ImFont* menu_font, float /*base_scale*/) {
    if (!g.has_snapshot) {
        g.closing = false;
        g_animating_out.store(false, std::memory_order_release);
        return;
    }
    if (!g.closing) {
        if (!g_animating_out.load(std::memory_order_acquire)) {
            return;
        }
        g.closing = true;
        g.close_anim = 0.0f;
    }
    const float dt = std::clamp(ImGui::GetIO().DeltaTime, 0.0005f, 0.05f);
    g.close_anim += dt / kCloseDuration;
    if (g.close_anim >= 1.0f) {
        g.closing = false;
        g.close_anim = 1.0f;
        g_animating_out.store(false, std::memory_order_release);
        return;
    }
    ImFont* font = menu_font ? menu_font : ImGui::GetFont();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    const float sc = std::clamp(std::min(display.x / 1920.0f, display.y / 1080.0f), 0.45f, 2.5f);
    const float e = EaseInOutQuad(g.close_anim);
    const float alpha = 1.0f - e;
    // Glides gently upward (-20 px) as it dissolves out, matching Bloodborne's Scaleform menu exit!
    const float off_y = -e * 20.0f * sc;
    g.move = BbMenuFocus::Dir::None;
    g.activate = false;
    DrawGrimoireContents(g.last_lobby, font, g.last_in_world, alpha, off_y, 0.0f, 1.0f, false);
}

namespace {
float g_sync_open_anim = 1.0f;
} // namespace

void OnHuntSyncOpen() {
    g_sync_open_anim = 0.0f;
}

void DrawHuntSyncScreen(const bbcoop_team_load& load, const bbcoop_lobby& lobby, ImFont* menu_font,
                        DrawHpBarFn draw_hp_bar, DrawLogoFn draw_logo, DrawRuneFn draw_rune) {
    ImFont* font = menu_font ? menu_font : ImGui::GetFont();
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImDrawList* draw = ImGui::GetForegroundDrawList();

    // Always cover the entire viewport opaquely so zero uninitialized loading frames leak through
    // underneath while Bloodborne streams the co-op map/session.
    draw->AddRectFilled(ImVec2(0.0f, 0.0f), display, IM_COL32(5, 4, 4, 255));

    const float dt = std::clamp(ImGui::GetIO().DeltaTime, 0.0005f, 0.05f);
    if (g_sync_open_anim < 1.0f) {
        g_sync_open_anim = std::min(1.0f, g_sync_open_anim + dt / 0.22f);
    }
    const float fade = EaseOutCubic(g_sync_open_anim);
    const float sc_raw = std::clamp(std::min(display.x / 1920.0f, display.y / 1080.0f), 0.45f, 2.5f);
    const float off_y = (1.0f - fade) * 18.0f * sc_raw;

    const GrimoireLayout l = BbGrimoireArt::ComputeLayout(display, off_y);
    const float sc = l.scale;
    const float fr = FontRatio(sc);
    const float mid = display.x * 0.5f;

    BbGrimoireArt::SetMasterAlpha(fade);

    // 1. Exact Open Grimoire Book spread (same weathered dark pages, leather rims, and stone wall
    //    as our Multiplayer menu, without the corner loading mark).
    DrawOpenGrimoireCanvas(draw, l, false);

    // Helper for crisp shadow-backed centered text respecting master alpha.
    const auto draw_centered = [&](const char* s, float px, float cx, float y, ImU32 col) {
        ImGui::PushFont(font, px * fr);
        const ImVec2 sz = ImGui::CalcTextSize(s);
        const float tx = std::floor(cx - sz.x * 0.5f);
        draw->AddText(ImVec2(tx + l.S(2.0f), y + l.S(2.0f)), ColRgba(0, 0, 0, 210), s);
        draw->AddText(ImVec2(tx, y), col, s);
        ImGui::PopFont();
    };

    // 2. Top Spread Header: Bloodborne wordmark + "The Hunt Begins" + active Co-op World + curled rule
    const float logo_y = l.book_p0.y + l.S(48.0f);
    float title_y = logo_y + l.S(12.0f);
    if (draw_logo) {
        const float lw = l.S(460.0f);
        const float lh = lw * 0.23f; // native Bloodborne wordmark aspect ratio
        if (draw_logo(draw, ImVec2(mid - lw * 0.5f, logo_y), ImVec2(mid + lw * 0.5f, logo_y + lh), 0.90f * fade)) {
            title_y = logo_y + lh + l.S(12.0f);
        }
    }

    draw_centered(T("The Hunt Begins", "Охота начинается"), 34.0f, mid, title_y, ColGold(1.0f));

    const int count = std::clamp(load.count, 1, static_cast<int>(BBCOOP_LOBBY_TEAM));
    const bbcoop_lobby_world* active_world =
        (lobby.world >= 0 && lobby.world < lobby.world_count) ? &lobby.worlds[lobby.world] : nullptr;
    char sub_line[160];
    if (active_world && active_world->name[0] != '\0') {
        std::snprintf(sub_line, sizeof(sub_line), "%s  ·  %d %s", active_world->name, count,
                      count == 1 ? T("Hunter", "охотник") : T("Hunters", "охотников"));
    } else {
        std::snprintf(sub_line, sizeof(sub_line), "%s  ·  %d %s",
                      T("Shared Hunt", "Совместная охота"), count,
                      count == 1 ? T("Hunter", "охотник") : T("Hunters", "охотников"));
    }
    const float sub_y = title_y + l.S(44.0f);
    draw_centered(sub_line, 18.0f, mid, sub_y, ColPlain(0.86f));

    // Curled silver title underline + Bath Messengers matching the Multiplayer Grimoire
    const float rule_y = sub_y + l.S(36.0f);
    DrawMessengers(draw, count, l.inner_x1 - l.S(10.0f), rule_y - l.S(48.0f), l.S(46.0f), 0.94f);
    DrawTitleUnderline(draw, l.inner_x0, l.inner_x1 - l.S(6.0f), rule_y, sc, 0.92f);

    // 3. Center Showcase: 1..5 Native Grimoire Hunter Sync Cards across the book spread
    const float inner_w = l.inner_x1 - l.inner_x0;
    const float gap = l.S(count >= 5 ? 18.0f : 26.0f);
    const float max_card_w = l.S(276.0f);
    const float card_w = std::min(max_card_w, (inner_w - gap * float(count - 1)) / float(count));
    const float cards_top = rule_y + l.S(34.0f);
    const float footer_top = l.book_p1.y - l.S(126.0f);
    const float card_h = std::clamp(footer_top - cards_top - l.S(28.0f), l.S(310.0f), l.S(410.0f));
    const float y0 = cards_top + ((footer_top - cards_top - l.S(20.0f)) - card_h) * 0.5f;
    const float total_cards_w = card_w * float(count) + gap * float(count - 1);
    const float x_start = mid - total_cards_w * 0.5f;

    const auto stage_text = [](int stage) -> const char* {
        switch (stage) {
        case BBCOOP_LOAD_READY:   return T("Ready", "Готов");
        case BBCOOP_LOAD_JOINING: return T("Joining the hunt", "Присоединяется");
        case BBCOOP_LOAD_LOADING: return T("Loading world", "Загрузка мира");
        default:                  return T("Waiting", "Ожидание");
        }
    };

    const float pulse = 0.5f + 0.5f * std::sin(float(ImGui::GetTime()) * 3.2f);
    for (int i = 0; i < load.count && i < BBCOOP_LOBBY_TEAM; ++i) {
        const bbcoop_team_load_row& row = load.rows[i];
        const float x0 = x_start + float(i) * (card_w + gap);
        const float x1 = x0 + card_w;
        const float y1 = y0 + card_h;
        const float cx = (x0 + x1) * 0.5f;
        const bool ready = (row.stage == BBCOOP_LOAD_READY);
        const bool is_host = (i == 0);
        const bool is_self = (row.self != 0);

        // Native dark parchment card + GothicCard 9-slice frame
        draw->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1),
                            ready ? ColRgba(26, 23, 18, 224) : ColRgba(17, 17, 20, 218));
        if (!DrawNineSlice(draw, Piece::GothicCard, ImVec2(x0, y0), ImVec2(x1, y1), 24.0f, l.S(22.0f),
                           ready ? 0.96f : 0.84f)) {
            draw->AddRect(ImVec2(x0, y0), ImVec2(x1, y1),
                          ready ? ColGold(0.75f) : ColRgba(140, 134, 120, 140), 0.0f, 0, 1.0f);
        }
        if (ready || is_self) {
            draw->AddRect(ImVec2(x0 + 1.0f, y0 + 1.0f), ImVec2(x1 - 1.0f, y1 - 1.0f),
                          ready ? ColGold(0.72f) : ColRgba(208, 182, 126, 110), 0.0f, 0, l.S(1.4f));
        }
        if (ready) {
            // Warm golden flare along the top crest of ready hunter cards
            DrawPiece(draw, Piece::GoldFlare, ImVec2(x0 + l.S(10.0f), y0 - l.S(6.0f)),
                      ImVec2(x1 - l.S(10.0f), y0 + l.S(28.0f)), 0.78f);
        }

        // Top-right corner Ready lamp icon (native common.tpf.dcx)
        if (ready) {
            const float bs = l.S(30.0f);
            DrawPiece(draw, Piece::AmberGlow, ImVec2(x1 - bs - l.S(14.0f), y0 + l.S(10.0f)),
                      ImVec2(x1 - l.S(6.0f), y0 + bs + l.S(18.0f)), 0.65f);
            DrawPiece(draw, Piece::IconLampLit, ImVec2(x1 - bs - l.S(10.0f), y0 + l.S(14.0f)),
                      ImVec2(x1 - l.S(10.0f), y0 + bs + l.S(14.0f)), 0.96f);
        }

        // Role badge at top-left ("HOST" / "YOU")
        if (is_host || is_self) {
            const char* tag = is_host ? T("HOST", "ХОСТ") : T("YOU", "ВЫ");
            ImGui::PushFont(font, 13.0f * fr);
            draw->AddText(ImVec2(x0 + l.S(16.0f), y0 + l.S(14.0f)),
                          is_host ? ColGold(0.92f) : ColPlain(0.76f), tag);
            ImGui::PopFont();
        }

        // Medallion slot + Caryll Rune (or native Bell icon fallback)
        const float med = l.S(104.0f);
        const float my = y0 + l.S(44.0f);
        if (ready) {
            const float gpad = l.S(18.0f);
            DrawPiece(draw, Piece::AmberGlow, ImVec2(cx - med * 0.5f - gpad, my - gpad),
                      ImVec2(cx + med * 0.5f + gpad, my + med + gpad), 0.50f + 0.15f * pulse);
        }
        DrawNineSlice(draw, ready ? Piece::SlotSel : Piece::SlotBg,
                      ImVec2(cx - med * 0.5f, my), ImVec2(cx + med * 0.5f, my + med), 18.0f, l.S(16.0f),
                      ready ? 0.98f : 0.88f);
        const float icon_s = med * 0.64f;
        const ImVec2 ip0(cx - icon_s * 0.5f, my + (med - icon_s) * 0.5f);
        const ImVec2 ip1(cx + icon_s * 0.5f, my + (med + icon_s) * 0.5f);
        const float icon_alpha = (row.stage == BBCOOP_LOAD_WAITING) ? 0.45f : 0.96f;
        if (!draw_rune || !draw_rune(draw, i, ip0, ip1, icon_alpha * fade)) {
            DrawPiece(draw, is_host ? Piece::IconBeckoning : Piece::IconResonant, ip0, ip1, icon_alpha);
        }

        // Hunter Name
        ImGui::PushFont(font, 25.0f * fr);
        const std::string fit_name = FitText(row.name[0] ? row.name : T("Hunter", "Охотник"), card_w - l.S(28.0f));
        ImGui::PopFont();
        draw_centered(fit_name.c_str(), 25.0f, cx, my + med + l.S(18.0f),
                      ready ? ColBright(1.0f) : ColPlain(0.95f));

        // Stage subtitle
        const ImU32 st_col = ready                             ? ColReady(1.0f)
                             : row.stage == BBCOOP_LOAD_WAITING ? ColDim(0.88f)
                                                                : ColGold(0.94f);
        draw_centered(stage_text(row.stage), 18.5f, cx, my + med + l.S(54.0f), st_col);

        // Native Bloodborne HP Gauge progress bar + crisp percentage
        const float bar_w = card_w - l.S(48.0f);
        const float bar_h = l.S(16.0f);
        const float bx = cx - bar_w * 0.5f;
        const float by = y1 - l.S(76.0f);
        const int pct = std::clamp(row.percent, 0, 100);
        const float fill = float(pct) / 100.0f;
        if (!draw_hp_bar || !draw_hp_bar(draw, ImVec2(bx, by), bar_w, bar_h, fill, fade)) {
            draw->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bar_w, by + bar_h), ColRgba(28, 22, 18, 235));
            draw->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bar_w * fill, by + bar_h),
                                ready ? ColRgba(168, 46, 36, 255) : ColGold(0.92f));
            draw->AddRect(ImVec2(bx, by), ImVec2(bx + bar_w, by + bar_h), ColRgba(130, 118, 96, 170));
        }

        char pbuf[16];
        std::snprintf(pbuf, sizeof(pbuf), "%d%%", pct);
        draw_centered(pbuf, 18.5f, cx, by + bar_h + l.S(10.0f), ready ? ColGold(0.96f) : ColPlain(0.84f));

        // Filigree micro-divider near bottom of card
        DrawDivider(draw, x0 + l.S(26.0f), x1 - l.S(26.0f), y1 - l.S(20.0f), l.S(12.0f), 0.52f);
    }

    // 4. Bottom Spread Footer: filigree divider + synchronization message
    const float div_w = std::min(l.S(640.0f), inner_w * 0.60f);
    DrawDivider(draw, mid - div_w * 0.5f, mid + div_w * 0.5f, footer_top + l.S(8.0f), l.S(18.0f), 0.78f);

    const char* wait_msg = T("The hunt opens for everyone once all hunters are ready",
                             "Охота откроется для всех одновременно, когда все охотники будут готовы");
    draw_centered(wait_msg, 19.5f, mid, footer_top + l.S(42.0f), ColPlain(0.76f + 0.16f * pulse));

    BbGrimoireArt::SetMasterAlpha(1.0f);
}

} // namespace BbGrimoireLobby

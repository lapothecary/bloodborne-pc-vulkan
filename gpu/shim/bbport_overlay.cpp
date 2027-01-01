// SPDX-License-Identifier: GPL-2.0-or-later
// ImGui overlay host: lifecycle, embedded font, tab bar dispatch, TextPrompt, HandleEvent, Render & RenderBootBake.
#include "bb_overlay_internal.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include <SDL3/SDL.h>
#include "../bbcoop_api.h"
#include "bbport_chalice_catalog.h"
#include "bbport_cheats.h"
#include "bbport_coop_hud.h"
#include "bbport_frame_rate.h"
#include "bbport_frame_trace.h"
#include "bbport_game_menu.h"
#include "bbport_guest_hooks.h"
#include "bbport_item_spawner.h"
#include "bbport_lamp_bonfire.h"
#include "bbport_respec.h"
#include "bbport_settings.h"
#include "bbport_system_info.h"
#include "bbport_toggles.h"
#include "bbport_ui_sfx.h"
#include "coop_ui/bbport_god_menu_grimoire.h"
#include "coop_ui/bbport_grimoire_art.h"
#include "sdl_window.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_vulkan.h"
#include "vulkan/instance.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "../../dantelion_gx/include/gx_adhoc_opt.h"

// DejaVu Sans (Cyrillic), embedded (third_party/fonts, Bitstream Vera license).
#ifdef _WIN32
#define BB_FONT_SECTION ".section .rdata,\"dr\"\n"
#define BB_FONT_HIDDEN(name) ""
#define BB_FONT_END ".text\n"
#else
#define BB_FONT_SECTION ".section .rodata\n"
#define BB_FONT_HIDDEN(name) ".hidden " name "\n"
#define BB_FONT_END ".previous\n"
#endif
asm(BB_FONT_SECTION
    ".balign 16\n"
    BB_FONT_HIDDEN("bb_font_ttf")
    ".global bb_font_ttf\n"
    "bb_font_ttf:\n"
    ".incbin \"" BB_FONT_PATH "\"\n"
    BB_FONT_HIDDEN("bb_font_ttf_end")
    ".global bb_font_ttf_end\n"
    "bb_font_ttf_end:\n"
    BB_FONT_END);
extern "C" const unsigned char bb_font_ttf[];
extern "C" const unsigned char bb_font_ttf_end[];

namespace BbOverlay {
namespace Detail {


std::mutex imgui_mutex; // the ImGui context: window thread (input) and present thread
bool initialized = false;
std::atomic<bool> menu_open{false};
std::atomic<bool> reset_hud_avg{false};
bool l3_down = false, r3_down = false;
bool dirty = false; // settings changed while open: auto-saved on idle & saved on close
long long last_dirty_ns = 0;
int restore_scroll_frames = 0;

long long SteadyNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void MarkDirty() {
    dirty = true;
    last_dirty_ns = SteadyNowNs();
}
std::atomic<int> rebinding_action{-1}; // >= 0 while waiting for a key/mouse/gamepad press to rebind
bool rebinding_is_pad = false;
long long rebind_started_ns = 0;
bool rebind_wait_initial_release = false;
int rebind_wheel_dir = 0; // +1 Wheel Up, -1 Wheel Down
std::vector<std::string> rebind_tokens;
float base_scale = 1.0f;
// The game's text dialog (ImeDialog, the character name), typed on the keyboard: drawn while it
// is open. In fullscreen the window title that showed it is not visible (issues #17, #19).
std::mutex prompt_mutex;
std::atomic<bool> prompt_active{false};
std::atomic<bool> overlay_want_text_input{false};
std::atomic<bool> prompt_sync_mouse{false};
int prompt_hovered_btn = -1;
std::atomic<bool> chalice_tab_select_once{false};
/// A module's line over the game (bbgpu_overlay_banner: BBSC's "joining the host" during its
/// loads, where the game itself shows a black screen).
std::mutex banner_mutex;
std::string banner_text;
std::atomic<bool> banner_active{false};
std::mutex toast_mutex;
std::string toast_text;
std::atomic<long long> toast_until_ns{0};
std::string prompt_title, prompt_text;

bool ToastActiveNow() {
    const long long until = toast_until_ns.load(std::memory_order_relaxed);
    if (until <= 0) {
        return false;
    }
    const long long now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count();
    return now < until;
}

// Bottom-left shader compilation indicator (startup WarmUp, background Auto-Bake,
// and runtime async pipeline compilation bursts). Driven lock-free from BbStats atomics
// and updated strictly on the present thread.
struct ShaderCompilePillState {
    bool showing = false;
    std::uint32_t last_done = 0;
    std::uint32_t last_total = 0;
    std::uint32_t async_batch_base = 0;
    std::uint32_t async_last_sub = 0;
    std::uint32_t async_last_cmp = 0;
    long long async_burst_start_ns = 0;
    long long async_last_progress_ns = 0;
    long long fade_until_ns = 0;
};
std::mutex compile_pill_mutex;
ShaderCompilePillState compile_pill{};

bool PollShaderCompilePill(long long now_ns, std::uint32_t& out_done, std::uint32_t& out_total,
                           float& out_alpha) {
    std::scoped_lock lock{compile_pill_mutex};
    bool active_now = false;
    std::uint32_t cur_done = 0;
    std::uint32_t cur_total = 0;

    // 1. Startup PSO/shader prewarm (WarmUp on bb:PsoPrewarm)
    if (BbStats::shader_prewarm_active.load(std::memory_order_acquire)) {
        const std::uint32_t t = BbStats::shader_prewarm_total.load(std::memory_order_relaxed);
        const std::uint32_t d =
            std::min(BbStats::shader_prewarm_done.load(std::memory_order_relaxed), t);
        if (t > 0u) {
            active_now = true;
            cur_done = d;
            cur_total = t;
        }
    }
    // 2. Background Auto-Baker (compiling remaining game shaders / recipe perms)
    if (!active_now && BbStats::shader_autobake_active.load(std::memory_order_acquire)) {
        const std::uint32_t t = BbStats::shader_autobake_total.load(std::memory_order_relaxed);
        const std::uint32_t d =
            std::min(BbStats::shader_autobake_done.load(std::memory_order_relaxed), t);
        if (t > 0u) {
            active_now = true;
            cur_done = d;
            cur_total = t;
        }
    }
    // 3. Runtime async PipelineCompiler bursts (only surface if >= 3 in-flight or active >= 120 ms;
    //    auto-expire after 15 s with zero progress so the pill can never stick permanently #100)
    {
        const std::uint32_t sub = BbStats::shader_async_submitted.load(std::memory_order_acquire);
        const std::uint32_t cmp = BbStats::shader_async_completed.load(std::memory_order_acquire);
        const std::uint32_t pending = (sub >= cmp) ? (sub - cmp) : 0u;
        if (pending == 0u) {
            if (compile_pill.async_burst_start_ns != 0) {
                if (!active_now && compile_pill.showing) {
                    const std::uint32_t bt = sub - compile_pill.async_batch_base;
                    if (bt > 0u) {
                        compile_pill.last_done = bt;
                        compile_pill.last_total = bt;
                    }
                }
                compile_pill.async_burst_start_ns = 0;
                compile_pill.async_last_progress_ns = 0;
            }
            compile_pill.async_batch_base = cmp;
            compile_pill.async_last_sub = sub;
            compile_pill.async_last_cmp = cmp;
        } else {
            if (compile_pill.async_burst_start_ns == 0) {
                compile_pill.async_burst_start_ns = now_ns;
                compile_pill.async_last_progress_ns = now_ns;
                compile_pill.async_last_sub = sub;
                compile_pill.async_last_cmp = cmp;
            } else if (sub != compile_pill.async_last_sub || cmp != compile_pill.async_last_cmp) {
                compile_pill.async_last_progress_ns = now_ns;
                compile_pill.async_last_sub = sub;
                compile_pill.async_last_cmp = cmp;
            }
            constexpr long long kAsyncStallTimeoutNs = 15'000'000'000LL;
            const bool stalled =
                (now_ns - compile_pill.async_last_progress_ns) >= kAsyncStallTimeoutNs;
            if (!active_now && !stalled) {
                const std::uint32_t batch_total = sub - compile_pill.async_batch_base;
                const std::uint32_t batch_done =
                    std::min(cmp - compile_pill.async_batch_base, batch_total);
                const bool long_enough =
                    (now_ns - compile_pill.async_burst_start_ns) >= 120'000'000LL;
                if (batch_total > 0u && (pending >= 3u || long_enough || compile_pill.showing)) {
                    active_now = true;
                    cur_done = batch_done;
                    cur_total = batch_total;
                }
            }
        }
    }

    constexpr long long kFadeNs = 450'000'000LL;
    if (active_now) {
        compile_pill.showing = true;
        compile_pill.last_done = cur_done;
        compile_pill.last_total = cur_total;
        compile_pill.fade_until_ns = 0;
        out_done = cur_done;
        out_total = cur_total;
        out_alpha = 1.0f;
        return true;
    }
    if (compile_pill.showing) {
        compile_pill.showing = false;
        compile_pill.last_done = compile_pill.last_total;
        compile_pill.fade_until_ns = now_ns + kFadeNs;
    }
    if (compile_pill.fade_until_ns > now_ns && compile_pill.last_total > 0u) {
        const float rem =
            float(double(compile_pill.fade_until_ns - now_ns) / double(kFadeNs));
        out_done = compile_pill.last_done;
        out_total = compile_pill.last_total;
        out_alpha = std::clamp(rem, 0.0f, 1.0f);
        return true;
    }
    compile_pill.fade_until_ns = 0;
    return false;
}

bool ShaderCompilePillActiveNow() {
    const long long now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
    std::uint32_t done = 0, total = 0;
    float alpha = 0.0f;
    return PollShaderCompilePill(now_ns, done, total, alpha);
}

// Present rate for the FPS counter (recorded right after vkQueuePresentKHR via NotePresent).
std::uint64_t last_present_ts_ns = 0;
float last_present_ms = 0.0f;
float frame_ms_avg = 0.0f;
double present_ms_sum_accum = 0.0;
double present_ms_sq_sum_accum = 0.0;
std::uint64_t present_ms_count_accum = 0;
std::array<float, 8192> log_frame_ms_buf{};
std::uint32_t log_frame_ms_cnt = 0;
float log_max_frame_ms = 0.0f;

float PixelDensity(SDL_WindowID id);

void PlayOverlaySfx(BbUiSfx::Sound sound) {
    if (BbSettings::Get().god_menu_theme.load(std::memory_order_relaxed) ==
        BbSettings::GodMenuThemeNative) {
        BbUiSfx::Play(sound);
    }
}

void SetOpen(bool value) {
    if (value && BbCoopHud::LoadingCover()) {
        return;
    }
    if (menu_open.exchange(value) == value) {
        return;
    }
    BbGodMenuGrimoire::OnOpenChanged(value);
    PlayOverlaySfx(value ? BbUiSfx::Sound::MenuOpen : BbUiSfx::Sound::MenuClose);
    // The system cursor shows over the menu (window.cpp); ImGui learns where it is now, not at
    // the next motion: mouse motion is not passed on while the menu is closed.
    if (value) {
        restore_scroll_frames = 2;
        if (prompt_active.load(std::memory_order_relaxed)) {
            chalice_tab_select_once.store(true, std::memory_order_relaxed);
        }
        if (SDL_Window* window = SDL_GetMouseFocus()) {
            float x = 0.0f, y = 0.0f;
            SDL_GetMouseState(&x, &y);
            const float density = PixelDensity(SDL_GetWindowID(window));
            ImGui::GetIO().AddMousePosEvent(x * density, y * density);
        }
    }
    if (!value) {
        rebinding_action.store(-1, std::memory_order_relaxed);
        rebinding_is_pad = false;
        BbCheats::SetCapturingFlyHotkey(false);
    }
    if (!value && dirty) {
        dirty = false;
        BbSettings::Save();
    }
}

ImGuiKey KeyFromSdl(SDL_Keycode key) {
    switch (key) {
    case SDLK_TAB: return ImGuiKey_Tab;
    case SDLK_LEFT: return ImGuiKey_LeftArrow;
    case SDLK_RIGHT: return ImGuiKey_RightArrow;
    case SDLK_UP: return ImGuiKey_UpArrow;
    case SDLK_DOWN: return ImGuiKey_DownArrow;
    case SDLK_PAGEUP: return ImGuiKey_PageUp;
    case SDLK_PAGEDOWN: return ImGuiKey_PageDown;
    case SDLK_HOME: return ImGuiKey_Home;
    case SDLK_END: return ImGuiKey_End;
    case SDLK_DELETE: return ImGuiKey_Delete;
    case SDLK_BACKSPACE: return ImGuiKey_Backspace;
    case SDLK_SPACE: return ImGuiKey_Space;
    case SDLK_RETURN: return ImGuiKey_Enter;
    case SDLK_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDLK_ESCAPE: return ImGuiKey_Escape;
    case SDLK_LCTRL: return ImGuiKey_LeftCtrl;
    case SDLK_RCTRL: return ImGuiKey_RightCtrl;
    case SDLK_LSHIFT: return ImGuiKey_LeftShift;
    case SDLK_RSHIFT: return ImGuiKey_RightShift;
    case SDLK_LALT: return ImGuiKey_LeftAlt;
    case SDLK_RALT: return ImGuiKey_RightAlt;
    case SDLK_Q: return ImGuiKey_Q;
    case SDLK_E: return ImGuiKey_E;
    case SDLK_W: return ImGuiKey_W;
    case SDLK_A: return ImGuiKey_A;
    case SDLK_S: return ImGuiKey_S;
    case SDLK_D: return ImGuiKey_D;
    case SDLK_C: return ImGuiKey_C;
    case SDLK_M: return ImGuiKey_M;
    case SDLK_F: return ImGuiKey_F;
    case SDLK_V: return ImGuiKey_V;
    case SDLK_Z: return ImGuiKey_Z;
    case SDLK_X: return ImGuiKey_X;
    case SDLK_EQUALS: return ImGuiKey_Equal;
    case SDLK_MINUS: return ImGuiKey_Minus;
    default: return ImGuiKey_None;
    }
}

ImGuiKey KeyFromGamepad(u8 button) {
    switch (button) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return ImGuiKey_GamepadFaceDown;
    case SDL_GAMEPAD_BUTTON_EAST: return ImGuiKey_GamepadFaceRight;
    case SDL_GAMEPAD_BUTTON_WEST: return ImGuiKey_GamepadFaceLeft;
    case SDL_GAMEPAD_BUTTON_NORTH: return ImGuiKey_GamepadFaceUp;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return ImGuiKey_GamepadR3;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return ImGuiKey_GamepadL3;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    case SDL_GAMEPAD_BUTTON_TOUCHPAD: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

float PixelDensity(SDL_WindowID id) {
    SDL_Window* window = SDL_GetWindowFromID(id);
    const float density = window ? SDL_GetWindowPixelDensity(window) : 1.0f;
    return density > 0.0f ? density : 1.0f;
}

// Marks the settings dirty when a widget changed them.

bool Checkbox(const char* label, std::atomic<bool>& value) {
    bool v = value.load();
    if (ImGui::Checkbox(label, &v)) {
        Store(value, v, true);
        return true;
    }
    return false;
}

bool Slider(const char* label, std::atomic<float>& value, float lo, float hi) {
    float v = value.load();
    if (ImGui::SliderFloat(label, &v, lo, hi, "%.2f")) {
        Store(value, v, true);
        return true;
    }
    return false;
}

void Hint(const char* text) {
    ImGui::SameLine();
    ImGui::TextDisabled("(?)");
    if (ImGui::BeginItemTooltip()) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
        ImGui::TextUnformatted(text);
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }
}

// God Menu dispatcher: renders either the Native (Open Grimoire Book) theme or Classic ImGui window.
void Menu() {
    auto& s = BbSettings::Get();
    static int last_active_tab = -1;
    static int pending_classic_tab = -1;
    static bool was_native_theme = false;

    const bool want_native_setting =
        s.god_menu_theme.load(std::memory_order_relaxed) == BbSettings::GodMenuThemeNative;
    if (want_native_setting && !BbGrimoireArt::IsReady() && BbCoopHud::IsArtPreloadInFlight()) {
        // Stage-1 background decode (~40 ms) is finishing right now (only reachable if Insert is
        // pressed within the first second of launch); wait 1-3 frames instead of flashing Classic
        // ImGui before snapping to the Open Grimoire Book.
        return;
    }
    const bool want_native = want_native_setting && BbGrimoireArt::IsReady();
    if (want_native) {
        if (!was_native_theme) {
            if (last_active_tab >= 0) {
                BbGodMenuGrimoire::SetActiveTab(last_active_tab);
            }
            BbGodMenuGrimoire::OnOpenChanged(true);
            was_native_theme = true;
        }
        BbGodMenuGrimoire::Callbacks cb{};
        cb.fps = frame_ms_avg > 0.0f ? 1000.0f / frame_ms_avg : 0.0f;
        cb.frame_ms = frame_ms_avg;
        cb.coop_active = bbcoop_active();
        cb.select_chalice_once = chalice_tab_select_once.exchange(false, std::memory_order_relaxed);
        cb.close_menu = []() { SetOpen(false); };
        cb.show_toast = [](const char* text, float dur) { ShowToast(text, dur); };
        cb.draw_settings_tab = []() {
            bool keep_open = true;
            DrawSettingsTabBody(keep_open);
            if (!keep_open) {
                SetOpen(false);
            }
        };
        cb.draw_chalices_tab = []() { DrawChaliceGlyphsTab(); };
        cb.draw_coop_tab = []() { BbCoopHud::DrawSettingsSection(dirty); };
        BbGodMenuGrimoire::Draw(cb);
        last_active_tab = BbGodMenuGrimoire::GetActiveTab();
        if (dirty && !ImGui::IsAnyMouseDown() && (SteadyNowNs() - last_dirty_ns) >= 350'000'000LL) {
            dirty = false;
            BbSettings::Save();
        }
        return;
    }
    if (was_native_theme) {
        pending_classic_tab = BbGodMenuGrimoire::GetActiveTab();
        was_native_theme = false;
    }

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    // Where it was moved & sized last (bbport.ini menu_pos / menu_size / menu_scroll), kept on screen.
    ImVec2 pos(viewport->WorkPos.x + 40.0f * base_scale, viewport->WorkPos.y + 40.0f * base_scale);
    if (s.menu_x >= -0.45f && s.menu_y >= -0.45f) {
        const float margin = 80.0f * base_scale;
        pos.x = viewport->WorkPos.x +
                std::clamp(s.menu_x * viewport->WorkSize.x, -margin * 2.0f,
                           std::max(viewport->WorkSize.x - margin, 0.0f));
        pos.y = viewport->WorkPos.y +
                std::clamp(s.menu_y * viewport->WorkSize.y, 0.0f,
                           std::max(viewport->WorkSize.y - margin, 0.0f));
    }
    ImVec2 target_size(620.0f * base_scale,
                       std::min(780.0f * base_scale, std::max(320.0f, viewport->WorkSize.y * 0.88f)));
    if (s.menu_w > 0.0f && s.menu_h > 0.0f && viewport->WorkSize.x > 0.0f &&
        viewport->WorkSize.y > 0.0f) {
        target_size.x = std::clamp(s.menu_w * viewport->WorkSize.x, 360.0f * base_scale,
                                   viewport->WorkSize.x);
        target_size.y = std::clamp(s.menu_h * viewport->WorkSize.y, 220.0f * base_scale,
                                   viewport->WorkSize.y);
    }
    ImGui::SetNextWindowPos(pos, ImGuiCond_Appearing);
    ImGui::SetNextWindowSize(target_size, ImGuiCond_Appearing);
    if (restore_scroll_frames > 0) {
        ImGui::SetNextWindowScroll(
            ImVec2(0.0f, std::max(0.0f, s.menu_scroll_y.load(std::memory_order_relaxed)) * base_scale));
    }
    bool keep_open = true;
    const std::string god_key = BbSettings::GetKeyBinding(BbSettings::KeyGodMenu);
    const std::string god_key_disp = god_key.empty() ? std::string("Insert") : god_key;
    char title_buf[192];
    std::snprintf(title_buf, sizeof(title_buf),
                  BbSettings::MenuText("Bloodborne - God Menu  (%s / L3+R3)###bbport_settings",
                                       "Bloodborne — God Menu  (%s / L3+R3)###bbport_settings"),
                  god_key_disp.c_str());
    if (!ImGui::Begin(title_buf, &keep_open, ImGuiWindowFlags_NoCollapse)) {
        ImGui::End();
        return;
    }
    // Moved or resized: remembered immediately (auto-flushed to bbport.ini once mouse releases).
    if (!ImGui::IsWindowAppearing() && viewport->WorkSize.x > 0.0f && viewport->WorkSize.y > 0.0f) {
        const ImVec2 at = ImGui::GetWindowPos();
        const float fx = (at.x - viewport->WorkPos.x) / viewport->WorkSize.x;
        const float fy = (at.y - viewport->WorkPos.y) / viewport->WorkSize.y;
        const float prev_x = s.menu_x.load(std::memory_order_relaxed);
        const float prev_y = s.menu_y.load(std::memory_order_relaxed);
        if ((prev_x < -0.45f && (std::abs(at.x - pos.x) >= 1.0f || std::abs(at.y - pos.y) >= 1.0f)) ||
            (prev_x >= -0.45f && (std::abs(fx - prev_x) * viewport->WorkSize.x >= 1.0f ||
                                  std::abs(fy - prev_y) * viewport->WorkSize.y >= 1.0f))) {
            s.menu_x = fx;
            s.menu_y = fy;
            MarkDirty();
        }
        const ImVec2 cur_sz = ImGui::GetWindowSize();
        const float fw = cur_sz.x / viewport->WorkSize.x;
        const float fh = cur_sz.y / viewport->WorkSize.y;
        const float prev_w = s.menu_w.load(std::memory_order_relaxed);
        const float prev_h = s.menu_h.load(std::memory_order_relaxed);
        if ((prev_w <= 0.0f && (std::abs(cur_sz.x - target_size.x) >= 2.0f ||
                                std::abs(cur_sz.y - target_size.y) >= 2.0f)) ||
            (prev_w > 0.0f && (std::abs(fw - prev_w) * viewport->WorkSize.x >= 2.0f ||
                               std::abs(fh - prev_h) * viewport->WorkSize.y >= 2.0f))) {
            s.menu_w = fw;
            s.menu_h = fh;
            MarkDirty();
        }
    }
    // Always readable, even when the rest of the menu is in Russian.
    static const char* languages[] = {"English", "Русский"};
    int language = s.menu_language == BbSettings::MenuLanguage::Russian ? 1 : 0;
    if (ImGui::Combo("Language", &language, languages, 2)) {
        s.menu_language =
            language == 1 ? BbSettings::MenuLanguage::Russian : BbSettings::MenuLanguage::English;
        s.menu_language_chosen = true;
        BbSettings::Save();
    }
    {
        static const char* themes_en[] = {"Classic (ImGui)", "Native (Grimoire)"};
        static const char* themes_ru[] = {"Классический (ImGui)", "Нативный (Гримуар)"};
        const char** theme_list =
            (s.menu_language == BbSettings::MenuLanguage::Russian) ? themes_ru : themes_en;
        int theme_idx =
            (s.god_menu_theme.load(std::memory_order_relaxed) == BbSettings::GodMenuThemeNative) ? 1 : 0;
        if (ImGui::Combo(BbSettings::MenuText("Menu Theme", "Стиль меню"), &theme_idx, theme_list, 2)) {
            s.god_menu_theme = (theme_idx == 1) ? BbSettings::GodMenuThemeNative
                                                : BbSettings::GodMenuThemeClassic;
            BbSettings::Save();
            PlayOverlaySfx(BbUiSfx::Sound::Select);
        }
    }
    ImGui::Text(BbSettings::MenuText("%.0f FPS  (%.1f ms)", "%.0f FPS  (%.1f мс)"),
                frame_ms_avg > 0.0f ? 1000.0f / frame_ms_avg : 0.0f, frame_ms_avg);

    const bool select_chalice = chalice_tab_select_once.exchange(false, std::memory_order_relaxed);
    const int force_tab = pending_classic_tab;
    pending_classic_tab = -1;
    auto tab_flag = [&](int idx, bool extra = false) -> ImGuiTabItemFlags {
        return (extra || force_tab == idx) ? ImGuiTabItemFlags_SetSelected : ImGuiTabItemFlags_None;
    };
    bool settings_tab_active = false;
    int cur_active_tab = -1;
    if (ImGui::BeginTabBar("##bbport_main_tabs")) {
        if (ImGui::BeginTabItem(BbSettings::MenuText("Settings###tab_settings",
                                                     "Настройки###tab_settings"),
                                nullptr, tab_flag(0))) {
            cur_active_tab = 0;
            settings_tab_active = true;
            DrawSettingsTabBody(keep_open);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(BbSettings::MenuText("Chalice Glyphs###tab_chalice",
                                                     "Глифы Чаш###tab_chalice"),
                                nullptr, tab_flag(1, select_chalice))) {
            cur_active_tab = 1;
            DrawChaliceGlyphsTab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(BbSettings::MenuText("Item Spawner###tab_spawner",
                                                     "Спавнер###tab_spawner"),
                                nullptr, tab_flag(2))) {
            cur_active_tab = 2;
            DrawItemSpawnerTab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(BbSettings::MenuText("Blood Gems###tab_gems",
                                                     "Самоцветы###tab_gems"),
                                nullptr, tab_flag(3))) {
            cur_active_tab = 3;
            DrawBloodGemsTab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(BbSettings::MenuText("Respec###tab_respec",
                                                     "Респек###tab_respec"),
                                nullptr, tab_flag(4))) {
            cur_active_tab = 4;
            DrawRespecTab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(BbSettings::MenuText("Travel###tab_travel",
                                                     "Перемещение###tab_travel"),
                                nullptr, tab_flag(5))) {
            cur_active_tab = 5;
            DrawTravelTab();
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem(BbSettings::MenuText("Cheats###tab_cheats",
                                                     "Читы###tab_cheats"),
                                nullptr, tab_flag(6))) {
            cur_active_tab = 6;
            DrawCheatsTab();
            ImGui::EndTabItem();
        }
        if (bbcoop_active() &&
            ImGui::BeginTabItem(BbSettings::MenuText("Co-op HUD###tab_coop", "Co-op HUD###tab_coop"),
                                nullptr, tab_flag(7))) {
            cur_active_tab = 7;
            BbCoopHud::DrawSettingsSection(dirty);
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    if (cur_active_tab >= 0 && last_active_tab >= 0 && cur_active_tab != last_active_tab) {
        PlayOverlaySfx(BbUiSfx::Sound::TabSwitch);
    }
    if (cur_active_tab >= 0) {
        last_active_tab = cur_active_tab;
    }
    if (settings_tab_active) {
        if (restore_scroll_frames > 0) {
            const float target_sy =
                std::max(0.0f, s.menu_scroll_y.load(std::memory_order_relaxed)) * base_scale;
            const float clamped_sy =
                (restore_scroll_frames == 1) ? std::min(target_sy, ImGui::GetScrollMaxY()) : target_sy;
            ImGui::SetScrollY(clamped_sy);
            --restore_scroll_frames;
        } else {
            const float cur_sy = ImGui::GetScrollY() / std::max(base_scale, 0.1f);
            if (std::abs(cur_sy - s.menu_scroll_y.load(std::memory_order_relaxed)) >= 1.0f) {
                s.menu_scroll_y.store(cur_sy, std::memory_order_relaxed);
                MarkDirty();
            }
        }
    }
    if (dirty && !ImGui::IsAnyMouseDown() && (SteadyNowNs() - last_dirty_ns) >= 350'000'000LL) {
        dirty = false;
        BbSettings::Save();
    }

    ImGui::End();
    if (!keep_open) {
        SetOpen(false);
    }
}


// Converts an SDR sRGB color + alpha to the active swapchain color space (sRGB or HDR10 PQ).
ImU32 SwapchainCol32(u8 r, u8 g, u8 b, float alpha) {
    const float af = std::clamp(alpha, 0.0f, 1.0f);
    const auto& cfg = BbSettings::Get();
    if (!cfg.hdr_swapchain_active.load(std::memory_order_relaxed)) {
        return IM_COL32(r, g, b, static_cast<int>(af * 255.0f + 0.5f));
    }
    const float pw = std::clamp(cfg.hdr_ui_nits.load(std::memory_order_relaxed), 80.0f, 500.0f);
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
    const float lr = srgb_to_lin(float(r) / 255.0f);
    const float lg = srgb_to_lin(float(g) / 255.0f);
    const float lb = srgb_to_lin(float(b) / 255.0f);
    const float r2020 = std::max(0.0f, 0.6274039f * lr + 0.3292830f * lg + 0.0433131f * lb);
    const float g2020 = std::max(0.0f, 0.0690973f * lr + 0.9195404f * lg + 0.0113623f * lb);
    const float b2020 = std::max(0.0f, 0.0163914f * lr + 0.0880133f * lg + 0.8955953f * lb);
    return IM_COL32(static_cast<int>(std::clamp(nits_to_pq(r2020 * pw), 0.0f, 1.0f) * 255.0f + 0.5f),
                    static_cast<int>(std::clamp(nits_to_pq(g2020 * pw), 0.0f, 1.0f) * 255.0f + 0.5f),
                    static_cast<int>(std::clamp(nits_to_pq(b2020 * pw), 0.0f, 1.0f) * 255.0f + 0.5f),
                    static_cast<int>(af * 255.0f + 0.5f));
}

void DrawSerifShadowText(ImDrawList* draw, ImFont* font, float px, ImVec2 pos, ImU32 col,
                         const char* text, float shadow_alpha = 0.85f, float shadow_off = 1.8f) {
    draw->AddText(font, px, ImVec2(pos.x + shadow_off, pos.y + shadow_off),
                  SwapchainCol32(0, 0, 0, shadow_alpha), text);
    draw->AddText(font, px, pos, col, text);
}

std::size_t CountUtf8Codepoints(const std::string& s) {
    std::size_t n = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0u) != 0x80u) {
            ++n;
        }
    }
    return n;
}

enum class PromptInputDevice { Kbm, PlayStation, Xbox };

PromptInputDevice ActivePromptInputDevice() {
    const int ctype = BbSettings::Get().control_type.load(std::memory_order_relaxed);
    if (ctype == BbSettings::ControlKeyboardMouse) {
        return PromptInputDevice::Kbm;
    }
    if (ctype == BbSettings::ControlGamepadPS) {
        return PromptInputDevice::PlayStation;
    }
    if (ctype == BbSettings::ControlGamepadXbox) {
        return PromptInputDevice::Xbox;
    }
    // ControlAuto: 0 = PlayStation, 1 = Xbox, 2/-1 = Keyboard & Mouse.
    const int dev = runtime_pad_prompt_device();
    if (dev == 0) {
        return PromptInputDevice::PlayStation;
    }
    if (dev == 1) {
        return PromptInputDevice::Xbox;
    }
    return PromptInputDevice::Kbm;
}

void TextPrompt() {
    std::string title, text;
    {
        std::scoped_lock lock{prompt_mutex};
        title = prompt_title;
        text = prompt_text;
    }
    const bool is_glyph_prompt =
        title.find("Glyph") != std::string::npos || title.find("glyph") != std::string::npos ||
        title.find("\xD0\xB3\xD0\xBB\xD0\xB8\xD1\x84") != std::string::npos ||
        title.find("\xD0\x93\xD0\xBB\xD0\xB8\xD1\x84") != std::string::npos;

    auto* draw = ImGui::GetForegroundDrawList();
    const ImGuiIO& io = ImGui::GetIO();

    const float W = io.DisplaySize.x;
    const float H = io.DisplaySize.y;
    const float s = std::clamp(std::min(W / 1920.0f, H / 1080.0f), 0.65f, 2.5f);
    ImFont* font = BbCoopHud::GrimoireFont();
    if (!font) {
        font = ImGui::GetFont();
    }
    BbGrimoireArt::SetMasterAlpha(1.0f);
    const bool has_art = BbGrimoireArt::IsReady();
    const PromptInputDevice device = ActivePromptInputDevice();

    // Soft full-screen FromSoft modal dim behind the dialog.
    draw->AddRectFilled({0.0f, 0.0f}, {W, H}, SwapchainCol32(6, 5, 5, 0.62f));

    // Compact FromSoft confirmation-modal proportions (proportional to ChrMake/menu text).
    const float mw = std::min(W - 36.0f * s, (is_glyph_prompt ? 572.0f : 520.0f) * s);
    const float mh = 236.0f * s;
    const float cx = W * 0.5f;
    const float cy = H * 0.5f;
    const float x0 = std::floor(cx - mw * 0.5f);
    const float y0 = std::floor(cy - mh * 0.5f);
    const float x1 = x0 + mw;
    const float y1 = y0 + mh;

    // Soft outer drop shadow.
    draw->AddRectFilled({x0 - 8.0f * s, y0 - 4.0f * s}, {x1 + 8.0f * s, y1 + 10.0f * s},
                        SwapchainCol32(0, 0, 0, 0.52f), 8.0f * s);

    // Dark weathered parchment backdrop + GothicCard 9-slice carved Victorian frame.
    if (has_art && BbGrimoireArt::Has(BbGrimoireArt::Piece::ParchDark)) {
        BbGrimoireArt::DrawPiece(draw, BbGrimoireArt::Piece::ParchDark,
                                 {x0 + 6.0f * s, y0 + 6.0f * s}, {x1 - 6.0f * s, y1 - 6.0f * s},
                                 0.95f, SwapchainCol32(48, 42, 36, 1.0f));
    }
    draw->AddRectFilled({x0 + 7.0f * s, y0 + 7.0f * s}, {x1 - 7.0f * s, y1 - 7.0f * s},
                        SwapchainCol32(10, 9, 8, has_art ? 0.58f : 0.94f));
    if (has_art && BbGrimoireArt::Has(BbGrimoireArt::Piece::GothicCard)) {
        BbGrimoireArt::DrawNineSlice(draw, BbGrimoireArt::Piece::GothicCard, {x0, y0}, {x1, y1},
                                     34.0f, 26.0f * s, 0.94f, SwapchainCol32(238, 226, 202, 1.0f));
    } else {
        draw->AddRect({x0, y0}, {x1, y1}, SwapchainCol32(176, 152, 104, 0.85f), 4.0f * s, 0,
                      1.2f * s);
    }

    // Top ornate divider + dialog title (with Chalice emblem for glyph prompts).
    if (has_art && BbGrimoireArt::Has(BbGrimoireArt::Piece::DividerOrn)) {
        BbGrimoireArt::DrawOrnateDivider(draw, x0 + 28.0f * s, x1 - 28.0f * s, y0 + 25.0f * s,
                                         s * 0.82f, false, 0.80f);
    }
    const float title_px = 21.0f * s;
    const std::string display_title =
        title.empty() ? std::string(BbSettings::MenuText("Enter text", "Введите текст")) : title;
    const ImVec2 title_sz = font->CalcTextSizeA(title_px, FLT_MAX, 0.0f, display_title.c_str());
    float title_cx = cx;
    if (is_glyph_prompt && has_art && BbGrimoireArt::Has(BbGrimoireArt::Piece::IconChalice)) {
        const float ic = 30.0f * s;
        BbGrimoireArt::DrawPiece(draw, BbGrimoireArt::Piece::IconChalice,
                                 {x0 + 30.0f * s, y0 + 38.0f * s},
                                 {x0 + 30.0f * s + ic, y0 + 38.0f * s + ic}, 0.95f,
                                 SwapchainCol32(242, 232, 210, 1.0f));
        title_cx += 10.0f * s;
    }
    DrawSerifShadowText(draw, font, title_px,
                        {std::floor(title_cx - title_sz.x * 0.5f),
                         std::floor(y0 + 53.0f * s - title_sz.y * 0.5f)},
                        SwapchainCol32(242, 232, 210, 0.98f), display_title.c_str(), 0.86f,
                        1.5f * s);

    // Input field using Bloodborne's canonical PS4 selection bar (soft 2px glowing gold bloom).
    const float ix0 = x0 + 30.0f * s;
    const float ix1 = x1 - 30.0f * s;
    const float iy0 = y0 + 82.0f * s;
    const float iy1 = y0 + 128.0f * s;
    if (has_art && BbGrimoireArt::Has(BbGrimoireArt::Piece::RowSelectedFeathered)) {
        BbGrimoireArt::DrawRowSelectedAligned(draw, {ix0, iy0}, {ix1, iy1}, s * 0.85f, true, false,
                                              0.98f);
    } else {
        draw->AddRectFilled({ix0, iy0}, {ix1, iy1}, SwapchainCol32(22, 24, 30, 0.95f), 3.0f * s);
        draw->AddRect({ix0, iy0}, {ix1, iy1}, SwapchainCol32(218, 192, 134, 0.95f), 3.0f * s, 0,
                      1.8f * s);
    }

    // Typed text (clipped cleanly inside the field) + smooth blinking gold caret + char counter.
    const float inp_px = 22.0f * s;
    const float cnt_px = 13.5f * s;
    const std::size_t cp_count = CountUtf8Codepoints(text);
    char cnt_buf[32];
    if (is_glyph_prompt) {
        std::snprintf(cnt_buf, sizeof(cnt_buf), "%zu / 8", cp_count);
    } else {
        std::snprintf(cnt_buf, sizeof(cnt_buf), "%zu / 16", cp_count);
    }
    const ImVec2 cnt_sz = font->CalcTextSizeA(cnt_px, FLT_MAX, 0.0f, cnt_buf);
    const float text_x = ix0 + 16.0f * s;
    const float text_max_x = ix1 - cnt_sz.x - 24.0f * s;
    const ImVec2 val_sz = font->CalcTextSizeA(inp_px, FLT_MAX, 0.0f, text.c_str());
    const float text_y = std::floor((iy0 + iy1 - std::max(val_sz.y, inp_px)) * 0.5f);
    const float scroll_x = std::max(0.0f, val_sz.x - std::max(32.0f * s, text_max_x - text_x));

    draw->PushClipRect({text_x - 2.0f * s, iy0 + 3.0f * s}, {text_max_x + 4.0f * s, iy1 - 3.0f * s},
                       true);
    DrawSerifShadowText(draw, font, inp_px, {std::floor(text_x - scroll_x), text_y},
                        SwapchainCol32(248, 236, 206, 1.0f), text.c_str(), 0.88f, 1.5f * s);
    const double blink_t = std::chrono::duration<double>(
                               std::chrono::steady_clock::now().time_since_epoch())
                               .count();
    const float caret_a = 0.35f + 0.65f * float(0.5 + 0.5 * std::cos(blink_t * 6.2));
    const float caret_x = std::floor(text_x - scroll_x + val_sz.x + 2.5f * s);
    draw->AddRectFilled({caret_x, iy0 + 11.0f * s},
                        {caret_x + std::max(1.8f, 2.0f * s), iy1 - 11.0f * s},
                        SwapchainCol32(240, 208, 134, caret_a));
    draw->PopClipRect();

    DrawSerifShadowText(draw, font, cnt_px,
                        {std::floor(ix1 - 14.0f * s - cnt_sz.x),
                         std::floor((iy0 + iy1 - cnt_sz.y) * 0.5f)},
                        SwapchainCol32(178, 166, 144, 0.82f), cnt_buf, 0.75f, 1.2f * s);

    // Subtle device-aware hint line underneath the input bar.
    const char* hint = nullptr;
    if (is_glyph_prompt) {
        hint = BbSettings::MenuText("8-character glyph or Ctrl+V to paste",
                                    "8-символьный глиф или Ctrl+V для вставки");
    } else if (device == PromptInputDevice::Kbm) {
        hint = BbSettings::MenuText("Type or Ctrl+V to paste", "Ввод с клавиатуры или Ctrl+V");
    } else {
        hint = BbSettings::MenuText("Type on keyboard or Ctrl+V to paste",
                                    "Ввод с клавиатуры или Ctrl+V");
    }
    const float hint_px = 13.5f * s;
    const ImVec2 hint_sz = font->CalcTextSizeA(hint_px, FLT_MAX, 0.0f, hint);
    DrawSerifShadowText(draw, font, hint_px,
                        {std::floor(cx - hint_sz.x * 0.5f), std::floor(iy1 + 10.0f * s)},
                        SwapchainCol32(170, 160, 142, 0.80f), hint, 0.72f, 1.2f * s);

    // Bottom curled title rule + clickable native Bloodborne action buttons.
    const float rule_y = y1 - 68.0f * s;
    if (has_art && BbGrimoireArt::Has(BbGrimoireArt::Piece::TitleRuleCurl)) {
        BbGrimoireArt::DrawTitleUnderline(draw, x0 + 30.0f * s, x1 - 30.0f * s, rule_y, s * 0.85f,
                                          0.84f);
    } else {
        draw->AddLine({x0 + 30.0f * s, rule_y}, {x1 - 30.0f * s, rule_y},
                      SwapchainCol32(172, 152, 112, 0.55f), 1.0f);
    }

    struct PromptBtn {
        const char* kg_tex;   // PlayStation texture name in common.tpf.dcx
        const char* xbox_lbl; // Xbox badge glyph
        const char* kbm_key;  // Keyboard micro-keycap badge
        const char* label;
        int action; // 0 = confirm, 1 = cancel, 2 = catalog
    };
    const PromptBtn glyph_btns[3] = {
        {"KG_Cancel", "A", "Enter", BbSettings::MenuText("Confirm", "Принять"), 0},
        {"KG_OK", "B", "Esc", BbSettings::MenuText("Cancel", "Отмена"), 1},
        {"KG_L3", "LS", "Ins", BbSettings::MenuText("Catalog", "Каталог"), 2},
    };
    const PromptBtn name_btns[2] = {
        {"KG_Cancel", "A", "Enter", BbSettings::MenuText("Confirm", "Подтвердить"), 0},
        {"KG_OK", "B", "Esc", BbSettings::MenuText("Cancel", "Отмена"), 1},
    };
    const PromptBtn* btns = is_glyph_prompt ? glyph_btns : name_btns;
    const int btn_cnt = is_glyph_prompt ? 3 : 2;
    const float bw = (is_glyph_prompt ? 166.0f : 204.0f) * s;
    const float bh = 36.0f * s;
    const float gap = (is_glyph_prompt ? 12.0f : 16.0f) * s;
    const float btn_y0 = y1 - 54.0f * s;
    const float btn_y1 = btn_y0 + bh;
    const float btn_px = 16.5f * s;
    const float bx_start = std::floor(cx - (float(btn_cnt) * bw + float(btn_cnt - 1) * gap) * 0.5f);
    const ImU32 white_tint = SwapchainCol32(255, 255, 255, 0.96f);

    // Hit-test live mouse hover across buttons so clicking and hover-highlight work naturally.
    const ImVec2 mpos = io.MousePos;
    const bool mouse_valid = (mpos.x > -1000.0f && mpos.y > -1000.0f);
    int cur_hover = -1;
    if (mouse_valid && mpos.y >= btn_y0 && mpos.y <= btn_y1) {
        for (int i = 0; i < btn_cnt; ++i) {
            const float bx = bx_start + float(i) * (bw + gap);
            if (mpos.x >= bx && mpos.x <= bx + bw) {
                cur_hover = i;
                break;
            }
        }
    }
    if (cur_hover != prompt_hovered_btn) {
        if (cur_hover >= 0) {
            PlayOverlaySfx(BbUiSfx::Sound::Hover);
        }
        prompt_hovered_btn = cur_hover;
    }

    int triggered_action = -1;
    const bool lmb_clicked = ImGui::IsMouseClicked(ImGuiMouseButton_Left);
    const bool lmb_held = ImGui::IsMouseDown(ImGuiMouseButton_Left);
    const int highlighted = cur_hover >= 0 ? cur_hover : 0;

    for (int i = 0; i < btn_cnt; ++i) {
        const float bx = bx_start + float(i) * (bw + gap);
        const ImVec2 bp0{bx, btn_y0};
        const ImVec2 bp1{bx + bw, btn_y1};
        const bool is_sel = (i == highlighted);
        const bool is_pressed = (i == cur_hover) && lmb_held;

        if (is_sel) {
            if (has_art && BbGrimoireArt::Has(BbGrimoireArt::Piece::RowSelectedFeathered)) {
                BbGrimoireArt::DrawRowSelectedAligned(draw, bp0, bp1, s * 0.85f, true, is_pressed,
                                                      0.98f);
            } else {
                draw->AddRectFilled(bp0, bp1,
                                    SwapchainCol32(is_pressed ? 44 : 30, is_pressed ? 48 : 34,
                                                   is_pressed ? 60 : 44, 0.94f),
                                    3.0f * s);
                draw->AddRect(bp0, bp1, SwapchainCol32(216, 190, 132, 0.94f), 3.0f * s, 0,
                              1.4f * s);
            }
        } else {
            if (has_art && BbGrimoireArt::Has(BbGrimoireArt::Piece::RowNormal)) {
                BbGrimoireArt::DrawPiece(draw, BbGrimoireArt::Piece::RowNormal, bp0, bp1, 0.92f,
                                         SwapchainCol32(236, 228, 214, 1.0f));
            } else {
                draw->AddRectFilled(bp0, bp1, SwapchainCol32(22, 20, 18, 0.88f), 3.0f * s);
                draw->AddRect(bp0, bp1, SwapchainCol32(126, 114, 92, 0.55f), 3.0f * s, 0, 1.0f);
            }
        }

        const ImVec2 lbl_sz = font->CalcTextSizeA(btn_px, FLT_MAX, 0.0f, btns[i].label);
        const ImU32 lbl_col = is_sel ? SwapchainCol32(248, 238, 214, 0.98f)
                                     : SwapchainCol32(204, 196, 180, 0.90f);

        if (device == PromptInputDevice::Kbm) {
            // Keyboard + Mouse: clean serif label + subtle forged dark keycap pill (NO gamepad icons).
            const float cap_px = 12.5f * s;
            const ImVec2 cap_sz = font->CalcTextSizeA(cap_px, FLT_MAX, 0.0f, btns[i].kbm_key);
            const float cap_pad_x = 6.5f * s;
            const float cap_w = cap_sz.x + cap_pad_x * 2.0f;
            const float cap_h = 20.0f * s;
            const float gap_c = 8.0f * s;
            const float total_w = lbl_sz.x + gap_c + cap_w;
            const float tx = std::floor(bx + (bw - total_w) * 0.5f);
            const float ty = std::floor(btn_y0 + (bh - lbl_sz.y) * 0.5f);
            DrawSerifShadowText(draw, font, btn_px, {tx, ty}, lbl_col, btns[i].label, 0.84f,
                                1.2f * s);
            const float cx0 = std::floor(tx + lbl_sz.x + gap_c);
            const float cy0 = std::floor(btn_y0 + (bh - cap_h) * 0.5f);
            draw->AddRectFilled({cx0, cy0}, {cx0 + cap_w, cy0 + cap_h},
                                SwapchainCol32(14, 13, 12, 0.72f), 3.0f * s);
            draw->AddRect({cx0, cy0}, {cx0 + cap_w, cy0 + cap_h},
                          is_sel ? SwapchainCol32(206, 180, 126, 0.62f)
                                 : SwapchainCol32(146, 134, 112, 0.42f),
                          3.0f * s, 0, 1.0f);
            DrawSerifShadowText(draw, font, cap_px,
                                {std::floor(cx0 + (cap_w - cap_sz.x) * 0.5f),
                                 std::floor(cy0 + (cap_h - cap_sz.y) * 0.5f)},
                                is_sel ? SwapchainCol32(226, 206, 162, 0.92f)
                                       : SwapchainCol32(174, 164, 146, 0.80f),
                                btns[i].kbm_key, 0.70f, 1.0f * s);
        } else if (device == PromptInputDevice::PlayStation) {
            // PlayStation controller: authentic common.tpf.dcx button glyph + clean label.
            const float ic_s = 19.0f * s;
            const float content_w = (has_art ? (ic_s + 7.0f * s) : 0.0f) + lbl_sz.x;
            float tx = std::floor(bx + (bw - content_w) * 0.5f);
            if (has_art && BbCoopHud::DrawKeyGuideIcon(draw, btns[i].kg_tex,
                                                       {tx, std::floor(btn_y0 + (bh - ic_s) * 0.5f)},
                                                       ic_s, white_tint)) {
                tx += ic_s + 7.0f * s;
            } else {
                tx = std::floor(bx + (bw - lbl_sz.x) * 0.5f);
            }
            DrawSerifShadowText(draw, font, btn_px, {tx, std::floor(btn_y0 + (bh - lbl_sz.y) * 0.5f)},
                                lbl_col, btns[i].label, 0.84f, 1.2f * s);
        } else {
            // Xbox controller: crisp circular A / B / LS badge + clean label (no PS4 or KBM clutter).
            const float r = 9.5f * s;
            const float gap_b = 7.0f * s;
            const float total_w = r * 2.0f + gap_b + lbl_sz.x;
            const float lx = std::floor(bx + (bw - total_w) * 0.5f);
            const ImVec2 bc{lx + r, std::floor(btn_y0 + bh * 0.5f)};
            const ImU32 ring_col = btns[i].action == 0   ? SwapchainCol32(104, 192, 114, 0.90f)
                                   : btns[i].action == 1 ? SwapchainCol32(214, 96, 86, 0.90f)
                                                         : SwapchainCol32(198, 184, 148, 0.85f);
            draw->AddCircleFilled(bc, r, SwapchainCol32(16, 16, 16, 0.85f), 20);
            draw->AddCircle(bc, r, ring_col, 20, 1.4f * s);
            const float bpx = 12.0f * s;
            const ImVec2 bsz = font->CalcTextSizeA(bpx, FLT_MAX, 0.0f, btns[i].xbox_lbl);
            draw->AddText(font, bpx, {std::floor(bc.x - bsz.x * 0.5f), std::floor(bc.y - bsz.y * 0.5f)},
                          ring_col, btns[i].xbox_lbl);
            DrawSerifShadowText(draw, font, btn_px,
                                {lx + r * 2.0f + gap_b, std::floor(btn_y0 + (bh - lbl_sz.y) * 0.5f)},
                                lbl_col, btns[i].label, 0.84f, 1.2f * s);
        }

        if (i == cur_hover && lmb_clicked) {
            triggered_action = btns[i].action;
        }
    }

    if (triggered_action == 0) {
        PlayOverlaySfx(BbUiSfx::Sound::Confirm);
        Frontend::WindowSDL::ConfirmTextInput();
    } else if (triggered_action == 1) {
        PlayOverlaySfx(BbUiSfx::Sound::Cancel);
        Frontend::WindowSDL::CancelTextInput();
    } else if (triggered_action == 2) {
        SetOpen(true); // plays MenuOpen with reverb and auto-selects Chalices tab
    }
}

/// BB_MENU_KEYS_FILE=<file> (scripted tests): tokens toggle up down left right enter back l1 r1,
/// consumed when the file appears (it is removed), one key press per frame.
void ScriptedKeys() {
    static const char* path = std::getenv("BB_MENU_KEYS_FILE");
    static std::chrono::steady_clock::time_point last_check{};
    static std::vector<std::string> queue;
    static bool release = false;
    static ImGuiKey held = ImGuiKey_None;
    if (!path) {
        return;
    }
    ImGuiIO& io = ImGui::GetIO();
    if (release) {
        io.AddKeyEvent(held, false);
        release = false;
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (queue.empty() && now - last_check > std::chrono::milliseconds(100)) {
        last_check = now;
        if (FILE* f = std::fopen(path, "r")) {
            char token[32];
            while (std::fscanf(f, "%31s", token) == 1) {
                queue.emplace_back(token);
            }
            std::fclose(f);
            std::remove(path);
        }
    }
    if (queue.empty()) {
        return;
    }
    const std::string token = queue.front();
    queue.erase(queue.begin());
    if (token == "toggle") {
        SetOpen(!menu_open);
        return;
    }
    held = token == "up" ? ImGuiKey_GamepadDpadUp : token == "down" ? ImGuiKey_GamepadDpadDown
         : token == "left" ? ImGuiKey_GamepadDpadLeft : token == "right" ? ImGuiKey_GamepadDpadRight
         : token == "enter" ? ImGuiKey_GamepadFaceDown : token == "l1" ? ImGuiKey_GamepadL1
         : token == "r1" ? ImGuiKey_GamepadR1 : token == "kdown" ? ImGuiKey_DownArrow
         : token == "kup" ? ImGuiKey_UpArrow : ImGuiKey_None;
    if (token == "back") {
        SetOpen(false);
        return;
    }
    if (held != ImGuiKey_None) {
        io.AddKeyEvent(held, true);
        release = true;
    }
}


} // namespace Detail

using namespace Detail;

void SetTextPrompt(bool active, const std::string& prompt, const std::string& text) {
    {
        std::scoped_lock lock{prompt_mutex};
        prompt_title = prompt;
        prompt_text = text;
    }
    const bool was_active = prompt_active.exchange(active, std::memory_order_acq_rel);
    if (active && !was_active) {
        prompt_sync_mouse.store(true, std::memory_order_release);
        PlayOverlaySfx(BbUiSfx::Sound::MenuOpen);
    }
}

void Init(const Vulkan::Instance& instance, vk::Format format, u32 image_count) {
    std::scoped_lock lock{imgui_mutex};
    if (initialized) {
        return;
    }
    g_vk_instance.store(&instance, std::memory_order_release);
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // window positions are not kept
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.BackendPlatformName = "bbport";

    ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
    pio.Platform_GetClipboardTextFn = [](ImGuiContext*) -> const char* {
        static std::string clip_cache;
        if (char* text = SDL_GetClipboardText()) {
            clip_cache = text;
            SDL_free(text);
        } else {
            clip_cache.clear();
        }
        return clip_cache.c_str();
    };
    pio.Platform_SetClipboardTextFn = [](ImGuiContext*, const char* text) {
        if (text) {
            SDL_SetClipboardText(text);
        }
    };

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 6.0f;
    style.FrameRounding = 4.0f;
    style.GrabRounding = 4.0f;
    style.Colors[ImGuiCol_WindowBg].w = 0.92f;

    ImFontConfig font_config;
    font_config.FontDataOwnedByAtlas = false;
    ImFont* sans_font = io.Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(bb_font_ttf),
                                                       int(bb_font_ttf_end - bb_font_ttf), 18.0f,
                                                       &font_config);

    const vk::Instance vk_instance = instance.GetInstance();
    ImGui_ImplVulkan_LoadFunctions(
        instance.ApiVersion(),
        [](const char* name, void* user) {
            return VULKAN_HPP_DEFAULT_DISPATCHER.vkGetInstanceProcAddr(
                *static_cast<const vk::Instance*>(user), name);
        },
        const_cast<vk::Instance*>(&vk_instance));

    const VkFormat color_format = static_cast<VkFormat>(format);
    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = instance.ApiVersion();
    info.Instance = vk_instance;
    info.PhysicalDevice = instance.GetPhysicalDevice();
    info.Device = instance.GetDevice();
    info.QueueFamily = instance.GetGraphicsQueueFamilyIndex();
    info.Queue = instance.GetGraphicsQueue();
    info.DescriptorPoolSize = 512;
    info.MinImageCount = std::max(image_count, 2u);
    info.ImageCount = std::max(image_count, 2u);
    info.UseDynamicRendering = true;
    info.PipelineInfoMain.PipelineRenderingCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &color_format,
    };
    if (!ImGui_ImplVulkan_Init(&info)) {
        std::printf("Overlay: ImGui Vulkan backend init failed\n");
        ImGui::DestroyContext();
        return;
    }
    BbUiSfx::Init();
    BbCoopHud::Init(instance, sans_font, bb_font_ttf, int(bb_font_ttf_end - bb_font_ttf));
    initialized = true;
    std::printf("Overlay: menu ready (Insert or L3+R3)\n");
    BbSysInfo::LogSystemPassport();
}

void SetSwapchainFormat(vk::Format format) {
    std::scoped_lock lock{imgui_mutex};
    if (!initialized) {
        return;
    }
    const VkFormat color_format = static_cast<VkFormat>(format);
    ImGui_ImplVulkan_PipelineInfo pipe{};
    pipe.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    pipe.PipelineRenderingCreateInfo = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
        .colorAttachmentCount = 1,
        .pColorAttachmentFormats = &color_format,
    };
    ImGui_ImplVulkan_CreateMainPipeline(&pipe);
}

void UpdateTextInput(SDL_Window* window) {
    static bool was_any_ui = false;
    const bool any_ui = menu_open.load(std::memory_order_relaxed) || BbCoopHud::TakesEvents();
    if (!any_ui) {
        was_any_ui = false;
        overlay_want_text_input.store(false, std::memory_order_relaxed);
        if (SDL_TextInputActive(window)) {
            SDL_StopTextInput(window);
        }
        return;
    }
    const bool just_opened = !was_any_ui;
    was_any_ui = true;
    bool want = false;
    {
        std::scoped_lock lock{imgui_mutex};
        if (initialized && just_opened && window) {
            float mx = 0.0f, my = 0.0f;
            SDL_GetMouseState(&mx, &my);
            const float density = PixelDensity(SDL_GetWindowID(window));
            ImGui::GetIO().AddMousePosEvent(mx * density, my * density);
        }
        want = initialized && any_ui && ImGui::GetIO().WantTextInput;
    }
    overlay_want_text_input.store(want, std::memory_order_relaxed);
    if (want != SDL_TextInputActive(window)) {
        if (want) {
            SDL_StartTextInput(window);
        } else {
            SDL_StopTextInput(window);
        }
    }
}

bool IsTokenDownNow(const std::string& tok) {
    if (tok == "Mouse Left") return (SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_LMASK) != 0;
    if (tok == "Mouse Right") return (SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_RMASK) != 0;
    if (tok == "Mouse Middle") return (SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_MMASK) != 0;
    if (tok == "Mouse 4" || tok == "Mouse X1") return (SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_X1MASK) != 0;
    if (tok == "Mouse 5" || tok == "Mouse X2") return (SDL_GetMouseState(nullptr, nullptr) & SDL_BUTTON_X2MASK) != 0;
    const char* lookup = (tok == "Enter") ? "Return" : tok.c_str();
    const SDL_Scancode sc = SDL_GetScancodeFromName(lookup);
    if (sc == SDL_SCANCODE_UNKNOWN) return false;
    int num_keys = 0;
    const bool* keys = SDL_GetKeyboardState(&num_keys);
    return keys && int(sc) < num_keys && keys[sc];
}

bool MatchesHotkeyString(const std::string& raw, const SDL_Event& event) {
    if (raw.empty() || raw == "None" || raw == "none" || raw == "Off" || raw == "off" ||
        raw == "Unbound") {
        return false;
    }
    std::string ev_tok;
    if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat) {
        const char* raw_name = SDL_GetScancodeName(event.key.scancode);
        if (!raw_name || !*raw_name) {
            raw_name = SDL_GetKeyName(event.key.key);
        }
        if (raw_name && *raw_name) {
            ev_tok = raw_name;
            if (ev_tok == "Return") ev_tok = "Enter";
        }
    } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
        switch (event.button.button) {
        case SDL_BUTTON_LEFT: ev_tok = "Mouse Left"; break;
        case SDL_BUTTON_RIGHT: ev_tok = "Mouse Right"; break;
        case SDL_BUTTON_MIDDLE: ev_tok = "Mouse Middle"; break;
        case SDL_BUTTON_X1: ev_tok = "Mouse 4"; break;
        case SDL_BUTTON_X2: ev_tok = "Mouse 5"; break;
        default: break;
        }
    }
    if (ev_tok.empty()) return false;

    auto trim = [](std::string s) {
        const auto a = s.find_first_not_of(" \t");
        if (a == std::string::npos) return std::string{};
        return s.substr(a, s.find_last_not_of(" \t") - a + 1);
    };

    std::size_t pos = 0;
    while (pos < raw.size()) {
        const std::size_t comma = raw.find(',', pos);
        const std::string alt = trim(raw.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
        pos = comma == std::string::npos ? raw.size() : comma + 1;
        if (alt.empty() || alt == "None" || alt == "none" || alt == "Unbound") continue;

        std::vector<std::string> toks;
        std::size_t p2 = 0;
        while (p2 < alt.size()) {
            const std::size_t plus = alt.find('+', p2);
            std::string tok;
            if (plus != std::string::npos && plus + 1 < alt.size()) {
                tok = trim(alt.substr(p2, plus - p2));
                p2 = plus + 1;
            } else {
                tok = trim(alt.substr(p2));
                p2 = alt.size();
            }
            if (tok == "Return") tok = "Enter";
            if (tok == "Mouse X1") tok = "Mouse 4";
            if (tok == "Mouse X2") tok = "Mouse 5";
            if (!tok.empty()) toks.push_back(std::move(tok));
        }
        if (toks.empty()) continue;

        bool has_ev = false;
        bool all_down = true;
        bool has_mod = false;
        auto is_mod_tok = [](const std::string& s) {
            return s == "Left Shift" || s == "Right Shift" || s == "Left Ctrl" ||
                   s == "Right Ctrl" || s == "Left Alt" || s == "Right Alt";
        };
        for (const std::string& t : toks) {
            if (is_mod_tok(t)) has_mod = true;
            if (t == ev_tok) {
                has_ev = true;
            } else if (!IsTokenDownNow(t)) {
                all_down = false;
                break;
            }
        }
        if (has_ev && all_down && !has_mod && event.type == SDL_EVENT_KEY_DOWN) {
            if ((event.key.mod & (SDL_KMOD_CTRL | SDL_KMOD_SHIFT | SDL_KMOD_ALT)) != 0) {
                all_down = false;
            }
        }
        if (has_ev && all_down) {
            return true;
        }
    }
    return false;
}

bool MatchesHotkeyBinding(int action, const SDL_Event& event) {
    return MatchesHotkeyString(BbSettings::GetKeyBinding(action), event);
}

bool TryHandleDebugHotkeys(const SDL_Event& event) {
    if (BbGameMenu::CapturesInput() || BbGameMenu::InCaptureCooldown()) {
        return false;
    }
    if (!menu_open.load(std::memory_order_relaxed) && !BbCheats::IsCapturingFlyHotkey()) {
        const std::string fly_hk = BbSettings::GetFlyHotkey();
        if (!fly_hk.empty() && MatchesHotkeyString(fly_hk, event)) {
            bool now_on = false;
            bool blocked = false;
            BbCheats::ToggleFlyFromHotkey(now_on, blocked);
            if (blocked) {
                ShowToast(BbSettings::MenuText("Fly is Offline-only",
                                               "Полёт доступен только в офлайне"));
            } else {
                PlayOverlaySfx(BbUiSfx::Sound::Select);
                ShowToast(now_on ? BbSettings::MenuText("Fly: ON", "Полёт: ВКЛ")
                                 : BbSettings::MenuText("Fly: OFF", "Полёт: ВЫКЛ"));
            }
            return true;
        }
    }
    if (MatchesHotkeyBinding(BbSettings::KeyCameraFollow, event)) {
        auto& s = BbSettings::Get();
        const int cur = std::clamp(s.camera_follow_mode.load(std::memory_order_relaxed),
                                   0, BbSettings::CameraFollowCount - 1);
        const int next = (cur + 1) % BbSettings::CameraFollowCount;
        s.camera_follow_mode.store(next, std::memory_order_relaxed);
        BbSettings::Save();
        const char* mode_label =
            next == BbSettings::CameraFollowOriginal
                ? BbSettings::MenuText("Original (PS4)", "Оригинал (PS4)")
                : next == BbSettings::CameraFollowBalanced
                      ? BbSettings::MenuText("Balanced", "Баланс")
                      : BbSettings::MenuText("Locked (Rigid 1:1)", "Жёсткая (1:1)");
        char msg[160];
        std::snprintf(msg, sizeof(msg),
                      BbSettings::MenuText("Camera Follow: %s", "Следование камеры: %s"),
                      mode_label);
        ShowToast(msg);
        return true;
    }
    if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && event.key.key == SDLK_F5 &&
        (!menu_open.load(std::memory_order_relaxed) || !ImGui::GetIO().WantTextInput)) {
        auto& s = BbSettings::Get();
        if (s.hw_rt_available.load(std::memory_order_acquire)) {
            const int cur = BbSettings::EffectiveRtPreset();
            int next = BbSettings::Values::RtPresetHybridHigh;
            const char* label =
                BbSettings::MenuText("Ray Tracing: Hybrid High", "Трассировка: Гибрид (Высокий)");
            if (cur == BbSettings::Values::RtPresetOff) {
                next = BbSettings::Values::RtPresetHybridHigh;
                label = BbSettings::MenuText("Ray Tracing: Hybrid High",
                                             "Трассировка: Гибрид (Высокий)");
            } else if (cur >= BbSettings::Values::RtPresetPathLow &&
                       cur <= BbSettings::Values::RtPresetPathHigh) {
                next = BbSettings::Values::RtPresetOff;
                label = BbSettings::MenuText("Ray Tracing: Off (Vanilla)",
                                             "Трассировка: Выкл (Ванилла)");
            } else {
                next = BbSettings::Values::RtPresetPathHigh;
                label = BbSettings::MenuText("Ray Tracing: Path Tracing High",
                                             "Трассировка: Path Tracing (Высокий)");
            }
            BbSettings::SetRtPreset(next);
            BbSettings::SetRtBvhDebugMode(0);
            BbSettings::SetRtShadowsDebugMode(0);
            BbSettings::SetRtaoDebugMode(0);
            BbSettings::SetRtReflectionsDebugMode(0);
            BbSettings::SetRtGiDebugMode(0);
            BbSettings::SetRtPathTracerDebugMode(0);
            BbGuestHooks::ApplyGameEffects();
            BbSysInfo::LogSettingsIfChanged();
            ShowToast(label, 2.0f);
            return true;
        }
    }
    const bool match_add = MatchesHotkeyBinding(BbSettings::KeyAdditionalDebug, event);
    const bool match_dbg = MatchesHotkeyBinding(BbSettings::KeyDebug, event) ||
                           (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat && event.key.key == SDLK_F10);
    if (match_add) {
        auto& s = BbSettings::Get();
        if (s.show_fps.load() && s.show_additional_debug.load()) {
            s.show_fps = false;
        } else {
            s.show_fps = true;
            s.show_additional_debug = true;
        }
        BbSettings::Save();
        return true;
    }
    if (match_dbg) {
        auto& s = BbSettings::Get();
        if (s.show_fps.load() && !s.show_additional_debug.load()) {
            s.show_fps = false;
        } else {
            s.show_fps = true;
            s.show_additional_debug = false;
        }
        BbSettings::Save();
        return true;
    }
    return false;
}

bool MatchesHotkey(int action, const SDL_Event& event) {
    return MatchesHotkeyBinding(action, event);
}

bool HandleEvent(const SDL_Event& event) {
    if (BbStats::boot_bake_active.load(std::memory_order_acquire)) {
        return false;
    }
    const bool coop_takes = BbCoopHud::TakesEvents();
    const bool prompt_open = prompt_active.load(std::memory_order_relaxed);
    if (!menu_open.load(std::memory_order_relaxed) && !coop_takes && !prompt_open) {
        switch (event.type) {
        case SDL_EVENT_KEY_DOWN:
            if (event.key.repeat) {
                return false;
            }
            break;
        case SDL_EVENT_KEY_UP:
            if (!bbcoop_active()) {
                return false;
            }
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP:
            if (!bbcoop_active() &&
                event.gbutton.button != SDL_GAMEPAD_BUTTON_LEFT_STICK &&
                event.gbutton.button != SDL_GAMEPAD_BUTTON_RIGHT_STICK) {
                return false;
            }
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
            break;
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (!bbcoop_active()) {
                return false;
            }
            break;
        default:
            return false;
        }
    }
    std::scoped_lock lock{imgui_mutex};
    if (!initialized) {
        return false;
    }
    ImGuiIO& io = ImGui::GetIO();
    const bool is_open = menu_open;
    const bool prompt_on = prompt_active.load(std::memory_order_relaxed);
    const bool takes_events = is_open || BbCoopHud::TakesEvents();
    switch (event.type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP: {
        const bool down = event.type == SDL_EVENT_KEY_DOWN;
        if (is_open && (rebinding_action.load(std::memory_order_relaxed) >= 0 ||
                        BbCheats::IsCapturingFlyHotkey())) {
            return true;
        }
        const bool god_key_match =
            down && !event.key.repeat &&
            !BbGameMenu::CapturesInput() && !BbGameMenu::InCaptureCooldown() &&
            (BbSettings::GetKeyBinding(BbSettings::KeyGodMenu).empty()
                 ? (event.key.key == SDLK_INSERT)
                 : MatchesHotkeyBinding(BbSettings::KeyGodMenu, event));
        if (god_key_match || (down && !event.key.repeat && is_open && event.key.key == SDLK_ESCAPE)) {
            SetOpen(god_key_match ? !is_open : false);
            return true;
        }
        // While the modal text prompt (Team Code / Invite Name / Chalice Glyph) is active and the
        // Insert menu is closed, forward all key events directly to WindowSDL's text_active handler
        // so Escape, Enter, Backspace, and Ctrl+V work immediately even over the F2 co-op lobby.
        if (prompt_on && !is_open) {
            return false;
        }
        if (down && !event.key.repeat && !prompt_on &&
            !BbCoopHud::TakesEvents() && TryHandleDebugHotkeys(event)) {
            return true;
        }
        if (down && !BbGameMenu::CapturesInput() && !BbGameMenu::InCaptureCooldown() &&
            BbCoopHud::HandleKeyDown(
                event.key.key, event.key.repeat, takes_events, prompt_on,
                MatchesHotkeyBinding(BbSettings::KeyCoopMenu, event),
                MatchesHotkeyBinding(BbSettings::KeyFreeCamera, event),
                []() -> bool {
                    SetOpen(false);
                    return true;
                })) {
            return true;
        }
        if (!takes_events) {
            if (const ImGuiKey key = KeyFromSdl(event.key.key); !down && key != ImGuiKey_None) {
                io.AddKeyEvent(key, false);
            }
            return false;
        }
        const bool walk_pass = AllowsMenuWalk();
        const SDL_Keycode kc = event.key.key;
        const SDL_Scancode sc = event.key.scancode;
        if (walk_pass &&
            (sc == SDL_SCANCODE_W || sc == SDL_SCANCODE_A || sc == SDL_SCANCODE_S ||
             sc == SDL_SCANCODE_D || sc == SDL_SCANCODE_LALT ||
             kc == SDLK_W || kc == SDLK_A || kc == SDLK_S || kc == SDLK_D || kc == SDLK_LALT)) {
            // Keep WASD + Left Alt out of ImGui (across both EN & RU layouts) while menu walk-through
            // is active so ImGuiConfigFlags_NavEnableKeyboard never steals focus on Alt release.
            return true;
        }
        io.AddKeyEvent(ImGuiMod_Ctrl, (event.key.mod & SDL_KMOD_CTRL) != 0);
        io.AddKeyEvent(ImGuiMod_Shift, (event.key.mod & SDL_KMOD_SHIFT) != 0);
        io.AddKeyEvent(ImGuiMod_Alt, walk_pass ? ((event.key.mod & SDL_KMOD_RALT) != 0)
                                               : ((event.key.mod & SDL_KMOD_ALT) != 0));
        if (const ImGuiKey key = KeyFromSdl(kc); key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        return true;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        const bool down = event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        const u8 button = event.gbutton.button;
        if (is_open && rebinding_action.load(std::memory_order_relaxed) >= 0) {
            return true;
        }
        if (button == SDL_GAMEPAD_BUTTON_LEFT_STICK) {
            l3_down = down;
        } else if (button == SDL_GAMEPAD_BUTTON_RIGHT_STICK) {
            r3_down = down;
        }
        if (down && l3_down && r3_down) {
            SetOpen(!is_open);
            return true;
        }
        if (prompt_on && !is_open) {
            return false;
        }
        if (!takes_events) {
            if (const ImGuiKey key = KeyFromGamepad(button); !down && key != ImGuiKey_None) {
                io.AddKeyEvent(key, false);
            }
            return false;
        }
        if (const ImGuiKey key = KeyFromGamepad(button); key != ImGuiKey_None) {
            io.AddKeyEvent(key, down);
        }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT: {
        // Typed characters: when the modal text prompt is active (and Insert menu is closed),
        // let WindowSDL's text_active handler receive them directly instead of ImGui.
        if (prompt_on && !is_open) {
            return false;
        }
        if (!takes_events) {
            return false;
        }
        io.AddInputCharactersUTF8(event.text.text);
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION: {
        if (!takes_events && !(prompt_on && !is_open)) {
            return false;
        }
        const float density = PixelDensity(event.motion.windowID);
        io.AddMousePosEvent(event.motion.x * density, event.motion.y * density);
        return true;
    }
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP: {
        if (prompt_on && !is_open) {
            if (event.button.button == SDL_BUTTON_LEFT) {
                const float density = PixelDensity(event.button.windowID);
                io.AddMousePosEvent(event.button.x * density, event.button.y * density);
                io.AddMouseButtonEvent(0, event.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
                return true;
            }
            return false;
        }
        const int button = event.button.button == SDL_BUTTON_LEFT    ? 0
                           : event.button.button == SDL_BUTTON_RIGHT  ? 1
                           : event.button.button == SDL_BUTTON_MIDDLE ? 2
                                                                      : -1;
        if (!takes_events) {
            if (button >= 0 && event.type == SDL_EVENT_MOUSE_BUTTON_UP) {
                io.AddMouseButtonEvent(button, false);
            }
            if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                !BbGameMenu::CapturesInput() && !BbGameMenu::InCaptureCooldown() &&
                !BbCoopHud::TakesEvents() &&
                MatchesHotkeyBinding(BbSettings::KeyGodMenu, event)) {
                SetOpen(true);
                return true;
            }
            if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && TryHandleDebugHotkeys(event)) {
                return true;
            }
            if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                !BbGameMenu::CapturesInput() && !BbGameMenu::InCaptureCooldown()) {
                const bool match_coop = MatchesHotkeyBinding(BbSettings::KeyCoopMenu, event);
                const bool match_fc = MatchesHotkeyBinding(BbSettings::KeyFreeCamera, event);
                if ((match_coop || match_fc) &&
                    BbCoopHud::HandleKeyDown(SDLK_UNKNOWN, false, takes_events, prompt_on,
                                             match_coop, match_fc, []() -> bool {
                                                 SetOpen(false);
                                                 return true;
                                             })) {
                    return true;
                }
            }
            return false;
        }
        if (is_open && rebinding_action.load(std::memory_order_relaxed) < 0 &&
            event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
            !BbGameMenu::CapturesInput() && !BbGameMenu::InCaptureCooldown() &&
            MatchesHotkeyBinding(BbSettings::KeyGodMenu, event)) {
            SetOpen(false);
            return true;
        }
        if (is_open && rebinding_action.load(std::memory_order_relaxed) >= 0) {
            if (event.type == SDL_EVENT_MOUSE_BUTTON_UP && event.button.button == SDL_BUTTON_LEFT) {
                io.AddMouseButtonEvent(0, false);
            }
            return true;
        }
        if (button >= 0) {
            const float density = PixelDensity(event.button.windowID);
            io.AddMousePosEvent(event.button.x * density, event.button.y * density);
            io.AddMouseButtonEvent(button, event.type == SDL_EVENT_MOUSE_BUTTON_DOWN);
        }
        return true;
    }
    case SDL_EVENT_MOUSE_WHEEL:
        if (!takes_events) {
            return false;
        }
        if (is_open && rebinding_action.load(std::memory_order_relaxed) >= 0) {
            const float notches =
                event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -event.wheel.y : event.wheel.y;
            if (notches != 0.0f) {
                rebind_wheel_dir = notches > 0.0f ? 1 : -1;
            }
            return true;
        }
        io.AddMouseWheelEvent(event.wheel.x, event.wheel.y);
        return true;
    default:
        return false;
    }
}

void SetBanner(const char* text) {
    {
        std::scoped_lock lock{banner_mutex};
        banner_text = text ? text : "";
    }
    banner_active = text != nullptr && text[0] != 0;
}

void ShowToast(const char* text, float duration_sec) {
    if (!text || !text[0] || !(duration_sec > 0.0f)) {
        toast_until_ns.store(0, std::memory_order_relaxed);
        return;
    }
    {
        std::scoped_lock lock{toast_mutex};
        toast_text = text;
    }
    const auto until = std::chrono::steady_clock::now() +
                       std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::duration<float>(duration_sec));
    toast_until_ns.store(
        std::chrono::duration_cast<std::chrono::nanoseconds>(until.time_since_epoch()).count(),
        std::memory_order_release);
}

bool Visible() {
    static const bool has_autobench = [] {
        const char* e = std::getenv("BB_AUTOBENCH_CMD");
        return e && e[0] != '\0';
    }();
    const bool coop = initialized && BbCoopHud::UpdateVisible();
    const bool lamp_fade = BbLampBonfire::GetFadeAlpha() > 0.001f;
    return initialized && (menu_open || prompt_active || banner_active || lamp_fade ||
                           ToastActiveNow() || ShaderCompilePillActiveNow() ||
                           BbSettings::Get().show_fps || coop || has_autobench);
}

bool MenuOpen() {
    return menu_open;
}

bool AllowsMenuWalk() {
    return menu_open.load(std::memory_order_relaxed) &&
           !BbStats::boot_bake_active.load(std::memory_order_acquire) &&
           !prompt_active.load(std::memory_order_relaxed) &&
           !BbCoopHud::TakesEvents() &&
           !overlay_want_text_input.load(std::memory_order_relaxed) &&
           rebinding_action.load(std::memory_order_relaxed) < 0 &&
           !BbCheats::IsCapturingFlyHotkey();
}

bool CapturesInput() {
    // The text dialog too: keys typed into it (Backspace is the touchpad) stay out of the game.
    return BbStats::boot_bake_active.load(std::memory_order_acquire) || menu_open ||
           prompt_active || BbCoopHud::TakesEvents();
}

int InputCaptureMode() {
    static std::atomic<bool> was_capturing{false};
    static std::atomic<bool> was_menu_walk{false};
    static std::atomic<long long> min_until_ms{0};
    static std::atomic<long long> max_until_ms{0};

    const bool now_cap = CapturesInput();
    const long long now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
    if (now_cap) {
        const bool walk = AllowsMenuWalk();
        was_capturing.store(true, std::memory_order_relaxed);
        was_menu_walk.store(walk, std::memory_order_relaxed);
        return walk ? 2 : 1;
    }
    const bool cooldown_walk = was_menu_walk.load(std::memory_order_relaxed) &&
                               !BbStats::boot_bake_active.load(std::memory_order_acquire) &&
                               !prompt_active.load(std::memory_order_relaxed) &&
                               !BbCoopHud::TakesEvents();
    if (was_capturing.exchange(false, std::memory_order_acq_rel)) {
        min_until_ms.store(now_ms + 220, std::memory_order_relaxed);
        max_until_ms.store(now_ms + 900, std::memory_order_relaxed);
        return cooldown_walk ? 2 : 1;
    }
    if (now_ms < min_until_ms.load(std::memory_order_relaxed)) {
        return cooldown_walk ? 2 : 1;
    }
    if (now_ms < max_until_ms.load(std::memory_order_relaxed)) {
        int num_keys = 0;
        const bool* keys = SDL_WasInit(SDL_INIT_VIDEO) ? SDL_GetKeyboardState(&num_keys) : nullptr;
        const bool key_held =
            keys &&
            ((int(SDL_SCANCODE_RETURN) < num_keys && keys[SDL_SCANCODE_RETURN]) ||
             (int(SDL_SCANCODE_KP_ENTER) < num_keys && keys[SDL_SCANCODE_KP_ENTER]) ||
             (int(SDL_SCANCODE_SPACE) < num_keys && keys[SDL_SCANCODE_SPACE]) ||
             (int(SDL_SCANCODE_ESCAPE) < num_keys && keys[SDL_SCANCODE_ESCAPE]));
        const SDL_MouseButtonFlags mb = SDL_WasInit(SDL_INIT_VIDEO) ? SDL_GetMouseState(nullptr, nullptr) : 0;
        const bool mouse_held = (mb & (SDL_BUTTON_LMASK | SDL_BUTTON_RMASK)) != 0;
        if (key_held || mouse_held) {
            return cooldown_walk ? 2 : 1;
        }
        max_until_ms.store(0, std::memory_order_relaxed);
    }
    was_menu_walk.store(false, std::memory_order_relaxed);
    return 0;
}

bool InputSuppressed() {
    return InputCaptureMode() != 0;
}

void NotePresent(u64 present_ns) {
    if (last_present_ts_ns != 0 && present_ns > last_present_ts_ns) {
        const float ms = float(double(present_ns - last_present_ts_ns) / 1e6);
        last_present_ms = ms;
        if (ms > 0.0f && ms < 1000.0f) {
            frame_ms_avg = frame_ms_avg == 0.0f ? ms : frame_ms_avg * 0.95f + ms * 0.05f;
            present_ms_sum_accum += double(ms);
            present_ms_sq_sum_accum += double(ms) * double(ms);
            ++present_ms_count_accum;
            if (log_frame_ms_cnt < log_frame_ms_buf.size()) {
                log_frame_ms_buf[log_frame_ms_cnt++] = ms;
            }
            if (ms > log_max_frame_ms) {
                log_max_frame_ms = ms;
            }
            AbSnapshotNotePresent(ms);
        }
    }
    last_present_ts_ns = present_ns;
    // BB_FPS_PRINT=1: the present rate every 5 s on stdout, without the cost of BB_FRAME_STATS
    // (its timers are in the draw path): to measure as players run the game.
    static const bool fps_print = [] {
        const char* env = std::getenv("BB_FPS_PRINT");
        return env && env[0] == '1';
    }();
    if (fps_print) {
        static u64 window_start_ns = present_ns;
        static std::uint64_t presents = 0;
        ++presents;
        if (present_ns > window_start_ns) {
            const double s = double(present_ns - window_start_ns) / 1e9;
            if (s >= 5.0) {
                std::printf("Present rate: %.1f FPS over %.1f s\n", double(presents) / s, s);
                std::fflush(stdout);
                window_start_ns = present_ns;
                presents = 0;
            }
        }
    }
}

// ImGui_ImplVulkan_RenderDrawData only touches the Vulkan graphics queue (vkQueueSubmit) when
// draw_data->Textures contains a texture with Status != ImTextureStatus_OK (font/atlas upload).
// Skipping Scheduler::submit_mutex on steady-state frames prevents 8-10 ms RecordPresent stalls
// against draw_scheduler's vkQueueSubmit on shared graphics+present queues (Windows NVIDIA).
[[nodiscard]] bool ImGuiNeedsQueueSubmit(const ImDrawData* draw_data) noexcept {
    if (!draw_data || !draw_data->Textures) {
        return false;
    }
    for (const ImTextureData* tex : *draw_data->Textures) {
        if (tex && tex->Status != ImTextureStatus_OK) {
            return true;
        }
    }
    return false;
}

void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent, vk::Rect2D game) {
    if (game.extent.width == 0 || game.extent.height == 0) {
        game = vk::Rect2D{{0, 0}, extent};
    }
    const float ms = last_present_ms;
    static const bool explicit_hud_env = [] {
        const char* log_sec = std::getenv("BB_HUD_LOG_SEC");
        const char* hud_file = std::getenv("BB_HUD_FILE");
        const char* ab_cmd = std::getenv("BB_AUTOBENCH_CMD");
        return (log_sec && log_sec[0] != '\0') ||
               (hud_file && hud_file[0] != '\0' && hud_file[0] != '0') ||
               (ab_cmd && ab_cmd[0] != '\0');
    }();
    static const bool has_menu_keys_file = [] {
        const char* e = std::getenv("BB_MENU_KEYS_FILE");
        return e && e[0] != '\0';
    }();
    const bool hud_telemetry =
        BbSettings::Get().show_fps.load(std::memory_order_relaxed) ||
        menu_open.load(std::memory_order_relaxed) ||
        IsAbTelemetrySnapshotActive() ||
        BbFrameTrace::ShouldRequestPresentTiming() || BbStats::enabled || explicit_hud_env;
    const bool prev_telemetry =
        BbStats::hud_telemetry_active.exchange(hud_telemetry, std::memory_order_relaxed);
    if (hud_telemetry != prev_telemetry) {
        gx_adhoc_opt_set_telemetry_enabled(hud_telemetry ? 1u : 0u);
    }
    if (hud_telemetry && !prev_telemetry) {
        WakeTelemetrySensors();
    }
    if (hud_telemetry) {
        TickTelemetryAndHud();
    }
    if (has_menu_keys_file && initialized) {
        std::scoped_lock lock{imgui_mutex};
        ScriptedKeys();
    }
    if (initialized) {
        const bool need_grimoire_now =
            menu_open.load(std::memory_order_relaxed) ||
            prompt_active.load(std::memory_order_relaxed) ||
            banner_active.load(std::memory_order_relaxed) || BbCoopHud::UpdateVisible();
        // Always pre-warm lightweight Stage-1 Grimoire chrome + serif font once on a low-priority
        // background thread (~40 ms CPU, after boot shader prewarm settles) so pressing Insert
        // opens the Native Grimoire instantaneously on Frame 1 with zero plain-ImGui flash and
        // zero mid-gameplay Vulkan queue stalls (no FlushPendingTextures).
        BbCoopHud::KickAsyncPreload(/*bypass_delay=*/need_grimoire_now);
        if (BbCoopHud::HasReadyAsyncPreload()) {
            std::scoped_lock lock{imgui_mutex};
            BbCoopHud::CommitAsyncPreloadIfReady();
        }
    }
    if (!Visible()) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    std::scoped_lock lock{imgui_mutex};
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(float(extent.width), float(extent.height));
    io.DeltaTime = ms > 0.0f && ms < 1000.0f ? ms / 1000.0f : 1.0f / 60.0f;
    // UI scale follows the display height (1080p = 1).
    const float scale = std::max(float(extent.height) / 1080.0f, 0.75f);
    if (std::abs(scale - base_scale) > 0.01f) {
        ImGuiStyle& style = ImGui::GetStyle();
        style.ScaleAllSizes(scale / base_scale);
        style.FontScaleMain = scale;
        base_scale = scale;
    }

    // Transform ImGui palette between SDR sRGB and Rec.2020 ST.2084 PQ (at Paper White)
    // whenever the HDR10 swapchain activates or deactivates so the overlay never turns neon-blue.
    {
        static bool sdr_colors_saved = false;
        static ImVec4 sdr_colors[ImGuiCol_COUNT];
        static bool last_hdr_active = false;
        static float last_hdr_pw = -1.0f;
        ImGuiStyle& style = ImGui::GetStyle();
        if (!sdr_colors_saved) {
            std::memcpy(sdr_colors, style.Colors, sizeof(sdr_colors));
            sdr_colors_saved = true;
        }
        const auto& cfg = BbSettings::Get();
        const bool hdr_on = cfg.hdr_swapchain_active.load(std::memory_order_relaxed);
        const float pw = std::clamp(cfg.hdr_ui_nits.load(std::memory_order_relaxed), 80.0f, 500.0f);
        if (hdr_on != last_hdr_active || (hdr_on && std::abs(pw - last_hdr_pw) > 1.0f)) {
            if (!hdr_on) {
                std::memcpy(style.Colors, sdr_colors, sizeof(sdr_colors));
            } else {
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
                for (int ci = 0; ci < ImGuiCol_COUNT; ++ci) {
                    const ImVec4 c = sdr_colors[ci];
                    const float lr = srgb_to_lin(c.x);
                    const float lg = srgb_to_lin(c.y);
                    const float lb = srgb_to_lin(c.z);
                    const float r2020 = std::max(0.0f, 0.6274039f * lr + 0.3292830f * lg + 0.0433131f * lb);
                    const float g2020 = std::max(0.0f, 0.0690973f * lr + 0.9195404f * lg + 0.0113623f * lb);
                    const float b2020 = std::max(0.0f, 0.0163914f * lr + 0.0880133f * lg + 0.8955953f * lb);
                    style.Colors[ci] = ImVec4(nits_to_pq(r2020 * pw),
                                              nits_to_pq(g2020 * pw),
                                              nits_to_pq(b2020 * pw), c.w);
                }
            }
            last_hdr_active = hdr_on;
            last_hdr_pw = pw;
        }
    }

    BbCoopHud::SyncFrame(base_scale, menu_open);
    BbCoopHud::PrepareTextures(menu_open, false);
    if (menu_open || prompt_active || banner_active ||
        BbSettings::Get().show_fps.load(std::memory_order_relaxed)) {
        // Non-blocking Grimoire art hook: commits once bb:ArtPreload finishes, otherwise kicks
        // background decode and renders clean fallback UI for a few frames (0 ms stall).
        BbCoopHud::EnsureGrimoireArt();
    }
    if (BbGrimoireArt::HasPendingUploads()) {
        BbGrimoireArt::TrickleUpload();
    }

    if (prompt_active.load(std::memory_order_relaxed) && !menu_open &&
        prompt_sync_mouse.exchange(false, std::memory_order_acq_rel)) {
        prompt_hovered_btn = -1;
        if (SDL_Window* window = SDL_GetMouseFocus()) {
            float mx = 0.0f, my = 0.0f;
            SDL_GetMouseState(&mx, &my);
            const float density = PixelDensity(SDL_GetWindowID(window));
            io.AddMousePosEvent(mx * density, my * density);
        }
    }

    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    BbCoopHud::Draw(game, menu_open, false);
    const auto& overlay_s = BbSettings::Get();
    if (overlay_s.show_fps &&
        (!menu_open || overlay_s.show_additional_debug.load(std::memory_order_relaxed))) {
        FpsCounter();
    }
    if (menu_open) {
        Menu();
    }
    if (prompt_active && !menu_open) {
        TextPrompt();
    }
    if (banner_active) {
        std::string text;
        {
            std::scoped_lock banner_lock{banner_mutex};
            text = banner_text;
        }
        auto* draw = ImGui::GetForegroundDrawList();
        ImFont* ui_font = BbCoopHud::GrimoireFont();
        if (!ui_font) {
            ui_font = ImGui::GetFont();
        }
        const float px = 19.0f * base_scale;
        const ImVec2 size = ui_font->CalcTextSizeA(px, FLT_MAX, 0.0f, text.c_str());
        const float pad_x = 24.0f * base_scale;
        const float pad_y = 11.0f * base_scale;
        const ImVec2 at{std::floor((io.DisplaySize.x - size.x) * 0.5f),
                        std::floor(io.DisplaySize.y * 0.82f)};
        const ImVec2 p0{at.x - pad_x, at.y - pad_y};
        const ImVec2 p1{at.x + size.x + pad_x, at.y + size.y + pad_y};
        BbGrimoireArt::SetMasterAlpha(1.0f);
        if (BbGrimoireArt::IsReady() && BbGrimoireArt::Has(BbGrimoireArt::Piece::RowNormal)) {
            BbGrimoireArt::DrawPiece(draw, BbGrimoireArt::Piece::RowNormal, p0, p1, 0.90f,
                                     SwapchainCol32(215, 204, 186, 1.0f));
            if (BbGrimoireArt::Has(BbGrimoireArt::Piece::TitleRuleCurl)) {
                BbGrimoireArt::DrawTitleUnderline(draw, p0.x + 14.0f * base_scale,
                                                  p1.x - 14.0f * base_scale, p1.y + 1.0f,
                                                  base_scale, 0.72f);
            }
        } else {
            draw->AddRectFilled(p0, p1, SwapchainCol32(10, 9, 8, 0.78f), 4.0f * base_scale);
            draw->AddRect(p0, p1, SwapchainCol32(158, 138, 96, 0.55f), 4.0f * base_scale, 0,
                          1.0f * base_scale);
        }
        DrawSerifShadowText(draw, ui_font, px, {at.x, std::floor(at.y + 2.0f * base_scale)},
                            SwapchainCol32(240, 230, 208, 0.98f), text.c_str(), 0.85f,
                            1.6f * base_scale);
    }
    if (const long long until = toast_until_ns.load(std::memory_order_acquire); until > 0) {
        const long long now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     now.time_since_epoch())
                                     .count();
        const float rem_sec = float(double(until - now_ns) * 1e-9);
        if (rem_sec > 0.0f) {
            std::string text;
            {
                std::scoped_lock toast_lock{toast_mutex};
                text = toast_text;
            }
            const float alpha = std::clamp(rem_sec / 0.45f, 0.0f, 1.0f);
            auto* draw = ImGui::GetForegroundDrawList();
            ImFont* ui_font = BbCoopHud::GrimoireFont();
            if (!ui_font) {
                ui_font = ImGui::GetFont();
            }
            const float px = 19.0f * base_scale;
            const ImVec2 size = ui_font->CalcTextSizeA(px, FLT_MAX, 0.0f, text.c_str());
            const float pad_x = 24.0f * base_scale;
            const float pad_y = 11.0f * base_scale;
            const ImVec2 at{std::floor((io.DisplaySize.x - size.x) * 0.5f),
                            std::floor(io.DisplaySize.y * 0.070f)};
            const ImVec2 p0{at.x - pad_x, at.y - pad_y};
            const ImVec2 p1{at.x + size.x + pad_x, at.y + size.y + pad_y};
            BbGrimoireArt::SetMasterAlpha(alpha);
            if (BbGrimoireArt::IsReady() && BbGrimoireArt::Has(BbGrimoireArt::Piece::RowNormal)) {
                BbGrimoireArt::DrawPiece(draw, BbGrimoireArt::Piece::RowNormal, p0, p1, 0.90f,
                                         SwapchainCol32(214, 202, 182, 1.0f));
                if (BbGrimoireArt::Has(BbGrimoireArt::Piece::GoldFlare)) {
                    BbGrimoireArt::DrawPiece(draw, BbGrimoireArt::Piece::GoldFlare,
                                             {p0.x + 12.0f * base_scale, p0.y - 4.0f * base_scale},
                                             {p1.x - 12.0f * base_scale, p1.y + 4.0f * base_scale},
                                             0.24f, SwapchainCol32(242, 208, 134, 1.0f));
                }
                if (BbGrimoireArt::Has(BbGrimoireArt::Piece::DividerOrn)) {
                    BbGrimoireArt::DrawOrnateDivider(draw, p0.x + 12.0f * base_scale,
                                                     p1.x - 12.0f * base_scale,
                                                     p0.y - 1.5f * base_scale, base_scale * 0.82f,
                                                     false, 0.62f);
                }
                if (BbGrimoireArt::Has(BbGrimoireArt::Piece::TitleRuleCurl)) {
                    BbGrimoireArt::DrawTitleUnderline(draw, p0.x + 18.0f * base_scale,
                                                      p1.x - 18.0f * base_scale, p1.y + 1.0f,
                                                      base_scale, 0.75f);
                }
            } else {
                draw->AddRectFilled(p0, p1, SwapchainCol32(14, 12, 10, 0.85f * alpha),
                                    4.0f * base_scale);
                draw->AddRect(p0, p1, SwapchainCol32(184, 152, 92, 0.82f * alpha),
                              4.0f * base_scale, 0, 1.2f * base_scale);
            }
            BbGrimoireArt::SetMasterAlpha(1.0f);
            // Optical vertical centering: counterbalances font.gfx descender padding and the top
            // DividerOrn filigree so capital-heavy toast text sits visually dead-center.
            DrawSerifShadowText(draw, ui_font, px, {at.x, std::floor(at.y + 3.0f * base_scale)},
                                SwapchainCol32(242, 232, 210, alpha), text.c_str(), 0.85f * alpha,
                                1.6f * base_scale);
        } else {
            toast_until_ns.store(0, std::memory_order_relaxed);
        }
    }
    {
        const long long now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     now.time_since_epoch())
                                     .count();
        std::uint32_t pill_done = 0, pill_total = 0;
        float pill_alpha = 0.0f;
        if (PollShaderCompilePill(now_ns, pill_done, pill_total, pill_alpha) &&
            pill_alpha > 0.01f && pill_total > 0u) {
            const unsigned pct =
                std::min(100u, static_cast<unsigned>(
                                   (static_cast<std::uint64_t>(pill_done) * 100ull) / pill_total));
            char label_buf[96];
            std::snprintf(label_buf, sizeof(label_buf), "%s (%u%%)",
                          BbSettings::MenuText("Compiling shaders...", "Компиляция шейдеров..."),
                          pct);
            const char* label = label_buf;
            auto* draw = ImGui::GetForegroundDrawList();
            ImFont* ui_font = BbCoopHud::GrimoireFont();
            if (!ui_font) {
                ui_font = ImGui::GetFont();
            }
            const float px = 18.0f * base_scale;
            const ImVec2 text_size = ui_font->CalcTextSizeA(px, FLT_MAX, 0.0f, label);
            const bool has_mark =
                BbGrimoireArt::IsReady() &&
                BbGrimoireArt::Has(BbGrimoireArt::Piece::HunterMarkWhite);
            const float mark_w = has_mark ? 18.0f * base_scale : 0.0f;
            const float mark_gap = has_mark ? 9.0f * base_scale : 0.0f;
            const float pad_x = 15.0f * base_scale;
            const float pad_y = 9.0f * base_scale;
            const float margin = 20.0f * base_scale;
            const float box_w = pad_x * 2.0f + mark_w + mark_gap + text_size.x;
            const float box_h = std::max(text_size.y + pad_y * 2.0f, 38.0f * base_scale);
            const ImVec2 p0{margin, std::floor(io.DisplaySize.y - margin - box_h)};
            const ImVec2 p1{std::floor(p0.x + box_w), std::floor(p0.y + box_h)};

            BbGrimoireArt::SetMasterAlpha(pill_alpha);
            if (BbGrimoireArt::IsReady() && BbGrimoireArt::Has(BbGrimoireArt::Piece::RowNormal)) {
                BbGrimoireArt::DrawPiece(draw, BbGrimoireArt::Piece::RowNormal, p0, p1, 0.84f,
                                         SwapchainCol32(204, 194, 178, 1.0f));
            } else {
                draw->AddRectFilled(p0, p1, SwapchainCol32(12, 11, 10, 0.82f * pill_alpha),
                                    4.0f * base_scale);
                draw->AddRect(p0, p1, SwapchainCol32(150, 134, 100, 0.50f * pill_alpha),
                              4.0f * base_scale, 0, 1.0f * base_scale);
            }
            if (has_mark) {
                const float mark_h = 26.0f * base_scale;
                const float my = std::floor(p0.y + (box_h - mark_h) * 0.5f);
                BbGrimoireArt::DrawPiece(draw, BbGrimoireArt::Piece::HunterMarkWhite,
                                         {p0.x + pad_x, my},
                                         {p0.x + pad_x + mark_w, my + mark_h}, 0.88f,
                                         SwapchainCol32(232, 210, 160, 1.0f));
            }
            BbGrimoireArt::SetMasterAlpha(1.0f);
            DrawSerifShadowText(draw, ui_font, px,
                                {std::floor(p0.x + pad_x + mark_w + mark_gap),
                                 std::floor(p0.y + (box_h - text_size.y) * 0.5f + 1.5f * base_scale)},
                                SwapchainCol32(234, 226, 208, 0.94f * pill_alpha), label,
                                0.80f * pill_alpha, 1.4f * base_scale);
        }
    }
    if (const float lamp_fade = BbLampBonfire::GetFadeAlpha(); lamp_fade > 0.001f) {
        const int a = std::clamp(static_cast<int>(lamp_fade * 255.0f + 0.5f), 0, 255);
        ImGui::GetForegroundDrawList()->AddRectFilled({0.0f, 0.0f}, io.DisplaySize,
                                                      IM_COL32(0, 0, 0, a));
    }
    ImGui::Render();
    BbCoopHud::Draw3dMap(cmdbuf);

    const vk::RenderingAttachmentInfo attachment{
        .imageView = view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    cmdbuf.beginRendering(vk::RenderingInfo{
        .renderArea = {{0, 0}, extent},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    });
    {
        ImDrawData* draw_data = ImGui::GetDrawData();
        std::unique_lock<std::mutex> submit_lock;
        if (ImGuiNeedsQueueSubmit(draw_data)) {
            submit_lock = std::unique_lock<std::mutex>{Vulkan::Scheduler::submit_mutex};
        }
        ImGui_ImplVulkan_RenderDrawData(draw_data, cmdbuf);
    }
    cmdbuf.endRendering();
}

void RenderBootBake(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent,
                    float fade_alpha) {
    if (!initialized || extent.width == 0 || extent.height == 0 || fade_alpha <= 0.001f) {
        return;
    }
    std::scoped_lock lock{imgui_mutex};
    if (!initialized) {
        return;
    }

    // Lazily decode only Bloodborne's official serif font (`font.gfx`) and forged crimson gauge
    // (`MENU_Common_00091`) once (~25 ms, zero cost on warm launches).
    BbCoopHud::EnsureBootArt();

    static auto last_tick = std::chrono::steady_clock::now();
    static float smooth_pct = 0.0f;
    const auto now = std::chrono::steady_clock::now();
    const float dt =
        std::clamp(std::chrono::duration<float>(now - last_tick).count(), 0.001f, 0.1f);
    last_tick = now;

    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(float(extent.width), float(extent.height));
    io.DeltaTime = dt;
    const float scale = std::max(float(extent.height) / 1080.0f, 0.75f);
    if (std::abs(scale - base_scale) > 0.01f) {
        ImGuiStyle& style = ImGui::GetStyle();
        style.ScaleAllSizes(scale / base_scale);
        style.FontScaleMain = scale;
        base_scale = scale;
    }

    const u32 phase = BbStats::boot_bake_phase.load(std::memory_order_acquire);
    const u32 raw_pct = std::min(BbStats::boot_bake_pct.load(std::memory_order_relaxed), 100u);
    const float target_pct = static_cast<float>(raw_pct);
    if (target_pct >= 100.0f) {
        smooth_pct = 100.0f;
    } else if (target_pct > smooth_pct) {
        smooth_pct =
            std::min(target_pct, smooth_pct + std::max(14.0f * dt,
                                                       (target_pct - smooth_pct) *
                                                           std::min(1.0f, dt * 11.0f)));
    }
    const float frac = std::clamp(smooth_pct * 0.01f, 0.0f, 1.0f);

    const char* phase_label = nullptr;
    switch (phase) {
    case 0:
        phase_label = BbSettings::MenuText("Loading shader cache...", "Загрузка кэша шейдеров...");
        break;
    case 1:
        phase_label = BbSettings::MenuText("Compiling shaders...", "Компиляция шейдеров...");
        break;
    case 2:
        phase_label = BbSettings::MenuText("Compiling shader variants...",
                                           "Компиляция вариантов шейдеров...");
        break;
    case 3:
        phase_label = BbSettings::MenuText("Building graphics pipelines...",
                                           "Сборка графических пайплайнов...");
        break;
    default:
        phase_label = BbSettings::MenuText("Saving shader cache...", "Сохранение кэша шейдеров...");
        break;
    }

    char pct_buf[16];
    std::snprintf(pct_buf, sizeof(pct_buf), "%u%%", raw_pct);

    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    {
        auto* draw = ImGui::GetForegroundDrawList();
        ImFont* ui_font = BbCoopHud::GrimoireFont();
        if (!ui_font) {
            ui_font = ImGui::GetFont();
        }
        const float W = io.DisplaySize.x;
        const float H = io.DisplaySize.y;

        // Soft bottom atmospheric vignette so text stays razor-sharp over the Hunter art
        // with zero box border or clutter.
        const ImU32 vig_top = SwapchainCol32(0, 0, 0, 0.0f);
        const ImU32 vig_bot = SwapchainCol32(0, 0, 0, 0.80f * fade_alpha);
        draw->AddRectFilledMultiColor({0.0f, H * 0.72f}, {W, H}, vig_top, vig_top, vig_bot,
                                      vig_bot);

        const float bar_w = std::min(W * 0.44f, 780.0f * scale);
        const float bar_h = 22.0f * scale;
        const float bar_x0 = std::floor((W - bar_w) * 0.5f);
        const float bar_x1 = bar_x0 + bar_w;
        const float bar_y0 = std::floor(H * 0.845f);
        const float bar_y1 = bar_y0 + bar_h;

        // Minimalist phase label (left) and clean percentage only (right) in official game serif.
        const float label_px = 24.0f * scale;
        const float pct_px = 26.0f * scale;
        const ImVec2 label_sz = ui_font->CalcTextSizeA(label_px, FLT_MAX, 0.0f, phase_label);
        const ImVec2 pct_sz = ui_font->CalcTextSizeA(pct_px, FLT_MAX, 0.0f, pct_buf);
        const float label_y = std::floor(bar_y0 - label_sz.y - 8.0f * scale);
        const float pct_y = std::floor(bar_y0 - pct_sz.y - 7.0f * scale);

        DrawSerifShadowText(draw, ui_font, label_px, {bar_x0 + 4.0f * scale, label_y},
                            SwapchainCol32(238, 229, 210, 0.96f * fade_alpha), phase_label,
                            0.88f * fade_alpha, 2.0f * scale);
        DrawSerifShadowText(draw, ui_font, pct_px, {bar_x1 - 4.0f * scale - pct_sz.x, pct_y},
                            SwapchainCol32(226, 204, 152, 0.98f * fade_alpha), pct_buf,
                            0.88f * fade_alpha, 2.0f * scale);

        // Authentic Bloodborne forged crimson HP gauge (`MENU_Common_00091`: 3-slice forged frame
        // + Old Blood Crimson fill), with clean fallback if `common.tpf.dcx` is absent.
        const ImU32 frame_tint = SwapchainCol32(242, 232, 214, 0.98f * fade_alpha);
        const ImU32 fill_tint = SwapchainCol32(255, 224, 220, 0.98f * fade_alpha);
        const bool drew_native = BbCoopHud::DrawGameGaugeBar(
            draw, {bar_x0, bar_y0}, bar_w, bar_h, frac, frame_tint, fill_tint);
        if (!drew_native) {
            const float rounding = 3.0f * scale;
            draw->AddRectFilled({bar_x0, bar_y0}, {bar_x1, bar_y1},
                                SwapchainCol32(18, 14, 14, 0.94f * fade_alpha), rounding);
            if (frac > 0.002f) {
                const float fill_x1 = std::min(bar_x0 + std::max(bar_w * frac, bar_h), bar_x1);
                draw->AddRectFilledMultiColor(
                    {bar_x0 + 3.0f * scale, bar_y0 + 3.0f * scale},
                    {fill_x1 - 3.0f * scale, bar_y1 - 3.0f * scale},
                    SwapchainCol32(124, 20, 20, 0.98f * fade_alpha),
                    SwapchainCol32(198, 44, 38, 1.0f * fade_alpha),
                    SwapchainCol32(174, 34, 30, 1.0f * fade_alpha),
                    SwapchainCol32(104, 16, 16, 0.98f * fade_alpha));
            }
            draw->AddRect({bar_x0, bar_y0}, {bar_x1, bar_y1},
                          SwapchainCol32(146, 134, 114, 0.80f * fade_alpha), rounding, 0,
                          1.2f * scale);
        }

        // Subtle warm crimson glint right at the leading edge of the fill.
        if (frac > 0.01f && frac < 0.995f) {
            const float inner_l = bar_x0 + 7.0f * scale;
            const float inner_r = bar_x1 - 5.0f * scale;
            const float tip_x = inner_l + (inner_r - inner_l) * frac;
            const float tip_y = (bar_y0 + bar_y1) * 0.5f;
            const float gr = 12.0f * scale;
            draw->AddCircleFilled({tip_x, tip_y}, gr,
                                  SwapchainCol32(238, 108, 92, 0.22f * fade_alpha), 20);
            draw->AddCircleFilled({tip_x, tip_y}, gr * 0.45f,
                                  SwapchainCol32(255, 194, 168, 0.32f * fade_alpha), 16);
        }
    }
    ImGui::Render();

    const vk::RenderingAttachmentInfo attachment{
        .imageView = view,
        .imageLayout = vk::ImageLayout::eColorAttachmentOptimal,
        .loadOp = vk::AttachmentLoadOp::eLoad,
        .storeOp = vk::AttachmentStoreOp::eStore,
    };
    cmdbuf.beginRendering(vk::RenderingInfo{
        .renderArea = {{0, 0}, extent},
        .layerCount = 1,
        .colorAttachmentCount = 1,
        .pColorAttachments = &attachment,
    });
    {
        ImDrawData* draw_data = ImGui::GetDrawData();
        std::unique_lock<std::mutex> submit_lock;
        if (ImGuiNeedsQueueSubmit(draw_data)) {
            submit_lock = std::unique_lock<std::mutex>{Vulkan::Scheduler::submit_mutex};
        }
        ImGui_ImplVulkan_RenderDrawData(draw_data, cmdbuf);
    }
    cmdbuf.endRendering();
}

} // namespace BbOverlay

#ifndef BB_HOST_EXPORT
#define BB_HOST_EXPORT
#endif

extern "C" BB_HOST_EXPORT void bbgpu_overlay_banner(const char* text) {
    BbOverlay::SetBanner(text);
}

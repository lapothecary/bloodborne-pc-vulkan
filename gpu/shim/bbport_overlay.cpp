// SPDX-License-Identifier: GPL-2.0-or-later
#include "bbport_overlay.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <dlfcn.h>
#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned long __stdcall GetCurrentProcessId(void);
extern "C" __declspec(dllimport) void* __stdcall GetCurrentThread(void);
extern "C" __declspec(dllimport) int __stdcall SetThreadPriority(void* hThread, int nPriority);
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
extern "C" void runtime_wait_report(double frames);
#endif

#include <SDL3/SDL.h>
#include "../bbcoop_api.h"
#include "bb_golden_engine.h"
#include "bbport_chalice_catalog.h"
#include "bbport_camera_follow.h"
#include "bbport_coop_hud.h"
#include "bbport_game_menu.h"
#include "bbport_lamp_bonfire.h"
#include "bbport_guest_hooks.h"
#include "bbport_fast_load.h"
#include "bbport_frame_rate.h"
#include "bbport_frame_trace.h"
#include "bbport_gem_studio.h"
#include "bbport_item_spawner.h"
#include "bbport_respec.h"
#include "bbport_cheats.h"
#include "common/path_util.h"
#include "coop_ui/bbport_god_menu_grimoire.h"
#include "coop_ui/bbport_grimoire_art.h"
#include "sdl_window.h"
#include "cloth_exp/cloth_exp_registry.h"
#include "cloth_exp/cloth_exp_xpbd.h"
#include "game_engine/game_engine_adhoc_gx.h"
#include "game_engine/game_engine_gfx_loc.h"
#include "game_engine/game_engine_havok.h"
#include "game_engine/game_engine_menu.h"
#include "game_engine/game_engine_movemap.h"
#include "game_engine/game_engine_registry.h"
#include "render/bb_draw_bisect.h"
#include "render/runtime.h"
#include "render/vk_bindless_registry.h"
#include "render/vk_clustered_lights.h"
#include "render/vk_gbuf_mdi.h"
#include "render/vk_gpu_skinning.h"
#include "render/vk_shadow_mdi.h"
#include "render/vk_static_mesh_registry.h"
#include "shader/backend/spirv/native_shaders.h"

namespace Vulkan {
void StartSfxFireDump(u32 duration_ms = 5000u) noexcept;
[[nodiscard]] bool IsSfxFireDumpActive() noexcept;
[[nodiscard]] u32 GetSfxFireDumpLastCount() noexcept;
} // namespace Vulkan
#include "bbport_sections.h"
#include "bbport_settings.h"
#include "bbport_system_info.h"
#include "bbport_toggles.h"
#include "bbport_ui_sfx.h"
#include "render/cpu2_opt.h"
#include "render/native_cmd_stream.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_vulkan.h"
#include "vulkan/instance.h"
#include "vulkan/low_latency.h"
#include "render/direct_shaders.h"
#include "render/scheduler.h"
#include "render/vk_gpu_profiler.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"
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

extern "C" void runtime_restart(void); // bb-probe (probe.c)
extern "C" int runtime_pad_prompt_device(void);

namespace BbOverlay {

namespace {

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
    long long async_burst_start_ns = 0;
    long long fade_until_ns = 0;
};
ShaderCompilePillState compile_pill{};

bool PollShaderCompilePill(long long now_ns, std::uint32_t& out_done, std::uint32_t& out_total,
                           float& out_alpha) {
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
    // 3. Runtime async PipelineCompiler bursts (only surface if >= 3 in-flight or active >= 120 ms)
    {
        const std::uint32_t sub = BbStats::shader_async_submitted.load(std::memory_order_relaxed);
        const std::uint32_t cmp = BbStats::shader_async_completed.load(std::memory_order_relaxed);
        const std::uint32_t pending = sub - cmp;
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
            }
            compile_pill.async_batch_base = cmp;
        } else {
            if (compile_pill.async_burst_start_ns == 0) {
                compile_pill.async_burst_start_ns = now_ns;
            }
            if (!active_now) {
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

struct HudBreakdown;
void StartAbTelemetrySnapshot() noexcept;
bool IsAbTelemetrySnapshotActive() noexcept;
void GetAbTelemetrySnapshotUiState(int& out_state, std::uint32_t& out_progress,
                                   std::uint32_t& out_target, std::uint32_t& out_last_id,
                                   bool& out_has_text) noexcept;
std::string GetLastAbTelemetrySnapshotPath();
std::string CopyLastAbTelemetrySnapshot();
void AbSnapshotNotePresent(float ms) noexcept;
void TickAbTelemetrySnapshot(HudBreakdown& h);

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
template <typename T>
void Store(std::atomic<T>& target, T value, bool changed) {
    if (changed) {
        target = value;
        MarkDirty();
    }
}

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

// Shared Settings tab body rendered by both Classic (ImGui) and Native (Grimoire) God Menu themes.
void DrawSettingsTabBody(bool& keep_open) {
    auto& s = BbSettings::Get();
            ToyPadSection();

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
                    ? BbSettings::MenuText("Active: 10-bit ST.2084 PQ (Pre-Tonemap FP16)",
                                           "Активно: 10-бит ST.2084 PQ (Pre-Tonemap FP16)")
                    : BbSettings::MenuText("Active: 10-bit ST.2084 PQ (BT.2390 ITMO)",
                                           "Активно: 10-бит ST.2084 PQ (BT.2390 ITMO)"));
        } else {
            ImGui::TextColored(
                ImVec4(1.0f, 0.72f, 0.30f, 1.0f), "%s",
                BbSettings::MenuText(
                    "HDR10 swapchain not advertised by display (enable HDR in OS / Wayland)",
                    "Дисплей не отдал HDR10 swapchain (включи HDR в настройках ОС / Wayland)"));
        }
        Checkbox(BbSettings::MenuText("Pre-Tonemap Native HDR10 (FP16 Highlights)",
                                      "Нативный Pre-Tonemap HDR10 (FP16 хайлайты)"),
                 s.hdr_native);
        Hint(BbSettings::MenuText(
            "Captures true unclipped FP16 scene radiance before tonemapping (post-AA/upscaling) "
            "preserving fiery chromaticity and locking HUD & menus strictly to Paper White.",
            "Захватывает настоящий линейный FP16 свет до тонмаппинга (после сглаживания/апскейла), "
            "сохраняя насыщенный цвет огня и фиксируя HUD и меню строго на уровне Paper White."));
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
        const float os_peak = s.display_hdr_peak_nits.load(std::memory_order_relaxed);
        if (os_peak >= 300.0f) {
            ImGui::SameLine();
            ImGui::TextDisabled(BbSettings::MenuText("(Display: %.0f)", "(Экран: %.0f)"),
                                double(os_peak));
        }
        float paper_white = s.hdr_paper_white.load(std::memory_order_relaxed);
        ImGui::SetNextItemWidth(220.0f * base_scale);
        if (ImGui::SliderFloat(
                BbSettings::MenuText("Paper White / UI (nits)", "Белый / интерфейс (нит)"),
                &paper_white, 80.0f, 500.0f, "%.0f nit")) {
            paper_white = std::round(std::clamp(paper_white, 80.0f, 500.0f) / 10.0f) * 10.0f;
            s.hdr_paper_white.store(paper_white, std::memory_order_relaxed);
            s.hdr_paper_white_chosen.store(true, std::memory_order_relaxed);
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            BbSettings::Save();
        }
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

    ImGui::SeparatorText(BbSettings::MenuText("Effects & Lighting", "Эффекты и освещение"));
    {
        const char* ao_labels[4] = {
            BbSettings::MenuText("Off", "Выкл"),
            BbSettings::MenuText("Default", "Стандарт"),
            BbSettings::MenuText("XeGTAO", "XeGTAO"),
            BbSettings::MenuText("VBAO", "VBAO"),
        };
        const int ao_mode = BbSettings::EffectiveAoMode();
        const int ao_algo = BbSettings::EffectiveAoAlgorithm();
        int cur_ui = 0;
        if (ao_mode == 1) {
            cur_ui = 1;
        } else if (ao_mode >= 2) {
            cur_ui = (ao_algo == 2) ? 2 : 3;
        }
        if (ImGui::BeginCombo(
                BbSettings::MenuText("Ambient occlusion", "Затенение (AO)"),
                ao_labels[cur_ui])) {
            for (int k = 0; k < 4; ++k) {
                if (ImGui::Selectable(ao_labels[k], cur_ui == k)) {
                    if (k == 0) {
                        BbSettings::SetAoMode(0);
                    } else if (k == 1) {
                        BbSettings::SetAoMode(1);
                    } else {
                        BbSettings::Get().ao_algo.store((k == 2) ? 2 : 1,
                                                        std::memory_order_relaxed);
                        BbSettings::SetAoMode(2);
                    }
                    BbGuestHooks::ApplyGameEffects();
                    BbSettings::Save();
                    BbSysInfo::LogSettingsIfChanged();
                }
            }
            ImGui::EndCombo();
        }
        Hint(BbSettings::MenuText(
            "Off: disables AO. Default: original lightweight SSAO. XeGTAO: fast full-resolution "
            "horizon AO with slightly deeper contrast. VBAO (recommended): physically based "
            "visibility bitmask AO with finite thickness for natural cloth, hood, and room shading.",
            "Выкл: отключает AO. Стандарт: оригинальный лёгкий SSAO. XeGTAO: быстрый полноразмерный "
            "горизонтный AO с чуть более глубоким контрастом. VBAO (рекомендуется): физически "
            "корректный AO с учётом толщины для естественных теней на ткани, под капюшоном и в комнатах."));
    }
    {
        const char* dyn_labels[4] = {
            BbSettings::MenuText("Off", "Выкл"),
            BbSettings::MenuText("Default", "Стандарт"),
            BbSettings::MenuText("Enhanced (Balanced)", "Улучшенные (Баланс)"),
            BbSettings::MenuText("Enhanced (Full)", "Улучшенные (Полные)"),
        };
        const bool shadows_off = (s.shadow_quality.load(std::memory_order_relaxed) == 0);
        const int cur_mode = BbSettings::EffectiveDynamicShadowsMode();
        const int cur_ui = BbSettings::DynamicShadowsModeToUiIndex(cur_mode);
        const char* preview_lbl =
            shadows_off
                ? BbSettings::MenuText("Off (Shadow Quality: Off)", "Выкл (Качество теней: Выкл)")
                : dyn_labels[cur_ui];
        ImGui::BeginDisabled(shadows_off);
        if (ImGui::BeginCombo(
                BbSettings::MenuText("Dynamic light shadows", "Тени от динамических источников"),
                preview_lbl)) {
            for (int k = 0; k < 4; ++k) {
                if (ImGui::Selectable(dyn_labels[k], cur_ui == k)) {
                    BbSettings::SetDynamicShadowsMode(BbSettings::DynamicShadowsUiIndexToMode(k));
                    BbGuestHooks::ApplyGameEffects();
                    BbSettings::Save();
                    BbSysInfo::LogSettingsIfChanged();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::EndDisabled();
        if (shadows_off) {
            Hint(BbSettings::MenuText(
                "Disabled while Shadow quality is set to Off. Raise Shadow quality above Off to re-enable "
                "your saved Dynamic light shadows mode.",
                "Отключено, пока «Качество теней» стоит в положении «Выкл». Повысьте «Качество теней», "
                "чтобы вернуть сохранённый режим динамических теней."));
        } else {
            Hint(BbSettings::MenuText(
                "Off: disables local shadows. Default: classic 256px VSM shadows. "
                "Enhanced (Balanced): 512px Depth-PCSS shadows for Hunter's Torch, Hand Lantern, "
                "and all static world lights (lamps, candles, fireplaces, bonfires) with zero enemy-torch overhead. "
                "Enhanced (Full): adds dynamic shadows to moving enemy/NPC torches as well.",
                "Выкл: отключает локальные тени. Стандарт: классические 256px VSM-тени. "
                "Улучшенные (Баланс): 512px Depth-PCSS тени от факела и фонаря Охотника и всех статичных "
                "огней мира (лампы, свечи, камины, фонари, костры) без нагрузки от факелов мобов. "
                "Улучшенные (Полные): дополнительно включает динамические тени от факелов в руках врагов."));
        }
    }
    Checkbox(BbSettings::MenuText("PCSS Soft Shadows (Contact-Hardening)",
                                  "Мягкие тени PCSS (контактное размытие)"),
             s.pcss_shadows);
    Hint(BbSettings::MenuText(
        "Physical blocker-distance penumbra for 4K sun/moon CSM shadows and VSM-PCSS tangent-cone "
        "softening for torches, lanterns, and bonfires: sharp at contact, smoothly soft at distance.",
        "Физическая полутень по дистанции до препятствия для 4K теней солнца/луны и мягкое "
        "размытие теней от факелов, фонарей и костров: чёткие у основания, плавно мягкие вдали."));
    Checkbox(BbSettings::MenuText("Contact Micro-Shadows & 12-Tap Soft Vogel PCF",
                                  "Контактные микро-тени и мягкий 12-Tap Vogel PCF"),
             s.contact_shadows);
    Hint(BbSettings::MenuText(
        "Upgrades directional shadows from 4-tap PS4 PCF to a 12-tap Golden-Angle Vogel disk and "
        "raymarches 8 screen-space contact shadow steps along the exact sun/moon vector.",
        "Обновляет фильтрацию теней с 4 точек PS4 до 12-точечного диска Вогеля и трассирует "
        "8 шагов контактных микро-теней в экранном пространстве вдоль точного вектора солнца/луны."));
    {
        const char* ssr_labels[3] = {
            BbSettings::MenuText("Off", "Выкл"),
            BbSettings::MenuText("Standard (Half-Res Hi-Z)", "Стандарт (Half-Res Hi-Z)"),
            BbSettings::MenuText("Ultra (Full-Res Hi-Z)", "Ультра (Full-Res Hi-Z)"),
        };
        const int cur = BbSettings::EffectiveSsrMode();
        if (ImGui::BeginCombo(
                BbSettings::MenuText("SSR reflections (Vulkan 1.3)", "Отражения SSR (Vulkan 1.3)"),
                ssr_labels[cur])) {
            for (int k = 0; k < 3; ++k) {
                if (ImGui::Selectable(ssr_labels[k], cur == k)) {
                    BbSettings::SetSsrMode(k);
                    BbSettings::Save();
                }
            }
            ImGui::EndCombo();
        }
        Hint(BbSettings::MenuText(
            "Native Vulkan 1.3 Compute Hi-Z reflections on puddles, blood, wet stone, and armor "
            "(pre-VFX current-frame — zero blood/fire explosion bleed or PS4 binary hacks).",
            "Нативные Vulkan 1.3 Compute Hi-Z отражения в лужах, крови, мокром камне и броне "
            "(по текущему кадру до VFX — без засвета от крови/огня и без PS4-патчей)."));
    }
    {
        int ssgi_pct = BbSettings::EffectiveSsgiPercent();
        const char* ssgi_fmt = (ssgi_pct == 0)
                                   ? BbSettings::MenuText("%d%% (Off)", "%d%% (Выкл)")
                                   : "%d%%";
        if (ImGui::SliderInt(
                BbSettings::MenuText("Screen-Space GI (SSGI)", "Отражённый свет (SSGI)"),
                &ssgi_pct, BbSettings::SsgiPercentMin, BbSettings::SsgiPercentMax, ssgi_fmt)) {
            const int snapped = std::clamp(
                ((ssgi_pct + BbSettings::SsgiPercentStep / 2) / BbSettings::SsgiPercentStep) *
                    BbSettings::SsgiPercentStep,
                BbSettings::SsgiPercentMin, BbSettings::SsgiPercentMax);
            BbSettings::SetSsgiPercent(snapped);
            MarkDirty();
        }
        Hint(BbSettings::MenuText(
            "Horizon-based indirect bounce lighting (SSGI v3.5, 0% = Off, default 100%, up to 200%, step 10%): "
            "warm fire, lanterns, and moonlit sky softly bounce onto cobblestones, arches, and cloaks.",
            "Горизонтно-окклюзионный отражённый свет (SSGI v3.5, 0% — выкл, станд. 100%, до 200%, шаг 10%): "
            "тёплый свет костров, фонарей и неба мягко отражается на камнях, стенах и плаще."));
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
            s.dbg_bisect_skip_native_ao.store(false, std::memory_order_relaxed);
            s.dbg_bisect_skip_native_ssr.store(false, std::memory_order_relaxed);
            s.dbg_bisect_skip_skin_vel.store(false, std::memory_order_relaxed);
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
            if (bisect_on) {
                const char* filt_labels[BbUnifiedBisect::kFilterCount] = {
                    BbSettings::MenuText(
                        "ALL DRAWS (100% Everything: World + NPC + Shadows + Lights + VFX)",
                        "ВСЕ ДРОУКОЛЫ (100% всё: мир + NPC + тени + свет + VFX)"),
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
                const bool is_legacy = (!is_static_mdi && !is_skin_mdi);

                if (is_all_everything) {
                    ImGui::TextDisabled(
                        "%s",
                        BbSettings::MenuText(
                            "World/NPC/Shadow MDI, Shadow Caches & Clustered Lights temporarily routed to Legacy (A/B toggles untouched).",
                            "Мир/NPC/тени MDI, кэши теней и Clustered Lights временно переведены в Legacy (ваши A/B не тронуты)."));
                    bool skip_ao = s.dbg_bisect_skip_native_ao.load(std::memory_order_relaxed);
                    if (ImGui::Checkbox(BbSettings::MenuText("Skip Native AO", "Выкл Native AO"),
                                        &skip_ao)) {
                        s.dbg_bisect_skip_native_ao.store(skip_ao, std::memory_order_relaxed);
                    }
                    ImGui::SameLine();
                    bool skip_ssr = s.dbg_bisect_skip_native_ssr.load(std::memory_order_relaxed);
                    if (ImGui::Checkbox(BbSettings::MenuText("Skip Native SSR", "Выкл Native SSR"),
                                        &skip_ssr)) {
                        s.dbg_bisect_skip_native_ssr.store(skip_ssr, std::memory_order_relaxed);
                    }
                    ImGui::SameLine();
                    bool skip_svel = s.dbg_bisect_skip_skin_vel.load(std::memory_order_relaxed);
                    if (ImGui::Checkbox(BbSettings::MenuText("Skip Skinned Velocity",
                                                             "Выкл Skinned Velocity"),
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

                Vulkan::GbufMdiBisectInfo static_binfo{};
                Vulkan::SkinGbufBisectInfo skin_binfo{};
                std::atomic<int>* min_atom = &s.dbg_draw_min;
                std::atomic<int>* max_atom = &s.dbg_draw_max;
                int total = 0;
                if (is_static_mdi) {
                    static_binfo = Vulkan::StaticMeshRegistry::SnapshotGbufMdiBisectInfoGlobal();
                    total = static_cast<int>(static_binfo.total_visible);
                    min_atom = &s.dbg_gbuf_mdi_bisect_min;
                    max_atom = &s.dbg_gbuf_mdi_bisect_max;
                } else if (is_skin_mdi) {
                    skin_binfo = Vulkan::VkGpuSkinningPass::SnapshotSkinGbufBisectInfoGlobal();
                    total = static_cast<int>(skin_binfo.total_visible);
                    min_atom = &s.dbg_skin_gbuf_bisect_min;
                    max_atom = &s.dbg_skin_gbuf_bisect_max;
                } else {
                    total = std::max(0, s.dbg_draw_total.load(std::memory_order_relaxed));
                }

                const int slider_hi = std::max(total, 1);
                int dmin = std::clamp(min_atom->load(std::memory_order_relaxed), 0, slider_hi);
                int dmax = std::clamp(max_atom->load(std::memory_order_relaxed), 0, slider_hi);

                if (is_static_mdi || is_skin_mdi) {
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
                const u32 uni_pin_cnt =
                    is_static_mdi
                        ? Vulkan::StaticMeshRegistry::GetGbufMdiPinCountGlobal()
                        : (is_skin_mdi ? Vulkan::VkGpuSkinningPass::GetSkinGbufPinCountGlobal()
                                       : Vulkan::BbDrawBisect::GetPinnedDrawCount());
                if (ImGui::Button(BbSettings::MenuText("Pin Min##uni_bisect",
                                                       "Закрепить Min##uni_bisect")) &&
                    dmin >= 1) {
                    if (is_static_mdi) {
                        if (static_binfo.valid) {
                            Vulkan::StaticMeshRegistry::PinGbufMdiDrawGlobal(
                                {static_binfo.inst_id, static_binfo.mesh_id,
                                 static_binfo.entity_slot, static_cast<u32>(dmin)});
                        } else {
                            const auto br =
                                Vulkan::StaticMeshRegistry::SnapshotGbufMdiBisectRangeGlobal();
                            if (!br.draws.empty()) {
                                const auto& d0 = br.draws.front();
                                Vulkan::StaticMeshRegistry::PinGbufMdiDrawGlobal(
                                    {d0.inst_id, d0.mesh_id, d0.entity_slot, d0.selected_ordinal});
                            }
                        }
                    } else if (is_skin_mdi) {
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
                    } else {
                        Vulkan::BbDrawBisect::RequestPinRange(static_cast<u32>(dmin),
                                                              static_cast<u32>(dmin));
                    }
                }
                if (dmin >= 1 && dmax > dmin) {
                    ImGui::SameLine();
                    if (ImGui::Button(BbSettings::MenuText("Pin Range##uni_bisect",
                                                           "Закрепить диапазон##uni_bisect"))) {
                        if (is_static_mdi) {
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
                        if (is_static_mdi) {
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
                    s.dbg_bisect_skip_native_ao.store(false, std::memory_order_relaxed);
                    s.dbg_bisect_skip_native_ssr.store(false, std::memory_order_relaxed);
                    s.dbg_bisect_skip_skin_vel.store(false, std::memory_order_relaxed);
                    if (is_legacy) {
                        s.dbg_draw_skip_shadow_mdi.store(false, std::memory_order_relaxed);
                        s.dbg_draw_force_legacy_shadows.store(false, std::memory_order_relaxed);
                        Vulkan::BbDrawBisect::g_hide_selected.store(true, std::memory_order_relaxed);
                        Vulkan::BbDrawBisect::g_force_twosided_shadow.store(false, std::memory_order_relaxed);
                    }
                }
                if (is_legacy) {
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
                        out.reserve(512u);
                        char line[256];
                        if (is_static_mdi) {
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

                // Clickable pin chips (click to unpin individual items)
                if (uni_pin_cnt > 0u) {
                    bool first_chip = true;
                    if (is_static_mdi) {
                        const auto pins = Vulkan::StaticMeshRegistry::SnapshotGbufMdiPinsGlobal();
                        for (std::size_t pi = 0u; pi < pins.size(); ++pi) {
                            const auto& pk = pins[pi];
                            char clbl[96];
                            std::snprintf(clbl, sizeof(clbl), "x #%u inst=%u m=%u##smp%zu",
                                          pk.orig_ordinal, pk.inst_id, pk.mesh_id, pi);
                            if (render_pin_chip(clbl, first_chip)) {
                                Vulkan::StaticMeshRegistry::UnpinGbufMdiDrawGlobal(pk.inst_id,
                                                                                   pk.mesh_id);
                            }
                        }
                    } else if (is_skin_mdi) {
                        const auto pins = Vulkan::VkGpuSkinningPass::SnapshotSkinGbufPinsGlobal();
                        for (std::size_t pi = 0u; pi < pins.size(); ++pi) {
                            const auto& pe = pins[pi];
                            char clbl[96];
                            std::snprintf(clbl, sizeof(clbl), "x #%u m=%u idx=%u##skp%zu",
                                          pe.orig_ordinal, pe.key.mesh_idx, pe.key.index_count, pi);
                            if (render_pin_chip(clbl, first_chip)) {
                                Vulkan::VkGpuSkinningPass::UnpinSkinGbufDrawGlobal(pe.key);
                            }
                        }
                    } else {
                        const auto pins = Vulkan::BbDrawBisect::SnapshotPinnedDraws();
                        for (std::size_t pi = 0u; pi < pins.size(); ++pi) {
                            const auto& pk = pins[pi];
                            char clbl[96];
                            std::snprintf(clbl, sizeof(clbl), "x #%u idx=%u ps=%08llx##drp%zu",
                                          pk.orig_ordinal, pk.idx_cnt,
                                          static_cast<unsigned long long>(pk.ps & 0xFFFFFFFFULL),
                                          pi);
                            if (render_pin_chip(clbl, first_chip)) {
                                Vulkan::BbDrawBisect::UnpinDrawKey(pk.vs, pk.ps, pk.idx_cnt);
                            }
                        }
                    }
                }

                // ---- Mode-specific inspector + Copy Selected / Copy Range -----------------------
                if (is_static_mdi) {
                    const auto& binfo = static_binfo;
                    if (dmin >= 1 && dmin == dmax && binfo.valid) {
                        static constexpr const char* kLsetSrcNames[4] = {"dir", "ex", "k0", "miss"};
                        const char* src_str = kLsetSrcNames[binfo.lset_src & 3u];
                        const char* skip_str =
                            (binfo.is_pure_gbuf && binfo.in_rt_gbuf_tbl)
                                ? "pure+rt"
                                : (binfo.is_pure_gbuf ? "pure"
                                                      : (binfo.in_rt_gbuf_tbl ? "rt" : "none"));
                        ImGui::Text("MDI #%u/%u: inst=%u eslot=%u mesh=%u bkt=%u idx=%u mat=%u "
                                    "lset=%u(st=%u src=%s ucnt=%u) skip=%s dol=(%u,%u)%s",
                                    binfo.selected_ordinal, binfo.total_visible, binfo.inst_id,
                                    binfo.entity_slot, binfo.mesh_id, binfo.pso_bucket,
                                    binfo.index_count, binfo.mat_id, binfo.live_mat_id_u8,
                                    binfo.static_mat_id_u8, src_str, binfo.lset_ucnt, skip_str,
                                    static_cast<unsigned>(binfo.dol1_slot),
                                    static_cast<unsigned>(binfo.dol2_slot),
                                    (binfo.pso_bucket == 4u) ? " [Cutout1L]" : "");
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
                            ImGui::TextDisabled("  %-5s: slot=%-5u va=0x%012llx %ux%u fmt=%u srgb=%u rt=%u live=%u",
                                                kTexNames[ti], static_cast<unsigned>(t.slot),
                                                static_cast<unsigned long long>(t.guest_va), t.width,
                                                t.height, t.vk_format, static_cast<unsigned>(t.is_srgb),
                                                static_cast<unsigned>(t.is_gpu_rt),
                                                static_cast<unsigned>(t.live));
                        }
                        ImGui::TextDisabled("  DOL1 : slot=%-5u va=0x%012llx %ux%u fmt=%u srgb=%u rt=%u live=%u",
                                            static_cast<unsigned>(binfo.dol1_tex.slot),
                                            static_cast<unsigned long long>(binfo.dol1_tex.guest_va),
                                            binfo.dol1_tex.width, binfo.dol1_tex.height,
                                            binfo.dol1_tex.vk_format,
                                            static_cast<unsigned>(binfo.dol1_tex.is_srgb),
                                            static_cast<unsigned>(binfo.dol1_tex.is_gpu_rt),
                                            static_cast<unsigned>(binfo.dol1_tex.live));
                        ImGui::TextDisabled("  DOL2 : slot=%-5u va=0x%012llx %ux%u fmt=%u srgb=%u rt=%u live=%u",
                                            static_cast<unsigned>(binfo.dol2_tex.slot),
                                            static_cast<unsigned long long>(binfo.dol2_tex.guest_va),
                                            binfo.dol2_tex.width, binfo.dol2_tex.height,
                                            binfo.dol2_tex.vk_format,
                                            static_cast<unsigned>(binfo.dol2_tex.is_srgb),
                                            static_cast<unsigned>(binfo.dol2_tex.is_gpu_rt),
                                            static_cast<unsigned>(binfo.dol2_tex.live));
                        auto format_mdi_bisect_report = [&]() {
                            std::string out;
                            out.reserve(1024u);
                            char line[320];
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
                                    "  [GbufMdiBisect] %-5s slot=%u va=0x%llx %ux%u fmt=%u srgb=%u rt=%u live=%u\n",
                                    kTexNames[ti], static_cast<unsigned>(t.slot),
                                    static_cast<unsigned long long>(t.guest_va), t.width, t.height,
                                    t.vk_format, static_cast<unsigned>(t.is_srgb),
                                    static_cast<unsigned>(t.is_gpu_rt), static_cast<unsigned>(t.live));
                                out += line;
                            }
                            std::snprintf(
                                line, sizeof(line),
                                "  [GbufMdiBisect] DOL1  slot=%u va=0x%llx %ux%u fmt=%u srgb=%u rt=%u live=%u\n"
                                "  [GbufMdiBisect] DOL2  slot=%u va=0x%llx %ux%u fmt=%u srgb=%u rt=%u live=%u",
                                static_cast<unsigned>(binfo.dol1_tex.slot),
                                static_cast<unsigned long long>(binfo.dol1_tex.guest_va),
                                binfo.dol1_tex.width, binfo.dol1_tex.height, binfo.dol1_tex.vk_format,
                                static_cast<unsigned>(binfo.dol1_tex.is_srgb),
                                static_cast<unsigned>(binfo.dol1_tex.is_gpu_rt),
                                static_cast<unsigned>(binfo.dol1_tex.live),
                                static_cast<unsigned>(binfo.dol2_tex.slot),
                                static_cast<unsigned long long>(binfo.dol2_tex.guest_va),
                                binfo.dol2_tex.width, binfo.dol2_tex.height, binfo.dol2_tex.vk_format,
                                static_cast<unsigned>(binfo.dol2_tex.is_srgb),
                                static_cast<unsigned>(binfo.dol2_tex.is_gpu_rt),
                                static_cast<unsigned>(binfo.dol2_tex.live));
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
                                std::string out;
                                out.reserve(brange.draws.size() * 384u + 1024u);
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
                } else if (is_skin_mdi) {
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
                            std::string out;
                            out.reserve(768u);
                            char line[384];
                            std::snprintf(
                                line, sizeof(line),
                                "[SkinGbufBisect] #%u/%u model=0x%llx mesh=%u idx=%u first=%u "
                                "mat=%u hash=0x%016llx %s %s st=0x%02x lset=%u "
                                "paint(slot=%u alb=%u spec=%u blood=%.3f bypassed=%u)%s\n",
                                sinfo.selected_ordinal, sinfo.total_visible,
                                static_cast<unsigned long long>(sinfo.model_ins_ptr),
                                sinfo.mesh_idx, sinfo.index_count, sinfo.first_index, sinfo.mat_id,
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
                                std::snprintf(
                                    line, sizeof(line),
                                    "  [SkinGbufBisect] %-5s slot=%u va=0x%llx %ux%u fmt=%u srgb=%u rt=%u live=%u%s",
                                    kSkinTexNames[ti], static_cast<unsigned>(t.slot),
                                    static_cast<unsigned long long>(t.guest_va), t.width, t.height,
                                    t.vk_format, static_cast<unsigned>(t.is_srgb),
                                    static_cast<unsigned>(t.is_gpu_rt),
                                    static_cast<unsigned>(t.live), (ti < 3) ? "\n" : "");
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
                                std::string out;
                                out.reserve(srange.draws.size() * 320u + 768u);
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
                } else {
                    const u32 sel_idx = s.dbg_sel_idx_cnt.load(std::memory_order_relaxed);
                    if (dmin >= 1 && sel_idx > 0u) {
                        static constexpr const char* kCullNames[4] = {"None", "Front", "Back", "Front+Back"};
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
                        ImGui::TextColored(
                            ImVec4(0.85f, 0.92f, 1.0f, 1.0f),
                            "Draw #%d: idx=%u (inst=%u) | %ux%u [%u MRT] | cull=%s",
                            dmin, sel_idx, sel_inst, unsigned(sel_w), unsigned(sel_h),
                            unsigned(sel_mrt), kCullNames[sel_cull & 3u]);
                        ImGui::TextDisabled("VS=%016llx  PS=%016llx",
                                            static_cast<unsigned long long>(sel_vs),
                                            static_cast<unsigned long long>(sel_ps));
                        ImGui::TextColored(
                            (csm_h > 0u || loc_h > 0u) ? ImVec4(0.45f, 0.95f, 0.55f, 1.0f)
                                                       : ImVec4(1.0f, 0.55f, 0.35f, 1.0f),
                            "Shadow check (same idx=%u): CSM=%u (%s) | LocalShadow=%u (max %upx, %s)",
                            sel_idx, unsigned(csm_h), (csm_c < 4u) ? kCullNames[csm_c] : "-",
                            unsigned(loc_h), unsigned(loc_r), (loc_c < 4u) ? kCullNames[loc_c] : "-");
                        static double copied_until = 0.0;
                        if (ImGui::Button(BbSettings::MenuText("Copy Selected##legacy_bisect",
                                                               "Копировать выбранный##legacy_bisect"))) {
                            char clip[512];
                            std::snprintf(
                                clip, sizeof(clip),
                                "Draw #%d: idx=%u (inst=%u) | %ux%u [%u MRT] | cull=%s\n"
                                "VS=%016llx PS=%016llx\n"
                                "Shadow check (idx=%u): CSM=%u (%s) | LocalShadow=%u (max %upx, %s)",
                                dmin, sel_idx, sel_inst, unsigned(sel_w), unsigned(sel_h),
                                unsigned(sel_mrt), kCullNames[sel_cull & 3u],
                                static_cast<unsigned long long>(sel_vs),
                                static_cast<unsigned long long>(sel_ps), sel_idx, unsigned(csm_h),
                                (csm_c < 4u) ? kCullNames[csm_c] : "-", unsigned(loc_h),
                                unsigned(loc_r), (loc_c < 4u) ? kCullNames[loc_c] : "-");
                            ImGui::SetClipboardText(clip);
                            copied_until = ImGui::GetTime() + 1.5;
                        }
                        if (ImGui::GetTime() < copied_until) {
                            ImGui::SameLine();
                            ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%s",
                                               BbSettings::MenuText("Copied!", "Скопировано!"));
                        }
                        ImGui::SameLine();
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

struct HudSampleSlot {
    std::chrono::steady_clock::time_point end_time{};
    std::uint64_t frames = 0;
    std::uint64_t fg_frames = 0;
    double time_s = 0.0;
    double present_ms_sum = 0.0;
    double present_ms_sq_sum = 0.0;
    std::uint64_t present_ms_count = 0;
    std::uint64_t draws = 0;
    std::uint64_t dispatches = 0;
    std::uint64_t submits = 0;
    std::uint64_t faults = 0;
    std::uint64_t native_buf_hits = 0;
    std::uint64_t native_buf_total = 0;
    std::uint64_t native_tex_hits = 0;
    std::uint64_t native_tex_total = 0;
    std::uint64_t native_stream_hits = 0;
    std::uint64_t native_stream_total = 0;
    std::uint64_t desc_saved = 0;
    std::uint64_t desc_total = 0;
    double idle_a_ms = 0.0;
    double gnm_wait_ms = 0.0;
    double game_cpu_work_ms = 0.0;
    double c1_adhoc_ms = 0.0;
    double c1_movemap_ms = 0.0;
    double c1_gfx_loc_ms = 0.0;
    double c1_havok_ms = 0.0;
    double c1_misc_ms = 0.0;
    double fps_cap_sleep_ms = 0.0;
    double ll_sleep_ms = 0.0;
    double main_sync_wait_ms = 0.0;
    double a_pm4_pipe_ms = 0.0;
    double a_ring_ms = 0.0;
    double a_drain_ms = 0.0;
    double a_decode_pso_ms = 0.0;
    double a_buf_ring_ms = 0.0;
    double a_tex_desc_ms = 0.0;
    double a_state_draw_ms = 0.0;
    double a_submit_sync_ms = 0.0;
    double b_total_ms = 0.0;
    double b_buffers_ms = 0.0;
    double b_tex_desc_ms = 0.0;
    double b_state_pass_ms = 0.0;
    double b_tasks_ms = 0.0;
    double b_packet_misc_ms = 0.0;
    double gpu_wait_ms = 0.0;
    double hw_gpu_busy_ms = 0.0;
    double hw_gpu_gap_ms = 0.0;
    double hw_gpu_inter_gap_ms = 0.0;
    std::array<double, BbStats::GpuCat_Count> hw_gpu_cat_ms{};
    std::array<double, BbStats::GpuSub_Count> hw_gpu_subcat_ms{};
    std::uint64_t hw_gpu_frames = 0;
};

// Exact wall-clock 15.0-second sliding ring buffer (64 slots >= 22.4s @ 0.35s/tick,
// drift-free direct sum recomputation, zero heap allocations).
struct HudSlidingWindow {
    static constexpr std::size_t kSlots = 64;
    static constexpr double kWindowSeconds = 15.0;
    std::array<HudSampleSlot, kSlots> slots{};
    HudSampleSlot sum{};
    std::size_t head = 0;
    std::size_t count = 0;

    void Reset() noexcept { *this = HudSlidingWindow{}; }

    void EvictExpired(std::chrono::steady_clock::time_point now) noexcept {
        while (count > 0) {
            const std::size_t tail = (head + kSlots - count) % kSlots;
            const double age_s = std::chrono::duration<double>(now - slots[tail].end_time).count();
            if (age_s <= kWindowSeconds) {
                break;
            }
            --count;
        }
    }

    void RecomputeSum() noexcept {
        sum = HudSampleSlot{};
        const std::size_t start = (head + kSlots - count) % kSlots;
        for (std::size_t i = 0; i < count; ++i) {
            const HudSampleSlot& s = slots[(start + i) % kSlots];
            sum.frames += s.frames;
            sum.fg_frames += s.fg_frames;
            sum.time_s += s.time_s;
            sum.present_ms_sum += s.present_ms_sum;
            sum.present_ms_sq_sum += s.present_ms_sq_sum;
            sum.present_ms_count += s.present_ms_count;
            sum.draws += s.draws;
            sum.dispatches += s.dispatches;
            sum.submits += s.submits;
            sum.faults += s.faults;
            sum.native_buf_hits += s.native_buf_hits;
            sum.native_buf_total += s.native_buf_total;
            sum.native_tex_hits += s.native_tex_hits;
            sum.native_tex_total += s.native_tex_total;
            sum.native_stream_hits += s.native_stream_hits;
            sum.native_stream_total += s.native_stream_total;
            sum.desc_saved += s.desc_saved;
            sum.desc_total += s.desc_total;
            sum.idle_a_ms += s.idle_a_ms;
            sum.gnm_wait_ms += s.gnm_wait_ms;
            sum.game_cpu_work_ms += s.game_cpu_work_ms;
            sum.c1_adhoc_ms += s.c1_adhoc_ms;
            sum.c1_movemap_ms += s.c1_movemap_ms;
            sum.c1_gfx_loc_ms += s.c1_gfx_loc_ms;
            sum.c1_havok_ms += s.c1_havok_ms;
            sum.c1_misc_ms += s.c1_misc_ms;
            sum.fps_cap_sleep_ms += s.fps_cap_sleep_ms;
            sum.ll_sleep_ms += s.ll_sleep_ms;
            sum.main_sync_wait_ms += s.main_sync_wait_ms;
            sum.a_pm4_pipe_ms += s.a_pm4_pipe_ms;
            sum.a_ring_ms += s.a_ring_ms;
            sum.a_drain_ms += s.a_drain_ms;
            sum.a_decode_pso_ms += s.a_decode_pso_ms;
            sum.a_buf_ring_ms += s.a_buf_ring_ms;
            sum.a_tex_desc_ms += s.a_tex_desc_ms;
            sum.a_state_draw_ms += s.a_state_draw_ms;
            sum.a_submit_sync_ms += s.a_submit_sync_ms;
            sum.b_total_ms += s.b_total_ms;
            sum.b_buffers_ms += s.b_buffers_ms;
            sum.b_tex_desc_ms += s.b_tex_desc_ms;
            sum.b_state_pass_ms += s.b_state_pass_ms;
            sum.b_tasks_ms += s.b_tasks_ms;
            sum.b_packet_misc_ms += s.b_packet_misc_ms;
            sum.gpu_wait_ms += s.gpu_wait_ms;
            sum.hw_gpu_busy_ms += s.hw_gpu_busy_ms;
            sum.hw_gpu_gap_ms += s.hw_gpu_gap_ms;
            sum.hw_gpu_inter_gap_ms += s.hw_gpu_inter_gap_ms;
            for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
                sum.hw_gpu_cat_ms[c] += s.hw_gpu_cat_ms[c];
            }
            for (std::size_t sc = 0; sc < BbStats::GpuSub_Count; ++sc) {
                sum.hw_gpu_subcat_ms[sc] += s.hw_gpu_subcat_ms[sc];
            }
            sum.hw_gpu_frames += s.hw_gpu_frames;
        }
    }

    void Push(const HudSampleSlot& s) noexcept {
        slots[head] = s;
        head = (head + 1) % kSlots;
        if (count < kSlots) {
            ++count;
        }
        EvictExpired(s.end_time);
        RecomputeSum();
    }
};

struct HudBreakdown {
    float fps = 0.0f;
    float frame_ms = 0.0f;
    float base_fps = 0.0f;
    float avg_fps = 0.0f;
    float avg_frame_ms = 0.0f;
    float avg_base_fps = 0.0f;
    bool fg_active = false;
    int fg_mult = 1;
    int fg_backend = 0;
    float fg_hudless_pct = 0.0f;
    float jitter_ms = 0.0f;
    float avg_jitter_ms = 0.0f;
    float window_s = 0.0f;
    bool has_avg = false;
    float b_busy_pct = 0.0f, avg_b_busy_pct = 0.0f;
    float draws_pf = 0.0f, avg_draws_pf = 0.0f;
    float dispatches_pf = 0.0f, avg_dispatches_pf = 0.0f;
    float submits_pf = 0.0f, avg_submits_pf = 0.0f;
    float drains_pf = 0.0f;
    float faults_ps = 0.0f, avg_faults_ps = 0.0f;
    float eop_pf = 0.0f;
    float native_buf_pct = 0.0f, avg_native_buf_pct = 0.0f;
    float native_tex_pct = 0.0f, avg_native_tex_pct = 0.0f;
    float native_stream_pct = 0.0f, avg_native_stream_pct = 0.0f;
    float desc_saved_pct = 0.0f, avg_desc_saved_pct = 0.0f;
    // Live GPU hardware sensors (NVML / sysfs hwmon)
    bool has_gpu_sensors = false;
    float gpu_power_w = 0.0f;
    int gpu_clock_mhz = 0;
    int gpu_temp_c = 0;
    int gpu_drv_util_pct = 0;
    float vram_proc_gb = 0.0f;
    float vram_used_gb = 0.0f;
    float vram_total_gb = 0.0f;
    // Live system RAM & CPU sensors (polled on background bb:Telemetry thread)
    bool has_sys_ram = false;
    float ram_proc_gb = 0.0f;
    float ram_sys_used_gb = 0.0f;
    float ram_sys_total_gb = 0.0f;
    int proc_cpu_pct = -1;
    int sys_cpu_pct = -1;
    int cpu_clock_mhz = 0;
    int cpu_temp_c = 0;
    // Stage 1: Game CPU / Gnm
    float idle_a_ms = 0.0f, avg_idle_a_ms = 0.0f;
    float gnm_wait_ms = 0.0f, avg_gnm_wait_ms = 0.0f;
    float game_cpu_work_ms = 0.0f, avg_game_cpu_work_ms = 0.0f;
    bool c1_xray_valid = false;
    float c1_adhoc_ms = 0.0f, avg_c1_adhoc_ms = 0.0f;
    float c1_movemap_ms = 0.0f, avg_c1_movemap_ms = 0.0f;
    float c1_gfx_loc_ms = 0.0f, avg_c1_gfx_loc_ms = 0.0f;
    float c1_havok_ms = 0.0f, avg_c1_havok_ms = 0.0f;
    float c1_misc_ms = 0.0f, avg_c1_misc_ms = 0.0f;
    float fps_cap_sleep_ms = 0.0f, avg_fps_cap_sleep_ms = 0.0f;
    float ll_sleep_ms = 0.0f, avg_ll_sleep_ms = 0.0f;
    float main_sync_wait_ms = 0.0f, avg_main_sync_wait_ms = 0.0f;
    // Stage 2: Stage A (bb:GpuComm / DirectVk RHI)
    float a_total_ms = 0.0f, avg_a_total_ms = 0.0f;
    float a_pm4_pipe_ms = 0.0f, avg_a_pm4_pipe_ms = 0.0f;
    float a_ring_ms = 0.0f, avg_a_ring_ms = 0.0f;
    float a_drain_ms = 0.0f, avg_a_drain_ms = 0.0f;
    float a_flush_ms = 0.0f;
    float a_decode_pso_ms = 0.0f, avg_a_decode_pso_ms = 0.0f;
    float a_buf_ring_ms = 0.0f, avg_a_buf_ring_ms = 0.0f;
    float a_tex_desc_ms = 0.0f, avg_a_tex_desc_ms = 0.0f;
    float a_state_draw_ms = 0.0f, avg_a_state_draw_ms = 0.0f;
    float a_submit_sync_ms = 0.0f, avg_a_submit_sync_ms = 0.0f;
    float a_prepared_ms = 0.0f, a_cull_batch_ms = 0.0f, a_sync_base_ms = 0.0f;
    float a_cull_micro_ms = 0.0f, a_cull_vsm_ms = 0.0f, a_cull_light_ms = 0.0f,
          a_cull_vel_ms = 0.0f, a_cull_vfx_ms = 0.0f;
    float a_fpso_sig_ms = 0.0f, a_fpso_flat_ms = 0.0f, a_fpso_match_ms = 0.0f;
    float fast_pso_hit_pct = 100.0f, fast_pso_full_pf = 0.0f;
    bool a_pipelined_breakdown = false;
    // Stage 3: Stage B (bb:DrawRec) + PipeXRay counters
    float b_total_ms = 0.0f, avg_b_total_ms = 0.0f;
    float b_buffers_ms = 0.0f, avg_b_buffers_ms = 0.0f;
    float b_obtain_ms = 0.0f;
    float b_vram_ms = 0.0f;
    float b_tex_desc_ms = 0.0f, avg_b_tex_desc_ms = 0.0f;
    float b_state_pass_ms = 0.0f, avg_b_state_pass_ms = 0.0f;
    float b_motion_hle_ms = 0.0f;
    float b_tasks_ms = 0.0f, avg_b_tasks_ms = 0.0f;
    float b_packet_misc_ms = 0.0f, avg_b_packet_misc_ms = 0.0f;
    float b_flush_ms = 0.0f;
    float pipe_pkts_pf = 0.0f, pipe_tasks_pf = 0.0f;
    float resolve_pkts_pf = 0.0f, resolve_busy_ms = 0.0f, resolve_wakes_pf = 0.0f,
          stage_b_wait_res_ms = 0.0f;
    float ring_bufs_pf = 0.0f, ring_copies_pf = 0.0f, ring_kib_pf = 0.0f;
    float b_bind_buf_ms = 0.0f, b_vtx_idx_ms = 0.0f, b_bind_tex_ms = 0.0f, b_pipe_bind_ms = 0.0f;
    float b_prep_state_ms = 0.0f, b_begin_rp_ms = 0.0f, b_emit_vtx_ms = 0.0f, b_dyn_state_ms = 0.0f,
          b_kick_ms = 0.0f, b_unpack_ms = 0.0f, b_draw_misc_ms = 0.0f,
          b_occ_sort_ms = 0.0f, b_draw_emit_ms = 0.0f;
    // Stage 4: GPU / Sync Wait + Hardware GPU Busy/Gap + 10 Render-Pass Categories + 21 Sub-Categories
    float gpu_present_ms = 0.0f;
    float sync_rec_ms = 0.0f;
    float host_copy_ms = 0.0f;
    float avg_gpu_wait_ms = 0.0f;
    bool has_hw_gpu = false;
    float hw_gpu_busy_ms = 0.0f, avg_hw_gpu_busy_ms = 0.0f;
    float hw_gpu_gap_ms = 0.0f, avg_hw_gpu_gap_ms = 0.0f;
    float hw_gpu_inter_gap_ms = 0.0f, avg_hw_gpu_inter_gap_ms = 0.0f;
    std::array<float, BbStats::GpuCat_Count> hw_gpu_cat_ms{};
    std::array<float, BbStats::GpuCat_Count> avg_hw_gpu_cat_ms{};
    std::array<float, BbStats::GpuSub_Count> hw_gpu_subcat_ms{};
    std::array<float, BbStats::GpuSub_Count> avg_hw_gpu_subcat_ms{};
    std::size_t top_gpu_cat = 0;
    // Bottleneck summary
    const char* bottleneck_ru = "Ожидание данных...";
    const char* bottleneck_en = "Collecting data...";
    float bottleneck_ms = 0.0f;
    float avg_bottleneck_ms = 0.0f;
    int fps_cap_active = 0;
    int bottleneck_kind = 0; // 0=gpu, 1=game cpu, 2=stage A, 3=stage B, 4=gnm serialized, 5=fps cap, 6=ext vsync
};

std::atomic<const Vulkan::Instance*> g_vk_instance{nullptr};

void PollGpuHwSensors(HudBreakdown& h) noexcept {
    struct NvmlUtil {
        unsigned int gpu;
        unsigned int memory;
    };
    struct NvmlMem {
        unsigned long long total;
        unsigned long long free;
        unsigned long long used;
    };
    struct NvmlProcInfo {
        unsigned int pid;
        unsigned long long usedGpuMemory;
        unsigned int gpuInstanceId;
        unsigned int computeInstanceId;
    };
    static_assert(sizeof(NvmlProcInfo) == 24);
    using FnInit = int (*)();
    using FnGetDev = int (*)(unsigned int, void**);
    using FnGetPower = int (*)(void*, unsigned int*);
    using FnGetClock = int (*)(void*, int, unsigned int*);
    using FnGetTemp = int (*)(void*, int, unsigned int*);
    using FnGetUtil = int (*)(void*, NvmlUtil*);
    using FnGetMem = int (*)(void*, NvmlMem*);
    using FnGetProcs = int (*)(void*, unsigned int*, NvmlProcInfo*);

    static bool probed = false;
    static bool nvml_ok = false;
    static void* nvml_dev = nullptr;
    static FnGetPower fn_power = nullptr;
    static FnGetClock fn_clock = nullptr;
    static FnGetTemp fn_temp = nullptr;
    static FnGetUtil fn_util = nullptr;
    static FnGetMem fn_mem = nullptr;
    static FnGetProcs fn_gfx_procs = nullptr;
    static FnGetProcs fn_cmp_procs = nullptr;
#ifdef _WIN32
    static const unsigned int self_pid = static_cast<unsigned int>(GetCurrentProcessId());
#else
    static const unsigned int self_pid = static_cast<unsigned int>(::getpid());
#endif

    if (!probed) {
        probed = true;
#ifdef _WIN32
        void* lib = dlopen("nvml.dll", RTLD_LAZY | RTLD_LOCAL);
        if (!lib) {
            lib = dlopen("C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll", RTLD_LAZY | RTLD_LOCAL);
        }
#else
        void* lib = dlopen("libnvidia-ml.so.1", RTLD_LAZY | RTLD_LOCAL);
#endif
        if (lib) {
            auto fn_init = reinterpret_cast<FnInit>(dlsym(lib, "nvmlInit_v2"));
            if (!fn_init) {
                fn_init = reinterpret_cast<FnInit>(dlsym(lib, "nvmlInit"));
            }
            auto fn_dev = reinterpret_cast<FnGetDev>(dlsym(lib, "nvmlDeviceGetHandleByIndex_v2"));
            if (!fn_dev) {
                fn_dev = reinterpret_cast<FnGetDev>(dlsym(lib, "nvmlDeviceGetHandleByIndex"));
            }
            fn_power = reinterpret_cast<FnGetPower>(dlsym(lib, "nvmlDeviceGetPowerUsage"));
            fn_clock = reinterpret_cast<FnGetClock>(dlsym(lib, "nvmlDeviceGetClockInfo"));
            fn_temp = reinterpret_cast<FnGetTemp>(dlsym(lib, "nvmlDeviceGetTemperature"));
            fn_util = reinterpret_cast<FnGetUtil>(dlsym(lib, "nvmlDeviceGetUtilizationRates"));
            fn_mem = reinterpret_cast<FnGetMem>(dlsym(lib, "nvmlDeviceGetMemoryInfo"));
            // Note: `NvmlProcInfo` is the 24-byte `nvmlProcessInfo_v2_t` layout (`_v1` is 16 bytes
            // and `_v3` is 32 bytes, which shifts `procs[1..n-1]` on multi-process Windows 11).
            fn_gfx_procs = reinterpret_cast<FnGetProcs>(
                dlsym(lib, "nvmlDeviceGetGraphicsRunningProcesses_v2"));
            fn_cmp_procs = reinterpret_cast<FnGetProcs>(
                dlsym(lib, "nvmlDeviceGetComputeRunningProcesses_v2"));
            if (fn_init && fn_dev && fn_init() == 0 && fn_dev(0, &nvml_dev) == 0 && nvml_dev) {
                nvml_ok = true;
            }
        }
    }

    constexpr double kInvGiB = 1.0 / (1024.0 * 1024.0 * 1024.0);
    if (nvml_ok && nvml_dev) {
        unsigned int mw = 0, mhz = 0, temp = 0;
        NvmlUtil util{};
        NvmlMem mem{};
        if (fn_power && fn_power(nvml_dev, &mw) == 0) {
            h.gpu_power_w = float(mw) * 0.001f;
            BbStats::gpu_power_mw.store(mw, std::memory_order_relaxed);
            h.has_gpu_sensors = true;
        }
        if (fn_clock && fn_clock(nvml_dev, 0, &mhz) == 0) {
            h.gpu_clock_mhz = int(mhz);
            h.has_gpu_sensors = true;
        }
        if (fn_temp && fn_temp(nvml_dev, 0, &temp) == 0) {
            h.gpu_temp_c = int(temp);
            h.has_gpu_sensors = true;
        }
        if (fn_util && fn_util(nvml_dev, &util) == 0) {
            h.gpu_drv_util_pct = int(util.gpu);
        }
        if (fn_mem && fn_mem(nvml_dev, &mem) == 0 && mem.total > 0) {
            h.vram_used_gb = float(double(mem.used) * kInvGiB);
            h.vram_total_gb = float(double(mem.total) * kInvGiB);
        }
        // Prefer zero-lock VK_EXT_memory_budget for per-process VRAM over NVML's
        // GraphicsRunningProcesses/ComputeRunningProcesses, which acquire the NVIDIA kernel
        // driver's global RM mutex and stall Vulkan submits/presents on Linux.
        h.vram_proc_gb = 0.0f;
        if (const auto* vk_inst = g_vk_instance.load(std::memory_order_acquire);
            vk_inst && vk_inst->CanReportMemoryUsage()) {
            const u64 usage_bytes = vk_inst->GetDeviceMemoryUsage();
            if (usage_bytes > 0) {
                h.vram_proc_gb = float(double(usage_bytes) * kInvGiB);
            }
        }
        if (h.vram_proc_gb <= 0.01f) {
            unsigned long long proc_bytes = 0;
            auto query_self_vram = [&](FnGetProcs fn) {
                if (!fn) {
                    return;
                }
                std::array<NvmlProcInfo, 128> procs{};
                unsigned int count = static_cast<unsigned int>(procs.size());
                if (fn(nvml_dev, &count, procs.data()) == 0) {
                    const unsigned int n = std::min<unsigned int>(count, procs.size());
                    for (unsigned int i = 0; i < n; ++i) {
                        if (procs[i].pid == self_pid && procs[i].usedGpuMemory > 0 &&
                            procs[i].usedGpuMemory < (1ULL << 48)) {
                            proc_bytes = std::max(proc_bytes, procs[i].usedGpuMemory);
                        }
                    }
                }
            };
            query_self_vram(fn_gfx_procs);
            query_self_vram(fn_cmp_procs);
            h.vram_proc_gb = proc_bytes > 0 ? float(double(proc_bytes) * kInvGiB) : 0.0f;
        }
        return;
    }

#ifndef _WIN32
    // Per-process DRM fdinfo VRAM query for AMD / Intel / Mesa on Linux:
    if (DIR* dir = ::opendir("/proc/self/fdinfo")) {
        std::uint64_t best_vram_bytes = 0;
        while (struct dirent* ent = ::readdir(dir)) {
            if (ent->d_name[0] == '.') {
                continue;
            }
            char fdp[128];
            std::snprintf(fdp, sizeof(fdp), "/proc/self/fdinfo/%s", ent->d_name);
            FILE* f = std::fopen(fdp, "r");
            if (!f) {
                continue;
            }
            char line[256];
            while (std::fgets(line, sizeof(line), f)) {
                if (std::strncmp(line, "drm-memory-vram:", 16) == 0) {
                    unsigned long long v = 0;
                    char unit[16]{};
                    const int n = std::sscanf(line + 16, " %llu %15s", &v, unit);
                    if (n >= 1 && v > 0) {
                        std::uint64_t bytes = v;
                        if (n >= 2) {
                            if (std::strncmp(unit, "KiB", 3) == 0 || std::strncmp(unit, "kB", 2) == 0) {
                                bytes = v * 1024ULL;
                            } else if (std::strncmp(unit, "MiB", 3) == 0) {
                                bytes = v * 1024ULL * 1024ULL;
                            }
                        }
                        best_vram_bytes = std::max(best_vram_bytes, bytes);
                    }
                }
            }
            std::fclose(f);
        }
        ::closedir(dir);
        h.vram_proc_gb = best_vram_bytes > 0 ? float(double(best_vram_bytes) * kInvGiB) : 0.0f;
    }
    // Fallback for AMD / Intel / Steam Deck via Linux DRM sysfs:
    auto read_sysfs_u64 = [](const char* path, std::uint64_t& out) -> bool {
        FILE* f = std::fopen(path, "r");
        if (!f) {
            return false;
        }
        unsigned long long v = 0;
        const int r = std::fscanf(f, "%llu", &v);
        std::fclose(f);
        if (r == 1) {
            out = v;
            return true;
        }
        return false;
    };
    for (const char* card : {"/sys/class/drm/card0/device", "/sys/class/drm/card1/device"}) {
        char p[512];
        std::uint64_t val = 0;
        std::snprintf(p, sizeof(p), "%s/gpu_busy_percent", card);
        if (read_sysfs_u64(p, val)) {
            h.gpu_drv_util_pct = int(val);
            h.has_gpu_sensors = true;
            std::snprintf(p, sizeof(p), "%s/mem_info_vram_used", card);
            if (read_sysfs_u64(p, val)) {
                h.vram_used_gb = float(double(val) / (1024.0 * 1024.0 * 1024.0));
            }
            std::snprintf(p, sizeof(p), "%s/mem_info_vram_total", card);
            if (read_sysfs_u64(p, val)) {
                h.vram_total_gb = float(double(val) / (1024.0 * 1024.0 * 1024.0));
            }
            char hm_dir[256];
            std::snprintf(hm_dir, sizeof(hm_dir), "%s/hwmon", card);
            if (DIR* dir = ::opendir(hm_dir)) {
                while (struct dirent* ent = ::readdir(dir)) {
                    if (std::strncmp(ent->d_name, "hwmon", 5) != 0) {
                        continue;
                    }
                    std::uint64_t pwr = 0;
                    std::snprintf(p, sizeof(p), "%s/%s/power1_average", hm_dir, ent->d_name);
                    bool has_pwr = read_sysfs_u64(p, pwr);
                    if (!has_pwr || pwr == 0) {
                        pwr = 0;
                        std::snprintf(p, sizeof(p), "%s/%s/power1_input", hm_dir, ent->d_name);
                        has_pwr = read_sysfs_u64(p, pwr);
                    }
                    if (has_pwr && pwr > 0) {
                        h.gpu_power_w = float(double(pwr) * 1e-6);
                        BbStats::gpu_power_mw.store(static_cast<std::uint32_t>(pwr / 1000ull),
                                                    std::memory_order_relaxed);
                    }
                    std::uint64_t tmp = 0;
                    std::snprintf(p, sizeof(p), "%s/%s/temp1_input", hm_dir, ent->d_name);
                    if (read_sysfs_u64(p, tmp)) {
                        h.gpu_temp_c = int(tmp / 1000);
                    }
                    std::uint64_t frq = 0;
                    std::snprintf(p, sizeof(p), "%s/%s/freq1_input", hm_dir, ent->d_name);
                    if (read_sysfs_u64(p, frq)) {
                        h.gpu_clock_mhz = int(frq / 1000000);
                    }
                    break;
                }
                ::closedir(dir);
            }
            break;
        }
    }
#endif

    // Universal `VK_EXT_memory_budget` fallback (primary path for AMD Radeon / Intel Arc on
    // Windows WDDM via DXGI `QueryVideoMemoryInfo`, and fallback on Linux iGPUs without sysfs VRAM):
    if (h.vram_proc_gb <= 0.01f) {
        if (const auto* vk_inst = g_vk_instance.load(std::memory_order_acquire);
            vk_inst && vk_inst->CanReportMemoryUsage()) {
            const u64 usage_bytes = vk_inst->GetDeviceMemoryUsage();
            const u64 budget_bytes = vk_inst->GetDeviceMemoryBudgetNow();
            if (usage_bytes > 0) {
                h.vram_proc_gb = float(double(usage_bytes) * kInvGiB);
            }
            if (budget_bytes > 0 && h.vram_total_gb <= 0.01f) {
                h.vram_total_gb = float(double(budget_bytes) * kInvGiB);
            }
        }
    }
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static void AppendLogFmt(std::string& dst, const char* fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    if (static_cast<std::size_t>(n) < sizeof(tmp)) {
        dst.append(tmp, static_cast<std::size_t>(n));
        return;
    }
    std::string big(static_cast<std::size_t>(n) + 1u, '\0');
    va_start(ap, fmt);
    std::vsnprintf(big.data(), big.size(), fmt, ap);
    va_end(ap);
    dst.append(big.data(), static_cast<std::size_t>(n));
}

/// Offloads blocking GPU sensor queries (NVML/sysfs/fdinfo), HUD text file writes,
/// periodic stdout telemetry writes, Linux `/proc/self/task/*` scans, and `fflush(stdout)`
/// off `bb:Present` so frame pacing never stalls on driver RM locks or pipe/filesystem I/O.
class AsyncTelemetryWorker {
public:
    struct SensorSnapshot {
        bool has_gpu_sensors = false;
        float gpu_power_w = 0.0f;
        int gpu_clock_mhz = 0;
        int gpu_temp_c = 0;
        int gpu_drv_util_pct = -1;
        float vram_proc_gb = 0.0f;
        float vram_used_gb = 0.0f;
        float vram_total_gb = 0.0f;
        bool has_sys_ram = false;
        float ram_proc_gb = 0.0f;
        float ram_sys_used_gb = 0.0f;
        float ram_sys_total_gb = 0.0f;
        int proc_cpu_pct = -1;
        int sys_cpu_pct = -1;
        int cpu_clock_mhz = 0;
        int cpu_temp_c = 0;
    };

    static AsyncTelemetryWorker& Get() {
        static AsyncTelemetryWorker inst;
        return inst;
    }

    void CopySensorsInto(HudBreakdown& h) noexcept {
        std::unique_lock lk{sensor_mutex, std::try_to_lock};
        if (!lk.owns_lock()) {
            return;
        }
        h.has_gpu_sensors = sensors.has_gpu_sensors;
        h.gpu_power_w = sensors.gpu_power_w;
        h.gpu_clock_mhz = sensors.gpu_clock_mhz;
        h.gpu_temp_c = sensors.gpu_temp_c;
        h.gpu_drv_util_pct = sensors.gpu_drv_util_pct;
        h.vram_proc_gb = sensors.vram_proc_gb;
        h.vram_used_gb = sensors.vram_used_gb;
        h.vram_total_gb = sensors.vram_total_gb;
        h.has_sys_ram = sensors.has_sys_ram;
        h.ram_proc_gb = sensors.ram_proc_gb;
        h.ram_sys_used_gb = sensors.ram_sys_used_gb;
        h.ram_sys_total_gb = sensors.ram_sys_total_gb;
        h.proc_cpu_pct = sensors.proc_cpu_pct;
        h.sys_cpu_pct = sensors.sys_cpu_pct;
        h.cpu_clock_mhz = sensors.cpu_clock_mhz;
        h.cpu_temp_c = sensors.cpu_temp_c;
    }

    void EnqueueHudFileWrite(std::string text) {
        {
            std::scoped_lock lk{job_mutex};
            pending_hud_file = std::move(text);
            has_hud_file = true;
        }
        cv.notify_one();
    }

    void EnqueueFileAppend(std::string path, std::string text) {
        if (path.empty() || text.empty()) {
            return;
        }
        {
            std::scoped_lock lk{job_mutex};
            pending_file_appends.emplace_back(std::move(path), std::move(text));
        }
        cv.notify_one();
    }

    void EnqueueThreadCpuAndFlush(bool sample_cpu, std::uint64_t frames, double window_sec,
                                  bool print_cpu, std::string stdout_text = {}) {
        {
            std::scoped_lock lk{job_mutex};
            if (!stdout_text.empty()) {
                if (pending_stdout_log.size() > 64u * 1024u) {
                    pending_stdout_log.clear();
                }
                pending_stdout_log += stdout_text;
            }
            if (sample_cpu) {
                pending_cpu_sample = true;
                pending_cpu_frames = frames;
                pending_cpu_window = window_sec;
                pending_cpu_print = print_cpu;
            }
            pending_stdout_flush = true;
        }
        cv.notify_one();
    }

    void WakeForSensors() {
        {
            std::scoped_lock lk{job_mutex};
            wake_sensors = true;
        }
        cv.notify_one();
    }

    ~AsyncTelemetryWorker() {
        {
            std::scoped_lock lk{job_mutex};
            stop = true;
        }
        cv.notify_one();
        if (worker.joinable()) {
            worker.join();
        }
    }

private:
    AsyncTelemetryWorker() : worker([this] { Run(); }) {}

    void Run() {
#ifdef __linux__
        pthread_setname_np(pthread_self(), "bb:Telemetry");
        (void)setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 15);
#elif defined(_WIN32)
        // Keep background NVML/PDH/file telemetry strictly below game/render threads on 4-6c CPUs.
        (void)SetThreadPriority(GetCurrentThread(), -2 /* THREAD_PRIORITY_LOWEST */);
#endif
        using Clock = std::chrono::steady_clock;
        auto next_sensor_poll = Clock::now();
        while (true) {
            std::string hud_file_text;
            std::string stdout_log;
            std::vector<std::pair<std::string, std::string>> file_appends;
            bool do_hud_file = false;
            bool do_cpu = false;
            std::uint64_t cpu_frames = 0;
            double cpu_window = 0.0;
            bool cpu_print = false;
            bool do_flush = false;
            bool do_sensors = false;

            {
                std::unique_lock lk{job_mutex};
                auto has_work = [this] {
                    return stop || has_hud_file || pending_cpu_sample || pending_stdout_flush ||
                           !pending_stdout_log.empty() || !pending_file_appends.empty() ||
                           wake_sensors;
                };
                // When HUD/telemetry is off, sleep indefinitely with zero NVML/PDH timer wakeups.
                if (BbStats::HudTelemetryActive()) {
                    cv.wait_until(lk, next_sensor_poll, has_work);
                } else {
                    cv.wait(lk, has_work);
                }
                if (stop) {
                    break;
                }
                if (wake_sensors) {
                    wake_sensors = false;
                    if (BbStats::HudTelemetryActive()) {
                        next_sensor_poll = Clock::now();
                    }
                }
                if (has_hud_file) {
                    hud_file_text = std::move(pending_hud_file);
                    has_hud_file = false;
                    do_hud_file = true;
                }
                if (!pending_stdout_log.empty()) {
                    stdout_log = std::move(pending_stdout_log);
                    pending_stdout_log.clear();
                }
                if (!pending_file_appends.empty()) {
                    file_appends.swap(pending_file_appends);
                }
                if (pending_cpu_sample) {
                    do_cpu = true;
                    cpu_frames = pending_cpu_frames;
                    cpu_window = pending_cpu_window;
                    cpu_print = pending_cpu_print;
                    pending_cpu_sample = false;
                }
                if (pending_stdout_flush) {
                    do_flush = true;
                    pending_stdout_flush = false;
                }
            }

            const auto now = Clock::now();
            if (BbStats::HudTelemetryActive() && now >= next_sensor_poll) {
                do_sensors = true;
                next_sensor_poll = now + std::chrono::milliseconds(1500);
            }

            if (do_sensors) {
                HudBreakdown tmp{};
                const u64 nvml_t0 = BbFrameRate::NowMonotonicNs();
                PollGpuHwSensors(tmp);
                const u64 nvml_t1 = BbFrameRate::NowMonotonicNs();
                BbStats::last_nvml_poll_ns.store(nvml_t1, std::memory_order_relaxed);
                BbStats::last_nvml_poll_dur_ns.store(
                    nvml_t1 > nvml_t0 ? (nvml_t1 - nvml_t0) : 0ull, std::memory_order_relaxed);
                BbSysInfo::LiveSysSensors sys_tmp{};
                BbSysInfo::PollLiveSystemSensors(sys_tmp);
                std::scoped_lock slk{sensor_mutex};
                sensors.has_gpu_sensors = tmp.has_gpu_sensors;
                sensors.gpu_power_w = tmp.gpu_power_w;
                sensors.gpu_clock_mhz = tmp.gpu_clock_mhz;
                sensors.gpu_temp_c = tmp.gpu_temp_c;
                sensors.gpu_drv_util_pct = tmp.gpu_drv_util_pct;
                sensors.vram_proc_gb = tmp.vram_proc_gb;
                sensors.vram_used_gb = tmp.vram_used_gb;
                sensors.vram_total_gb = tmp.vram_total_gb;
                sensors.has_sys_ram = sys_tmp.has_ram;
                sensors.ram_proc_gb = sys_tmp.ram_proc_gb;
                sensors.ram_sys_used_gb = sys_tmp.ram_sys_used_gb;
                sensors.ram_sys_total_gb = sys_tmp.ram_sys_total_gb;
                sensors.proc_cpu_pct = sys_tmp.proc_cpu_pct;
                sensors.sys_cpu_pct = sys_tmp.sys_cpu_pct;
                sensors.cpu_clock_mhz = sys_tmp.cpu_clock_mhz;
                sensors.cpu_temp_c = sys_tmp.cpu_temp_c;
                auto to_mb = [](float gb) noexcept -> std::uint32_t {
                    return gb > 0.001f ? static_cast<std::uint32_t>(gb * 1024.0f + 0.5f) : 0u;
                };
                BbStats::sensor_proc_cpu_pct.store(sys_tmp.proc_cpu_pct, std::memory_order_relaxed);
                BbStats::sensor_sys_cpu_pct.store(sys_tmp.sys_cpu_pct, std::memory_order_relaxed);
                BbStats::sensor_gpu_drv_util_pct.store(tmp.gpu_drv_util_pct,
                                                       std::memory_order_relaxed);
                BbStats::sensor_vram_proc_mb.store(to_mb(tmp.vram_proc_gb),
                                                   std::memory_order_relaxed);
                BbStats::sensor_vram_sys_mb.store(to_mb(tmp.vram_used_gb),
                                                  std::memory_order_relaxed);
                BbStats::sensor_vram_total_mb.store(to_mb(tmp.vram_total_gb),
                                                    std::memory_order_relaxed);
                BbStats::sensor_ram_proc_mb.store(sys_tmp.has_ram ? to_mb(sys_tmp.ram_proc_gb) : 0u,
                                                  std::memory_order_relaxed);
                BbStats::sensor_ram_sys_mb.store(
                    sys_tmp.has_ram ? to_mb(sys_tmp.ram_sys_used_gb) : 0u,
                    std::memory_order_relaxed);
                BbStats::sensor_ram_total_mb.store(
                    sys_tmp.has_ram ? to_mb(sys_tmp.ram_sys_total_gb) : 0u,
                    std::memory_order_relaxed);
            }

            if (do_hud_file) {
#ifndef _WIN32
                if (FILE* f = std::fopen("/tmp/bb_frame_hud.txt", "w")) {
                    std::fputs(hud_file_text.c_str(), f);
                    std::fclose(f);
                }
#endif
                if (FILE* f = std::fopen("logs/bb_frame_hud.txt", "w")) {
                    std::fputs(hud_file_text.c_str(), f);
                    std::fclose(f);
                }
            }

            for (const auto& [fpath, fdata] : file_appends) {
                std::error_code fec;
                const std::filesystem::path p{fpath};
                if (p.has_parent_path()) {
                    std::filesystem::create_directories(p.parent_path(), fec);
                }
                if (FILE* f = std::fopen(fpath.c_str(), "a")) {
                    std::fwrite(fdata.data(), 1, fdata.size(), f);
                    std::fflush(f);
                    std::fclose(f);
                }
            }

            if (!stdout_log.empty()) {
                std::fwrite(stdout_log.data(), 1, stdout_log.size(), stdout);
            }

#ifndef _WIN32
            if (do_cpu) {
                SampleThreadCpu(cpu_frames, cpu_window, cpu_print);
                if (cpu_print && cpu_frames > 0) {
                    static const bool wait_log_on = [] {
                        const char* wl = std::getenv("BB_WAIT_LOG");
                        return wl && wl[0] != '\0';
                    }();
                    if (wait_log_on) {
                        runtime_wait_report(double(cpu_frames));
                    }
                }
            }
#endif
            if (do_flush) {
                std::fflush(stdout);
            }
        }
    }

#ifndef _WIN32
    void SampleThreadCpu(std::uint64_t frames, double window_sec, bool print_out) {
        struct PrevEntry {
            int tid;
            std::uint64_t runtime_ns;
        };
        struct Row {
            int tid;
            std::uint64_t delta_ns;
            char name[24];
        };
        static std::vector<PrevEntry> prev;
        static bool seeded = false;
        static const long clk_tck = std::max<long>(1, sysconf(_SC_CLK_TCK));
        static const long hw_threads = std::max<long>(1, sysconf(_SC_NPROCESSORS_ONLN));

        std::vector<PrevEntry> next;
        std::vector<Row> rows;
        next.reserve(64);
        rows.reserve(64);

        if (DIR* dir = opendir("/proc/self/task")) {
            char path[128];
            char buf[512];
            while (struct dirent* ent = readdir(dir)) {
                if (ent->d_name[0] < '0' || ent->d_name[0] > '9') {
                    continue;
                }
                const int tid = std::atoi(ent->d_name);
                if (tid <= 0) {
                    continue;
                }
                std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
                const int fd = open(path, O_RDONLY);
                if (fd < 0) {
                    continue;
                }
                const ssize_t n = read(fd, buf, sizeof(buf) - 1);
                close(fd);
                if (n <= 0) {
                    continue;
                }
                buf[n] = '\0';
                const char* rparen = std::strrchr(buf, ')');
                if (!rparen || rparen[1] == '\0') {
                    continue;
                }
                const char* p = rparen + 2;
                for (int field = 0; field < 11 && *p; ++field) {
                    while (*p == ' ') ++p;
                    while (*p && *p != ' ') ++p;
                }
                char* endp = nullptr;
                const unsigned long long utime = std::strtoull(p, &endp, 10);
                if (!endp || endp == p) {
                    continue;
                }
                const unsigned long long stime = std::strtoull(endp, &endp, 10);
                const std::uint64_t runtime_ns =
                    static_cast<std::uint64_t>((double(utime + stime) * 1e9) / double(clk_tck));
                next.push_back({tid, runtime_ns});

                if (seeded && print_out) {
                    std::uint64_t prev_ns = 0;
                    bool found = false;
                    for (const auto& e : prev) {
                        if (e.tid == tid) {
                            prev_ns = e.runtime_ns;
                            found = true;
                            break;
                        }
                    }
                    const std::uint64_t delta_ns =
                        (found && runtime_ns >= prev_ns) ? (runtime_ns - prev_ns) : 0ULL;
                    if (delta_ns == 0) {
                        continue;
                    }
                    Row row{};
                    row.tid = tid;
                    row.delta_ns = delta_ns;
                    const char* lparen = std::strchr(buf, '(');
                    if (lparen && rparen > lparen + 1) {
                        const std::size_t len =
                            std::min<std::size_t>(static_cast<std::size_t>(rparen - lparen - 1),
                                                  sizeof(row.name) - 1);
                        std::memcpy(row.name, lparen + 1, len);
                        row.name[len] = '\0';
                    }
                    if (row.name[0] == '\0') {
                        std::snprintf(row.name, sizeof(row.name), "tid:%d", tid);
                    }
                    rows.push_back(row);
                }
            }
            closedir(dir);
        }

        const bool was_seeded = seeded;
        prev = std::move(next);
        seeded = true;
        if (!print_out || !was_seeded || rows.empty() || frames == 0 || window_sec <= 0.0) {
            return;
        }
        std::uint64_t total_ns = 0;
        for (const auto& r : rows) {
            total_ns += r.delta_ns;
        }
        std::sort(rows.begin(), rows.end(),
                  [](const Row& a, const Row& b) { return a.delta_ns > b.delta_ns; });
        const double total_ms_pf = double(total_ns) / (double(frames) * 1e6);
        const double pct_all =
            (double(total_ns) / (window_sec * 1e9 * double(hw_threads))) * 100.0;
        std::printf("Thread CPU (ms/frame, total %.2f ms = %.1f%% of %ldT):",
                    total_ms_pf, pct_all, hw_threads);
        const std::size_t show = std::min<std::size_t>(rows.size(), 14);
        for (std::size_t i = 0; i < show; ++i) {
            const double ms = double(rows[i].delta_ns) / (double(frames) * 1e6);
            if (ms < 0.02 && i >= 6) {
                break;
            }
            std::printf("%s %s %.2f", i ? "," : "", rows[i].name, ms);
        }
        std::printf("\n");
    }
#endif

    std::mutex sensor_mutex;
    SensorSnapshot sensors{};

    std::mutex job_mutex;
    std::condition_variable cv;
    bool stop = false;
    bool has_hud_file = false;
    std::string pending_hud_file;
    std::string pending_stdout_log;
    std::vector<std::pair<std::string, std::string>> pending_file_appends;
    bool pending_cpu_sample = false;
    std::uint64_t pending_cpu_frames = 0;
    double pending_cpu_window = 0.0;
    bool pending_cpu_print = false;
    bool pending_stdout_flush = false;
    bool wake_sensors = false;
    std::thread worker;
};

void UpdateHudBreakdown(HudBreakdown& h) {
    using Clock = std::chrono::steady_clock;
    static bool first = true;
    static Clock::time_point last_time{};
    static Clock::time_point last_file_dump{};
    static std::uint64_t last_tsc = 0;
    static std::uint64_t last_frames = 0;
    static std::uint64_t last_fg_frames = 0;
    static std::uint64_t last_fg_hudless = 0, last_fg_dispatches = 0;
    static std::uint64_t last_draws = 0, last_dispatches = 0, last_submits = 0;
    static std::uint64_t last_idle_ns = 0, last_gnm_wait_ns = 0;
    static std::uint64_t last_main_cpu_ns = 0, last_main_cpu_frames = 0;
    static std::uint64_t last_pacer_sleep_ns = 0, last_pacer_frames = 0, last_main_sync_wait_ns = 0;
    static std::uint64_t last_ll_sleep_ns = 0;
    static std::uint64_t last_present_ns = 0, last_sync_rec_ns = 0, last_host_copy_ns = 0;
    static std::uint64_t last_pipe_drains = 0, last_pipe_drain_cyc = 0, last_pipe_busy_cyc = 0;
    static std::uint64_t last_pipe_pkts = 0, last_pipe_tasks = 0, last_res_pkts = 0,
                         last_res_busy_cyc = 0, last_res_wakes = 0, last_b_wait_res_cyc = 0;
    static std::uint64_t last_ring_bufs = 0, last_ring_copies = 0, last_ring_bytes = 0;
    static std::uint64_t last_fpso_hits = 0, last_fpso_full = 0;
    static std::uint64_t last_faults = 0, last_eop = 0;
    static std::uint64_t last_native_hits = 0, last_native_misses = 0;
    static std::uint64_t last_native_tex_hits = 0, last_native_tex_misses = 0;
    static std::uint64_t last_native_stream_draws = 0, last_legacy_stream_draws = 0;
    static std::uint64_t last_desc_saved = 0, last_desc_total = 0;
    static std::uint64_t last_hw_busy_ns = 0, last_hw_gap_ns = 0, last_hw_inter_gap_ns = 0,
                         last_hw_frames = 0;
    static std::array<std::uint64_t, BbStats::GpuCat_Count> last_hw_cat_ns{};
    static std::array<std::uint64_t, BbStats::GpuSub_Count> last_hw_subcat_ns{};
    static std::array<std::uint64_t, BbSections::Count> last_ca{}, last_cb{};

    const auto now = Clock::now();
    const std::uint64_t tsc = __rdtsc();
    const std::uint64_t cur_frames = BbStats::frame_number.load(std::memory_order_relaxed);
    if (first) {
        first = false;
        last_time = now;
        last_file_dump = now;
        last_tsc = tsc;
        last_frames = cur_frames;
        last_fg_frames = BbStats::fg_interpolated_frames.load(std::memory_order_relaxed);
        last_fg_hudless = BbStats::fg_hudless_frames.load(std::memory_order_relaxed);
        last_fg_dispatches = BbStats::fg_total_dispatches.load(std::memory_order_relaxed);
        last_draws = BbStats::draws.load(std::memory_order_relaxed);
        last_dispatches = BbStats::dispatches.load(std::memory_order_relaxed);
        last_submits = Vulkan::Scheduler::recorded_submissions.load(std::memory_order_relaxed);
        last_idle_ns = BbStats::gpu_idle_ns.load(std::memory_order_relaxed);
        last_gnm_wait_ns = BbStats::gnm_frame_wait_ns.load(std::memory_order_relaxed);
        last_main_cpu_ns = BbStats::main_cpu_busy_ns.load(std::memory_order_relaxed);
        last_main_cpu_frames = BbStats::main_cpu_frames.load(std::memory_order_relaxed);
        last_pacer_sleep_ns = BbStats::pacer_sleep_ns.load(std::memory_order_relaxed);
        last_pacer_frames = BbStats::pacer_frames.load(std::memory_order_relaxed);
        last_main_sync_wait_ns = BbStats::main_sync_wait_ns.load(std::memory_order_relaxed);
        last_ll_sleep_ns = BbStats::low_latency_sleep_ns.load(std::memory_order_relaxed);
        last_present_ns = BbStats::present_wait_ns.load(std::memory_order_relaxed);
        last_sync_rec_ns = BbStats::sync_recording_ns.load(std::memory_order_relaxed) +
                           BbStats::tick_wait_ns.load(std::memory_order_relaxed);
        last_host_copy_ns = BbStats::host_copies_wait_ns.load(std::memory_order_relaxed) +
                            BbStats::copy_threads_wait_ns.load(std::memory_order_relaxed);
        last_pipe_drains = BbSections::pipe_drains.load(std::memory_order_relaxed);
        last_pipe_drain_cyc = BbSections::pipe_drain_cycles.load(std::memory_order_relaxed);
        last_pipe_busy_cyc = BbSections::pipe_busy_cycles.load(std::memory_order_relaxed);
        last_pipe_pkts = BbSections::pipe_packets.load(std::memory_order_relaxed);
        last_pipe_tasks = BbSections::pipe_tasks.load(std::memory_order_relaxed);
        last_res_pkts = BbSections::resolve_packets.load(std::memory_order_relaxed);
        last_res_busy_cyc = BbSections::resolve_busy_cycles.load(std::memory_order_relaxed);
        last_res_wakes = BbSections::resolve_wakes.load(std::memory_order_relaxed);
        last_b_wait_res_cyc = BbSections::stage_b_wait_res_cycles.load(std::memory_order_relaxed);
        last_ring_bufs = BbSections::ring_buffers.load(std::memory_order_relaxed);
        last_ring_copies = BbSections::ring_copies.load(std::memory_order_relaxed);
        last_ring_bytes = BbSections::ring_bytes.load(std::memory_order_relaxed);
        last_fpso_hits = BbSections::fast_pso_hits.load(std::memory_order_relaxed);
        last_fpso_full = BbSections::fast_pso_full.load(std::memory_order_relaxed);
        last_faults = BbStats::tracker_faults_total.load(std::memory_order_relaxed);
        last_eop = BbStats::legacy_eop_decoded.load(std::memory_order_relaxed);
        last_native_hits = BbStats::native_buf_hits.load(std::memory_order_relaxed);
        last_native_misses = BbStats::native_buf_misses.load(std::memory_order_relaxed);
        last_native_tex_hits = BbStats::native_tex_hits.load(std::memory_order_relaxed);
        last_native_tex_misses = BbStats::native_tex_misses.load(std::memory_order_relaxed);
        last_native_stream_draws = BbStats::native_stream_draws.load(std::memory_order_relaxed);
        last_legacy_stream_draws = BbStats::legacy_stream_draws.load(std::memory_order_relaxed);
        last_desc_saved = BbStats::desc_push_saved.load(std::memory_order_relaxed);
        last_desc_total = BbStats::desc_push_total.load(std::memory_order_relaxed);
        last_hw_busy_ns = BbStats::hw_gpu_busy_ns.load(std::memory_order_relaxed);
        last_hw_gap_ns = BbStats::hw_gpu_gap_ns.load(std::memory_order_relaxed);
        last_hw_inter_gap_ns = BbStats::hw_gpu_inter_gap_ns.load(std::memory_order_relaxed);
        last_hw_frames = BbStats::hw_gpu_frames.load(std::memory_order_relaxed);
        for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
            last_hw_cat_ns[c] = BbStats::hw_gpu_cat_ns[c].load(std::memory_order_relaxed);
        }
        for (std::size_t sc = 0; sc < BbStats::GpuSub_Count; ++sc) {
            last_hw_subcat_ns[sc] = BbStats::hw_gpu_subcat_ns[sc].load(std::memory_order_relaxed);
        }
        for (std::size_t i = 0; i < BbSections::Count; ++i) {
            last_ca[i] = BbSections::cycles_a[i].load(std::memory_order_relaxed);
            last_cb[i] = BbSections::cycles_b[i].load(std::memory_order_relaxed);
        }
        present_ms_sum_accum = 0.0;
        present_ms_sq_sum_accum = 0.0;
        present_ms_count_accum = 0;
        return;
    }

    const double dt = std::chrono::duration<double>(now - last_time).count();
    if (dt < 0.35) {
        return;
    }
    AsyncTelemetryWorker::Get().CopySensorsInto(h);
    const std::uint32_t raw_df32 =
        static_cast<std::uint32_t>(cur_frames) - static_cast<std::uint32_t>(last_frames);
    const std::uint64_t df = raw_df32 > 0 ? static_cast<std::uint64_t>(raw_df32) : 1ULL;
    const double inv_f = 1.0 / double(df);
    const std::uint64_t dtsc = tsc > last_tsc ? tsc - last_tsc : 1;
    const double cyc_per_ms = double(dtsc) / (dt * 1000.0);
    const auto cyc_to_ms = [&](std::uint64_t c) -> float {
        return cyc_per_ms > 0.0 ? float((double(c) / cyc_per_ms) * inv_f) : 0.0f;
    };
    const auto ns_to_ms = [&](std::uint64_t ns) -> float {
        return float((double(ns) * 1e-6) * inv_f);
    };

    const std::uint64_t cur_draws = BbStats::draws.load(std::memory_order_relaxed);
    const std::uint64_t cur_dispatches = BbStats::dispatches.load(std::memory_order_relaxed);
    const std::uint64_t cur_submits =
        Vulkan::Scheduler::recorded_submissions.load(std::memory_order_relaxed);
    const std::uint64_t cur_idle_ns = BbStats::gpu_idle_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_gnm_wait_ns = BbStats::gnm_frame_wait_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_main_cpu_ns = BbStats::main_cpu_busy_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_main_cpu_frames = BbStats::main_cpu_frames.load(std::memory_order_relaxed);
    const std::uint64_t cur_pacer_sleep_ns = BbStats::pacer_sleep_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_pacer_frames = BbStats::pacer_frames.load(std::memory_order_relaxed);
    const std::uint64_t cur_main_sync_wait_ns =
        BbStats::main_sync_wait_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_ll_sleep_ns =
        BbStats::low_latency_sleep_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_present_ns = BbStats::present_wait_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_sync_rec_ns = BbStats::sync_recording_ns.load(std::memory_order_relaxed) +
                                          BbStats::tick_wait_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_host_copy_ns =
        BbStats::host_copies_wait_ns.load(std::memory_order_relaxed) +
        BbStats::copy_threads_wait_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_pipe_drains = BbSections::pipe_drains.load(std::memory_order_relaxed);
    const std::uint64_t cur_pipe_drain_cyc =
        BbSections::pipe_drain_cycles.load(std::memory_order_relaxed);
    const std::uint64_t cur_pipe_busy_cyc =
        BbSections::pipe_busy_cycles.load(std::memory_order_relaxed);
    const std::uint64_t cur_pipe_pkts = BbSections::pipe_packets.load(std::memory_order_relaxed);
    const std::uint64_t cur_pipe_tasks = BbSections::pipe_tasks.load(std::memory_order_relaxed);
    const std::uint64_t cur_res_pkts = BbSections::resolve_packets.load(std::memory_order_relaxed);
    const std::uint64_t cur_res_busy_cyc =
        BbSections::resolve_busy_cycles.load(std::memory_order_relaxed);
    const std::uint64_t cur_res_wakes = BbSections::resolve_wakes.load(std::memory_order_relaxed);
    const std::uint64_t cur_b_wait_res_cyc =
        BbSections::stage_b_wait_res_cycles.load(std::memory_order_relaxed);
    const std::uint64_t cur_ring_bufs = BbSections::ring_buffers.load(std::memory_order_relaxed);
    const std::uint64_t cur_ring_copies = BbSections::ring_copies.load(std::memory_order_relaxed);
    const std::uint64_t cur_ring_bytes = BbSections::ring_bytes.load(std::memory_order_relaxed);
    const std::uint64_t cur_fpso_hits = BbSections::fast_pso_hits.load(std::memory_order_relaxed);
    const std::uint64_t cur_fpso_full = BbSections::fast_pso_full.load(std::memory_order_relaxed);
    const std::uint64_t cur_faults =
        BbStats::tracker_faults_total.load(std::memory_order_relaxed);
    const std::uint64_t cur_eop = BbStats::legacy_eop_decoded.load(std::memory_order_relaxed);
    const std::uint64_t cur_native_hits =
        BbStats::native_buf_hits.load(std::memory_order_relaxed);
    const std::uint64_t cur_native_misses =
        BbStats::native_buf_misses.load(std::memory_order_relaxed);
    const std::uint64_t cur_native_tex_hits =
        BbStats::native_tex_hits.load(std::memory_order_relaxed);
    const std::uint64_t cur_native_tex_misses =
        BbStats::native_tex_misses.load(std::memory_order_relaxed);
    const std::uint64_t cur_native_stream_draws =
        BbStats::native_stream_draws.load(std::memory_order_relaxed);
    const std::uint64_t cur_legacy_stream_draws =
        BbStats::legacy_stream_draws.load(std::memory_order_relaxed);
    const std::uint64_t cur_desc_saved =
        BbStats::desc_push_saved.load(std::memory_order_relaxed);
    const std::uint64_t cur_desc_total =
        BbStats::desc_push_total.load(std::memory_order_relaxed);
    const std::uint64_t cur_hw_busy_ns =
        BbStats::hw_gpu_busy_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_hw_gap_ns =
        BbStats::hw_gpu_gap_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_hw_inter_gap_ns =
        BbStats::hw_gpu_inter_gap_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_hw_frames =
        BbStats::hw_gpu_frames.load(std::memory_order_relaxed);
    std::array<std::uint64_t, BbStats::GpuCat_Count> cur_hw_cat_ns{};
    for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
        cur_hw_cat_ns[c] = BbStats::hw_gpu_cat_ns[c].load(std::memory_order_relaxed);
    }
    std::array<std::uint64_t, BbStats::GpuSub_Count> cur_hw_subcat_ns{};
    for (std::size_t sc = 0; sc < BbStats::GpuSub_Count; ++sc) {
        cur_hw_subcat_ns[sc] = BbStats::hw_gpu_subcat_ns[sc].load(std::memory_order_relaxed);
    }

    const auto safe_delta = [](std::uint64_t cur, std::uint64_t last) -> std::uint64_t {
        return cur >= last ? (cur - last) : cur;
    };

    std::array<std::uint64_t, BbSections::Count> dca{}, dcb{};
    for (std::size_t i = 0; i < BbSections::Count; ++i) {
        const std::uint64_t ca = BbSections::cycles_a[i].load(std::memory_order_relaxed);
        const std::uint64_t cb = BbSections::cycles_b[i].load(std::memory_order_relaxed);
        dca[i] = safe_delta(ca, last_ca[i]);
        dcb[i] = safe_delta(cb, last_cb[i]);
        last_ca[i] = ca;
        last_cb[i] = cb;
    }

    const std::uint64_t d_draws = safe_delta(cur_draws, last_draws);
    const std::uint64_t d_dispatches = safe_delta(cur_dispatches, last_dispatches);
    const std::uint64_t d_submits = safe_delta(cur_submits, last_submits);
    const std::uint64_t d_faults = safe_delta(cur_faults, last_faults);
    const std::uint64_t dh = safe_delta(cur_native_hits, last_native_hits);
    const std::uint64_t dm = safe_delta(cur_native_misses, last_native_misses);
    const std::uint64_t dth = safe_delta(cur_native_tex_hits, last_native_tex_hits);
    const std::uint64_t dtm = safe_delta(cur_native_tex_misses, last_native_tex_misses);
    const std::uint64_t dns = safe_delta(cur_native_stream_draws, last_native_stream_draws);
    const std::uint64_t dls = safe_delta(cur_legacy_stream_draws, last_legacy_stream_draws);
    const std::uint64_t dds = safe_delta(cur_desc_saved, last_desc_saved);
    const std::uint64_t ddt = safe_delta(cur_desc_total, last_desc_total);

    const std::uint64_t cur_fg_frames =
        BbStats::fg_interpolated_frames.load(std::memory_order_relaxed);
    const std::uint64_t cur_fg_hudless =
        BbStats::fg_hudless_frames.load(std::memory_order_relaxed);
    const std::uint64_t cur_fg_dispatches =
        BbStats::fg_total_dispatches.load(std::memory_order_relaxed);
    const std::uint64_t d_fg = safe_delta(cur_fg_frames, last_fg_frames);
    const std::uint64_t d_fg_hudless = safe_delta(cur_fg_hudless, last_fg_hudless);
    const std::uint64_t d_fg_disp = safe_delta(cur_fg_dispatches, last_fg_dispatches);
    last_fg_frames = cur_fg_frames;
    last_fg_hudless = cur_fg_hudless;
    last_fg_dispatches = cur_fg_dispatches;

    const std::uint64_t disp_frames = df + d_fg;
    h.base_fps = float(double(df) / dt);
    h.fps = float(double(disp_frames) / dt);
    h.frame_ms = float((dt * 1000.0) / double(disp_frames));
    h.fg_active = d_fg > 0;
    h.fg_mult =
        h.fg_active ? std::clamp(BbStats::fg_multiplier.load(std::memory_order_relaxed), 2, 4) : 1;
    h.fg_backend = h.fg_active ? BbStats::fg_backend.load(std::memory_order_relaxed) : 0;
    if (d_fg_disp > 0) {
        h.fg_hudless_pct = float(100.0 * double(d_fg_hudless) / double(d_fg_disp));
    } else if (!h.fg_active) {
        h.fg_hudless_pct = 0.0f;
    }
    if (present_ms_count_accum > 1) {
        const double mean_p = present_ms_sum_accum / double(present_ms_count_accum);
        const double var_p =
            std::max(0.0, (present_ms_sq_sum_accum / double(present_ms_count_accum)) - mean_p * mean_p);
        h.jitter_ms = float(std::sqrt(var_p));
    } else {
        h.jitter_ms = 0.0f;
    }
    h.draws_pf = float(double(d_draws) * inv_f);
    h.dispatches_pf = float(double(d_dispatches) * inv_f);
    h.submits_pf = float(double(d_submits) * inv_f);
    h.drains_pf = float(double(safe_delta(cur_pipe_drains, last_pipe_drains)) * inv_f);
    h.faults_ps = float(double(d_faults) / dt);
    h.eop_pf = float(double(safe_delta(cur_eop, last_eop)) * inv_f);
    h.native_buf_pct = (dh + dm) > 0 ? float(100.0 * double(dh) / double(dh + dm)) : 0.0f;
    h.native_tex_pct = (dth + dtm) > 0 ? float(100.0 * double(dth) / double(dth + dtm)) : 0.0f;
    h.native_stream_pct = (dns + dls) > 0 ? float(100.0 * double(dns) / double(dns + dls)) : 0.0f;
    h.desc_saved_pct = ddt > 0 ? float(100.0 * double(dds) / double(ddt)) : 0.0f;

    const std::uint64_t d_hw_frames = safe_delta(cur_hw_frames, last_hw_frames);
    if (d_hw_frames > 0) {
        h.has_hw_gpu = true;
        const double inv_hw_f = 1.0 / double(d_hw_frames);
        h.hw_gpu_busy_ms = float(double(safe_delta(cur_hw_busy_ns, last_hw_busy_ns)) * 1e-6 * inv_hw_f);
        h.hw_gpu_gap_ms = float(double(safe_delta(cur_hw_gap_ns, last_hw_gap_ns)) * 1e-6 * inv_hw_f);
        h.hw_gpu_inter_gap_ms =
            float(double(safe_delta(cur_hw_inter_gap_ns, last_hw_inter_gap_ns)) * 1e-6 * inv_hw_f);
        std::size_t top_c = 0;
        float top_ms = -1.0f;
        for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
            const float c_ms =
                float(double(safe_delta(cur_hw_cat_ns[c], last_hw_cat_ns[c])) * 1e-6 * inv_hw_f);
            h.hw_gpu_cat_ms[c] = c_ms;
            if (c_ms > top_ms) {
                top_ms = c_ms;
                top_c = c;
            }
        }
        for (std::size_t sc = 0; sc < BbStats::GpuSub_Count; ++sc) {
            h.hw_gpu_subcat_ms[sc] = float(
                double(safe_delta(cur_hw_subcat_ns[sc], last_hw_subcat_ns[sc])) * 1e-6 * inv_hw_f);
        }
        h.top_gpu_cat = top_c;
    }

    h.idle_a_ms = ns_to_ms(safe_delta(cur_idle_ns, last_idle_ns));
    const float raw_gnm_wait_ms = ns_to_ms(safe_delta(cur_gnm_wait_ns, last_gnm_wait_ns));
    const std::uint64_t d_main_cpu_frames = safe_delta(cur_main_cpu_frames, last_main_cpu_frames);
    if (d_main_cpu_frames > 0) {
        const float raw_main_cpu_ms = float(double(safe_delta(cur_main_cpu_ns, last_main_cpu_ns)) *
                                            1e-6 / double(d_main_cpu_frames));
        // Report MOMainThread's true CLOCK_THREAD_CPUTIME_ID unclamped by Stage A's busy time:
        // MOMainThread runs in parallel on CCD0 Core 0 whether DrawPipe is on or off.
        h.game_cpu_work_ms = std::clamp(raw_main_cpu_ms, 0.02f, std::max(0.02f, h.frame_ms));
        const float max_non_cpu_ms = std::max(0.0f, h.frame_ms - h.game_cpu_work_ms);
        h.gnm_wait_ms = std::min(raw_gnm_wait_ms, max_non_cpu_ms);
        h.fps_cap_sleep_ms = 0.0f;
        h.ll_sleep_ms = 0.0f;
    } else {
        h.game_cpu_work_ms = h.idle_a_ms;
        h.gnm_wait_ms = std::min(raw_gnm_wait_ms, h.frame_ms);
        h.fps_cap_sleep_ms = 0.0f;
        h.ll_sleep_ms = 0.0f;
    }

    const float a_decode_ms = cyc_to_ms(dca[BbSections::ADecode]);
    h.a_ring_ms = cyc_to_ms(dca[BbSections::ARing]);
    h.a_drain_ms = cyc_to_ms(safe_delta(cur_pipe_drain_cyc, last_pipe_drain_cyc));
    h.a_flush_ms = cyc_to_ms(dca[BbSections::Flush]);
    h.a_pm4_pipe_ms = std::max(0.0f, a_decode_ms - h.a_ring_ms);
    h.a_total_ms = h.a_pm4_pipe_ms + h.a_ring_ms + h.a_drain_ms;

    h.gpu_present_ms = ns_to_ms(safe_delta(cur_present_ns, last_present_ns));
    const float raw_sync_rec_ms = ns_to_ms(safe_delta(cur_sync_rec_ns, last_sync_rec_ns));
    h.sync_rec_ms = std::max(0.0f, raw_sync_rec_ms - h.gpu_present_ms);
    h.host_copy_ms = ns_to_ms(safe_delta(cur_host_copy_ns, last_host_copy_ns));

    const float raw_b_total_ms = cyc_to_ms(safe_delta(cur_pipe_busy_cyc, last_pipe_busy_cyc));
    h.b_total_ms = std::max(0.0f, raw_b_total_ms - h.gpu_present_ms);
    const std::uint64_t b_vert_idx_cyc =
        dcb[BbSections::ResolveVertexBuffers] + dcb[BbSections::ResolveIndexBuffer];
    h.b_obtain_ms = cyc_to_ms(dcb[BbSections::ObtainBuffer]);
    h.b_vram_ms = cyc_to_ms(dcb[BbSections::ObtainVram]);
    h.b_bind_buf_ms = cyc_to_ms(dcb[BbSections::BindBuffers]);
    h.b_vtx_idx_ms = cyc_to_ms(b_vert_idx_cyc);
    h.b_bind_tex_ms = cyc_to_ms(dcb[BbSections::BindTextures]);
    h.b_pipe_bind_ms = cyc_to_ms(dcb[BbSections::PipelineBind]);
    h.b_prep_state_ms = cyc_to_ms(dcb[BbSections::PrepareRenderState]);
    h.b_begin_rp_ms = cyc_to_ms(dcb[BbSections::BeginRendering]);
    h.b_emit_vtx_ms = cyc_to_ms(dcb[BbSections::EmitVertexBuffers]);
    h.b_dyn_state_ms = cyc_to_ms(dcb[BbSections::UpdateDynamicState]);
    h.b_kick_ms = cyc_to_ms(dcb[BbSections::Kick]);
    // Fold ObtainVram into Buffers and DispatchRecord into RenderPass+Draw/Disp so all 5 sub-rows
    // stay permanently visible without flickering legacy rows.
    h.b_buffers_ms = h.b_bind_buf_ms + h.b_vtx_idx_ms + h.b_vram_ms;
    h.b_tex_desc_ms = h.b_bind_tex_ms + h.b_pipe_bind_ms;
    h.b_motion_hle_ms = cyc_to_ms(dcb[BbSections::Motion] +
                                  dcb[BbSections::Preupload] + dcb[BbSections::DispatchRecord]);
    h.b_state_pass_ms = h.b_prep_state_ms + h.b_begin_rp_ms + h.b_emit_vtx_ms +
                        h.b_dyn_state_ms + h.b_kick_ms + h.b_motion_hle_ms;
    h.b_tasks_ms = std::max(0.0f, cyc_to_ms(dcb[BbSections::Task]) - h.gpu_present_ms);
    h.b_packet_misc_ms =
        std::max(0.0f, h.b_total_ms - (h.b_buffers_ms + h.b_tex_desc_ms + h.b_state_pass_ms +
                                       h.b_tasks_ms));
    h.b_flush_ms = cyc_to_ms(dcb[BbSections::Flush]);
    h.b_busy_pct =
        h.frame_ms > 0.01f ? std::clamp(100.0f * h.b_total_ms / h.frame_ms, 0.0f, 100.0f) : 0.0f;

    h.pipe_pkts_pf = float(double(safe_delta(cur_pipe_pkts, last_pipe_pkts)) * inv_f);
    h.pipe_tasks_pf = float(double(safe_delta(cur_pipe_tasks, last_pipe_tasks)) * inv_f);
    h.resolve_pkts_pf = float(double(safe_delta(cur_res_pkts, last_res_pkts)) * inv_f);
    h.resolve_busy_ms = cyc_to_ms(safe_delta(cur_res_busy_cyc, last_res_busy_cyc));
    h.resolve_wakes_pf = float(double(safe_delta(cur_res_wakes, last_res_wakes)) * inv_f);
    h.stage_b_wait_res_ms = cyc_to_ms(safe_delta(cur_b_wait_res_cyc, last_b_wait_res_cyc));
    h.ring_bufs_pf = float(double(safe_delta(cur_ring_bufs, last_ring_bufs)) * inv_f);
    h.ring_copies_pf = float(double(safe_delta(cur_ring_copies, last_ring_copies)) * inv_f);
    h.ring_kib_pf = float((double(safe_delta(cur_ring_bytes, last_ring_bytes)) / 1024.0) * inv_f);
    const float b_draw_rec_ms = cyc_to_ms(dcb[BbSections::DrawRecord]);
    const float b_disp_rec_ms = cyc_to_ms(dcb[BbSections::DispatchRecord]);
    const float b_packet_ms = std::max(0.0f, cyc_to_ms(dcb[BbSections::Packet]) - h.gpu_present_ms);
    h.b_unpack_ms = std::max(0.0f, b_packet_ms - b_draw_rec_ms - h.b_tasks_ms - b_disp_rec_ms);
    h.b_draw_misc_ms = std::max(0.0f, b_draw_rec_ms - (h.b_buffers_ms + h.b_tex_desc_ms +
                                                       h.b_state_pass_ms));
    h.b_occ_sort_ms = cyc_to_ms(dcb[BbSections::BOccSort]);
    h.b_draw_emit_ms = cyc_to_ms(dcb[BbSections::BDrawEmit]);

    // Stage A granular X-Ray breakdown:
    // - Pipelined mode (Stage B active): real 5-way breakdown from BbSections::cycles_a:
    //   2a. PM4 Decode & Regs | 2b. FastPSO Select | 2c. PostDraw & Pack | 2d. Ring Consts | 2e. Misc & Sync
    // - Direct Inline mode (Stage B inactive): legacy 5-way inline Vulkan breakdown.
    const float a_tasks_ms = std::max(0.0f, cyc_to_ms(dca[BbSections::Task]) - h.gpu_present_ms);
    const float a_sync_base_ms = h.a_flush_ms + a_tasks_ms + h.a_drain_ms;
    const float a_draw_ms = cyc_to_ms(dca[BbSections::ADraw]);
    const float a_pipeline_ms = cyc_to_ms(dca[BbSections::APipeline]);
    const float a_postdraw_ms = cyc_to_ms(dca[BbSections::APostDraw]);
    h.a_prepared_ms = cyc_to_ms(dca[BbSections::APrepared]);
    h.a_cull_batch_ms = cyc_to_ms(dca[BbSections::ACullBatch]);
    h.a_cull_micro_ms = cyc_to_ms(dca[BbSections::ACullMicro]);
    h.a_cull_vsm_ms = cyc_to_ms(dca[BbSections::ACullVsm]);
    h.a_cull_light_ms = cyc_to_ms(dca[BbSections::ACullLight]);
    h.a_cull_vel_ms = cyc_to_ms(dca[BbSections::ACullVel]);
    h.a_cull_vfx_ms = cyc_to_ms(dca[BbSections::ACullVfx]);
    h.a_fpso_sig_ms = cyc_to_ms(dca[BbSections::AFpsoSig]);
    h.a_fpso_flat_ms = cyc_to_ms(dca[BbSections::AFpsoFlat]);
    h.a_fpso_match_ms = cyc_to_ms(dca[BbSections::AFpsoMatch]);
    const std::uint64_t dfh = safe_delta(cur_fpso_hits, last_fpso_hits);
    const std::uint64_t dff = safe_delta(cur_fpso_full, last_fpso_full);
    h.fast_pso_hit_pct = (dfh + dff) > 0 ? float(100.0 * double(dfh) / double(dfh + dff)) : 100.0f;
    h.fast_pso_full_pf = float(double(dff) * inv_f);
    h.a_sync_base_ms = a_sync_base_ms;
    h.a_pipelined_breakdown = (h.b_total_ms >= 0.02f);
    if (h.a_pipelined_breakdown) {
        const float a_post_only_ms = std::max(0.0f, a_postdraw_ms - h.a_ring_ms);
        const float a_draw_misc_ms = std::max(0.0f, a_draw_ms - a_pipeline_ms - a_postdraw_ms);
        h.a_buf_ring_ms = a_pipeline_ms;      // 2b. FastPSO Select
        h.a_tex_desc_ms = a_post_only_ms;     // 2c. PostDraw & Pack
        h.a_state_draw_ms = h.a_ring_ms;      // 2d. Ring Consts
        h.a_submit_sync_ms = a_draw_misc_ms + a_sync_base_ms; // 2e. Draw Misc & Sync
        h.a_decode_pso_ms = std::max(
            0.0f, h.a_total_ms - (h.a_buf_ring_ms + h.a_tex_desc_ms + h.a_state_draw_ms +
                                  h.a_submit_sync_ms));       // 2a. PM4 Decode & Regs
    } else {
        const float a_buf_only_ms = cyc_to_ms(dca[BbSections::BindBuffers] +
                                              dca[BbSections::ResolveVertexBuffers] +
                                              dca[BbSections::ResolveIndexBuffer]);
        h.a_buf_ring_ms = a_buf_only_ms + h.a_ring_ms;
        h.a_tex_desc_ms = cyc_to_ms(dca[BbSections::BindTextures] + dca[BbSections::PipelineBind]);
        const float a_draw_disp_total_ms =
            cyc_to_ms(dca[BbSections::DrawRecord] + dca[BbSections::DispatchRecord]);
        h.a_state_draw_ms = std::max(
            0.0f, a_draw_disp_total_ms - (a_buf_only_ms + h.a_tex_desc_ms));
        h.a_submit_sync_ms = a_sync_base_ms;
        h.a_decode_pso_ms = std::max(0.0f, h.a_total_ms - (h.a_buf_ring_ms + h.a_tex_desc_ms +
                                                           h.a_state_draw_ms + h.a_submit_sync_ms));
        // Mirror unified thread Vulkan sub-sections into `B_Sub` telemetry so `[bb_frame]`
        // shows exact per-function timing in 2-pipeline mode too.
        h.b_bind_buf_ms = cyc_to_ms(dca[BbSections::BindBuffers]);
        h.b_vtx_idx_ms = cyc_to_ms(dca[BbSections::ResolveVertexBuffers] +
                                   dca[BbSections::ResolveIndexBuffer]);
        h.b_bind_tex_ms = cyc_to_ms(dca[BbSections::BindTextures]);
        h.b_pipe_bind_ms = cyc_to_ms(dca[BbSections::PipelineBind]);
        h.b_prep_state_ms = cyc_to_ms(dca[BbSections::PrepareRenderState]);
        h.b_begin_rp_ms = cyc_to_ms(dca[BbSections::BeginRendering]);
        h.b_emit_vtx_ms = cyc_to_ms(dca[BbSections::EmitVertexBuffers]);
        h.b_dyn_state_ms = cyc_to_ms(dca[BbSections::UpdateDynamicState]);
        h.b_kick_ms = cyc_to_ms(dca[BbSections::Kick]);
        h.b_motion_hle_ms = cyc_to_ms(dca[BbSections::Motion] + dca[BbSections::Preupload] +
                                      dca[BbSections::DispatchRecord]);
        h.b_occ_sort_ms = cyc_to_ms(dca[BbSections::BOccSort]);
        h.b_draw_emit_ms = cyc_to_ms(dca[BbSections::BDrawEmit]);
        const float u_state_sum = h.b_prep_state_ms + h.b_begin_rp_ms + h.b_emit_vtx_ms +
                                  h.b_dyn_state_ms + h.b_kick_ms + h.b_motion_hle_ms;
        h.b_draw_misc_ms = std::max(
            0.0f, cyc_to_ms(dca[BbSections::DrawRecord]) - (a_buf_only_ms + h.a_tex_desc_ms +
                                                            u_state_sum));
    }

    // CPU 1 (Main Thread) 5-bucket X-Ray breakdown for live F9 overlay (zero overhead: ~50 tasks/f).
    if (BbSections::main_xray.installed.load(std::memory_order_relaxed)) {
        static std::array<std::uint64_t, BbSections::MainXRay::MaxGroups> last_hud_t0{};
        static std::array<std::int8_t, BbSections::MainXRay::MaxGroups> bucket_cache{};
        static bool hud_mx_seeded = false;
        const std::size_t gcnt = std::min<std::size_t>(
            BbSections::main_xray.group_count.load(std::memory_order_acquire),
            BbSections::MainXRay::MaxGroups);
        std::array<std::uint64_t, 5> b_cyc{};
        for (std::size_t g = 0; g < gcnt; ++g) {
            const std::uint64_t cur_c =
                BbSections::main_xray.cycles_t0[g].load(std::memory_order_relaxed);
            const std::uint64_t dc =
                (hud_mx_seeded && cur_c >= last_hud_t0[g]) ? (cur_c - last_hud_t0[g]) : 0ULL;
            last_hud_t0[g] = cur_c;
            if (dc == 0) {
                continue;
            }
            std::int8_t b = bucket_cache[g];
            if (b == 0 && BbSections::main_xray.name_ready[g].load(std::memory_order_acquire)) {
                const char* nm = BbSections::main_xray.names[g];
                if (std::strcmp(nm, "AdhocDraw") == 0) {
                    b = 1;
                } else if (std::strcmp(nm, "MoveMapStep") == 0) {
                    b = 2;
                } else if (std::strcmp(nm, "GraphicsStep") == 0 ||
                           std::strcmp(nm, "LocationStep") == 0) {
                    b = 3;
                } else if (std::strncmp(nm, "Havok", 5) == 0) {
                    b = 4;
                } else {
                    b = 5;
                }
                bucket_cache[g] = b;
            }
            const std::size_t bi = (b >= 1 && b <= 5) ? static_cast<std::size_t>(b - 1) : 4u;
            b_cyc[bi] += dc;
        }
        if (hud_mx_seeded && (b_cyc[0] + b_cyc[1] + b_cyc[2] + b_cyc[3] + b_cyc[4]) > 0) {
            h.c1_xray_valid = true;
            h.c1_adhoc_ms = cyc_to_ms(b_cyc[0]);
            h.c1_movemap_ms = cyc_to_ms(b_cyc[1]);
            h.c1_gfx_loc_ms = cyc_to_ms(b_cyc[2]);
            h.c1_havok_ms = cyc_to_ms(b_cyc[3]);
            h.c1_misc_ms = cyc_to_ms(b_cyc[4]);
        }
        hud_mx_seeded = true;
    }

    const auto effective_fps_cap = []() noexcept -> int {
        if (BbFrameRate::Unlocked()) {
            return BbFrameRate::EffectiveLimit();
        }
        if (const int live = BbFrameRate::EffectiveLimit(); live > 0) {
            return live;
        }
        static const int env_cap = [] {
            if (const char* lim = std::getenv("BB_FPS_LIMIT"); lim && std::atoi(lim) > 0) {
                return std::atoi(lim);
            }
            if (const char* fps = std::getenv("BB_FPS");
                fps && *fps && std::strcmp(fps, "uncap") != 0 && std::atoi(fps) > 0) {
                return std::atoi(fps);
            }
            return 0;
        }();
        return env_cap;
    };
    const int fps_cap = effective_fps_cap();
    h.fps_cap_active = fps_cap;
    const std::uint64_t d_pacer_frames = safe_delta(cur_pacer_frames, last_pacer_frames);
    if (d_pacer_frames > 0) {
        const float max_non_cpu_ms = std::max(0.0f, h.frame_ms - h.game_cpu_work_ms - h.gnm_wait_ms);
        const float measured_pacer_sleep_ms =
            float(double(safe_delta(cur_pacer_sleep_ns, last_pacer_sleep_ns)) * 1e-6 /
                  double(d_pacer_frames));
        const float measured_ll_sleep_ms =
            float(double(safe_delta(cur_ll_sleep_ns, last_ll_sleep_ns)) * 1e-6 /
                  double(d_pacer_frames));
        h.fps_cap_sleep_ms =
            fps_cap > 0 ? std::clamp(measured_pacer_sleep_ms, 0.0f, max_non_cpu_ms) : 0.0f;
        h.ll_sleep_ms = std::clamp(measured_ll_sleep_ms, 0.0f,
                                   std::max(0.0f, max_non_cpu_ms - h.fps_cap_sleep_ms));
        const float raw_sync_wait_ms =
            d_main_cpu_frames > 0
                ? float(double(safe_delta(cur_main_sync_wait_ns, last_main_sync_wait_ns)) * 1e-6 /
                        double(d_main_cpu_frames))
                : 0.0f;
        h.main_sync_wait_ms = std::clamp(
            raw_sync_wait_ms - h.gnm_wait_ms, 0.0f,
            std::max(0.0f, max_non_cpu_ms - h.fps_cap_sleep_ms - h.ll_sleep_ms));
    } else if (fps_cap > 0 && d_main_cpu_frames > 0) {
        const float max_pipeline_ms = std::max(
            {h.game_cpu_work_ms + h.gnm_wait_ms, h.a_total_ms, h.b_total_ms, h.hw_gpu_busy_ms});
        const float max_sleep_ms =
            std::max(0.0f, h.frame_ms - h.game_cpu_work_ms - h.gnm_wait_ms);
        const float measured_ll_sleep_ms =
            float(double(safe_delta(cur_ll_sleep_ns, last_ll_sleep_ns)) * 1e-6 /
                  double(d_main_cpu_frames));
        h.ll_sleep_ms = std::clamp(measured_ll_sleep_ms, 0.0f, max_sleep_ms);
        h.fps_cap_sleep_ms = std::clamp(h.frame_ms - max_pipeline_ms - h.ll_sleep_ms, 0.0f,
                                        std::max(0.0f, max_sleep_ms - h.ll_sleep_ms));
        h.main_sync_wait_ms = 0.0f;
    } else {
        h.ll_sleep_ms = 0.0f;
        h.main_sync_wait_ms = 0.0f;
    }

    // Exact 15.0-second wall-clock sliding average across all active render scenes
    // (including <300-draw interiors/menus after occlusion/batch culling). Automatically
    // resets on FPS cap / AA / upscaler / render-scale changes so stale regime samples
    // never linger after toggling settings.
    static HudSlidingWindow win{};
    static bool has_prev_mode = false;
    static std::uint64_t prev_mode_sig = 0;
    const auto& cfg_s = BbSettings::Get();
    const std::uint64_t mode_sig =
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(fps_cap)) << 32) ^
        (static_cast<std::uint64_t>(static_cast<std::uint8_t>(BbSettings::EffectiveUpscaler())) << 24) ^
        (static_cast<std::uint64_t>(static_cast<std::uint8_t>(cfg_s.aa_mode.load(std::memory_order_relaxed))) << 16) ^
        (static_cast<std::uint64_t>(static_cast<std::uint16_t>(cfg_s.active_render_width.load(std::memory_order_relaxed))) << 48) ^
        static_cast<std::uint64_t>(static_cast<std::uint16_t>(cfg_s.active_render_height.load(std::memory_order_relaxed)));
    const bool mode_changed = has_prev_mode && (mode_sig != prev_mode_sig);
    has_prev_mode = true;
    prev_mode_sig = mode_sig;
    if (reset_hud_avg.exchange(false, std::memory_order_relaxed) || mode_changed) {
        win.Reset();
    }
    const float gpu_wait_now_ms = h.gpu_present_ms + h.sync_rec_ms + h.host_copy_ms;
    if (raw_df32 > 0 && dt > 0.0 && dt <= 5.0 && h.draws_pf >= 1.0f) {
        const double f_weight = double(df);
        HudSampleSlot s{};
        s.end_time = now;
        s.frames = df;
        s.fg_frames = d_fg;
        s.time_s = dt;
        s.present_ms_sum = present_ms_sum_accum;
        s.present_ms_sq_sum = present_ms_sq_sum_accum;
        s.present_ms_count = present_ms_count_accum;
        s.draws = d_draws;
        s.dispatches = d_dispatches;
        s.submits = d_submits;
        s.faults = d_faults;
        s.native_buf_hits = dh;
        s.native_buf_total = dh + dm;
        s.native_tex_hits = dth;
        s.native_tex_total = dth + dtm;
        s.native_stream_hits = dns;
        s.native_stream_total = dns + dls;
        s.desc_saved = dds;
        s.desc_total = ddt;
        s.idle_a_ms = double(h.idle_a_ms) * f_weight;
        s.gnm_wait_ms = double(h.gnm_wait_ms) * f_weight;
        s.game_cpu_work_ms = double(h.game_cpu_work_ms) * f_weight;
        s.c1_adhoc_ms = double(h.c1_adhoc_ms) * f_weight;
        s.c1_movemap_ms = double(h.c1_movemap_ms) * f_weight;
        s.c1_gfx_loc_ms = double(h.c1_gfx_loc_ms) * f_weight;
        s.c1_havok_ms = double(h.c1_havok_ms) * f_weight;
        s.c1_misc_ms = double(h.c1_misc_ms) * f_weight;
        s.fps_cap_sleep_ms = double(h.fps_cap_sleep_ms) * f_weight;
        s.ll_sleep_ms = double(h.ll_sleep_ms) * f_weight;
        s.main_sync_wait_ms = double(h.main_sync_wait_ms) * f_weight;
        s.a_pm4_pipe_ms = double(h.a_pm4_pipe_ms) * f_weight;
        s.a_ring_ms = double(h.a_ring_ms) * f_weight;
        s.a_drain_ms = double(h.a_drain_ms) * f_weight;
        s.a_decode_pso_ms = double(h.a_decode_pso_ms) * f_weight;
        s.a_buf_ring_ms = double(h.a_buf_ring_ms) * f_weight;
        s.a_tex_desc_ms = double(h.a_tex_desc_ms) * f_weight;
        s.a_state_draw_ms = double(h.a_state_draw_ms) * f_weight;
        s.a_submit_sync_ms = double(h.a_submit_sync_ms) * f_weight;
        s.b_total_ms = double(h.b_total_ms) * f_weight;
        s.b_buffers_ms = double(h.b_buffers_ms) * f_weight;
        s.b_tex_desc_ms = double(h.b_tex_desc_ms) * f_weight;
        s.b_state_pass_ms = double(h.b_state_pass_ms) * f_weight;
        s.b_tasks_ms = double(h.b_tasks_ms) * f_weight;
        s.b_packet_misc_ms = double(h.b_packet_misc_ms) * f_weight;
        s.gpu_wait_ms = double(gpu_wait_now_ms) * f_weight;
        if (d_hw_frames > 0) {
            const double hw_weight = double(d_hw_frames);
            s.hw_gpu_frames = d_hw_frames;
            s.hw_gpu_busy_ms = double(h.hw_gpu_busy_ms) * hw_weight;
            s.hw_gpu_gap_ms = double(h.hw_gpu_gap_ms) * hw_weight;
            s.hw_gpu_inter_gap_ms = double(h.hw_gpu_inter_gap_ms) * hw_weight;
            for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
                s.hw_gpu_cat_ms[c] = double(h.hw_gpu_cat_ms[c]) * hw_weight;
            }
            for (std::size_t sc = 0; sc < BbStats::GpuSub_Count; ++sc) {
                s.hw_gpu_subcat_ms[sc] = double(h.hw_gpu_subcat_ms[sc]) * hw_weight;
            }
        }
        win.Push(s);
    } else if (win.count > 0) {
        win.EvictExpired(now);
        win.RecomputeSum();
    }
    present_ms_sum_accum = 0.0;
    present_ms_sq_sum_accum = 0.0;
    present_ms_count_accum = 0;

    if (win.sum.frames > 0 && win.sum.time_s > 0.0) {
        const double inv_af = 1.0 / double(win.sum.frames);
        const std::uint64_t sum_disp = win.sum.frames + win.sum.fg_frames;
        h.has_avg = true;
        h.window_s = float(win.sum.time_s);
        h.avg_base_fps = float(double(win.sum.frames) / win.sum.time_s);
        h.avg_fps = float(double(sum_disp) / win.sum.time_s);
        h.avg_frame_ms = float((win.sum.time_s * 1000.0) / double(sum_disp));
        if (win.sum.present_ms_count > 1) {
            const double mean_p = win.sum.present_ms_sum / double(win.sum.present_ms_count);
            const double var_p = std::max(
                0.0, (win.sum.present_ms_sq_sum / double(win.sum.present_ms_count)) - mean_p * mean_p);
            h.avg_jitter_ms = float(std::sqrt(var_p));
        } else {
            h.avg_jitter_ms = h.jitter_ms;
        }
        h.avg_draws_pf = float(double(win.sum.draws) * inv_af);
        h.avg_dispatches_pf = float(double(win.sum.dispatches) * inv_af);
        h.avg_submits_pf = float(double(win.sum.submits) * inv_af);
        h.avg_faults_ps = float(double(win.sum.faults) / win.sum.time_s);
        h.avg_native_buf_pct = win.sum.native_buf_total > 0
                                   ? float(100.0 * double(win.sum.native_buf_hits) /
                                           double(win.sum.native_buf_total))
                                   : h.native_buf_pct;
        h.avg_native_tex_pct = win.sum.native_tex_total > 0
                                   ? float(100.0 * double(win.sum.native_tex_hits) /
                                           double(win.sum.native_tex_total))
                                   : h.native_tex_pct;
        h.avg_native_stream_pct = win.sum.native_stream_total > 0
                                      ? float(100.0 * double(win.sum.native_stream_hits) /
                                              double(win.sum.native_stream_total))
                                      : h.native_stream_pct;
        h.avg_desc_saved_pct =
            win.sum.desc_total > 0
                ? float(100.0 * double(win.sum.desc_saved) / double(win.sum.desc_total))
                : h.desc_saved_pct;
        h.avg_idle_a_ms = float(win.sum.idle_a_ms * inv_af);
        h.avg_gnm_wait_ms = float(win.sum.gnm_wait_ms * inv_af);
        h.avg_game_cpu_work_ms = float(win.sum.game_cpu_work_ms * inv_af);
        h.avg_c1_adhoc_ms = float(win.sum.c1_adhoc_ms * inv_af);
        h.avg_c1_movemap_ms = float(win.sum.c1_movemap_ms * inv_af);
        h.avg_c1_gfx_loc_ms = float(win.sum.c1_gfx_loc_ms * inv_af);
        h.avg_c1_havok_ms = float(win.sum.c1_havok_ms * inv_af);
        h.avg_c1_misc_ms = float(win.sum.c1_misc_ms * inv_af);
        h.avg_fps_cap_sleep_ms = float(win.sum.fps_cap_sleep_ms * inv_af);
        h.avg_ll_sleep_ms = float(win.sum.ll_sleep_ms * inv_af);
        h.avg_main_sync_wait_ms = float(win.sum.main_sync_wait_ms * inv_af);
        h.avg_a_pm4_pipe_ms = float(win.sum.a_pm4_pipe_ms * inv_af);
        h.avg_a_ring_ms = float(win.sum.a_ring_ms * inv_af);
        h.avg_a_drain_ms = float(win.sum.a_drain_ms * inv_af);
        h.avg_a_total_ms = h.avg_a_pm4_pipe_ms + h.avg_a_ring_ms + h.avg_a_drain_ms;
        h.avg_a_decode_pso_ms = float(win.sum.a_decode_pso_ms * inv_af);
        h.avg_a_buf_ring_ms = float(win.sum.a_buf_ring_ms * inv_af);
        h.avg_a_tex_desc_ms = float(win.sum.a_tex_desc_ms * inv_af);
        h.avg_a_state_draw_ms = float(win.sum.a_state_draw_ms * inv_af);
        h.avg_a_submit_sync_ms = float(win.sum.a_submit_sync_ms * inv_af);
        h.avg_b_total_ms = float(win.sum.b_total_ms * inv_af);
        h.avg_b_buffers_ms = float(win.sum.b_buffers_ms * inv_af);
        h.avg_b_tex_desc_ms = float(win.sum.b_tex_desc_ms * inv_af);
        h.avg_b_state_pass_ms = float(win.sum.b_state_pass_ms * inv_af);
        h.avg_b_tasks_ms = float(win.sum.b_tasks_ms * inv_af);
        h.avg_b_packet_misc_ms = float(win.sum.b_packet_misc_ms * inv_af);
        h.avg_b_busy_pct =
            h.avg_frame_ms > 0.01f
                ? std::clamp(100.0f * h.avg_b_total_ms / h.avg_frame_ms, 0.0f, 100.0f)
                : h.b_busy_pct;
        h.avg_gpu_wait_ms = float(win.sum.gpu_wait_ms * inv_af);
        if (win.sum.hw_gpu_frames > 0) {
            const double inv_hw = 1.0 / double(win.sum.hw_gpu_frames);
            h.avg_hw_gpu_busy_ms = float(win.sum.hw_gpu_busy_ms * inv_hw);
            h.avg_hw_gpu_gap_ms = float(win.sum.hw_gpu_gap_ms * inv_hw);
            h.avg_hw_gpu_inter_gap_ms = float(win.sum.hw_gpu_inter_gap_ms * inv_hw);
            for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
                h.avg_hw_gpu_cat_ms[c] = float(win.sum.hw_gpu_cat_ms[c] * inv_hw);
            }
            for (std::size_t sc = 0; sc < BbStats::GpuSub_Count; ++sc) {
                h.avg_hw_gpu_subcat_ms[sc] = float(win.sum.hw_gpu_subcat_ms[sc] * inv_hw);
            }
        } else {
            h.avg_hw_gpu_busy_ms = h.hw_gpu_busy_ms;
            h.avg_hw_gpu_gap_ms = h.hw_gpu_gap_ms;
            h.avg_hw_gpu_inter_gap_ms = h.hw_gpu_inter_gap_ms;
            h.avg_hw_gpu_cat_ms = h.hw_gpu_cat_ms;
            h.avg_hw_gpu_subcat_ms = h.hw_gpu_subcat_ms;
        }
    } else {
        h.has_avg = false;
        h.window_s = 0.0f;
        h.avg_base_fps = h.base_fps;
        h.avg_fps = h.fps;
        h.avg_frame_ms = h.frame_ms;
        h.avg_jitter_ms = h.jitter_ms;
        h.avg_draws_pf = h.draws_pf;
        h.avg_dispatches_pf = h.dispatches_pf;
        h.avg_submits_pf = h.submits_pf;
        h.avg_faults_ps = h.faults_ps;
        h.avg_native_buf_pct = h.native_buf_pct;
        h.avg_native_tex_pct = h.native_tex_pct;
        h.avg_native_stream_pct = h.native_stream_pct;
        h.avg_desc_saved_pct = h.desc_saved_pct;
        h.avg_idle_a_ms = h.idle_a_ms;
        h.avg_gnm_wait_ms = h.gnm_wait_ms;
        h.avg_game_cpu_work_ms = h.game_cpu_work_ms;
        h.avg_fps_cap_sleep_ms = h.fps_cap_sleep_ms;
        h.avg_ll_sleep_ms = h.ll_sleep_ms;
        h.avg_main_sync_wait_ms = h.main_sync_wait_ms;
        h.avg_a_pm4_pipe_ms = h.a_pm4_pipe_ms;
        h.avg_a_ring_ms = h.a_ring_ms;
        h.avg_a_drain_ms = h.a_drain_ms;
        h.avg_a_total_ms = h.a_total_ms;
        h.avg_a_decode_pso_ms = h.a_decode_pso_ms;
        h.avg_a_buf_ring_ms = h.a_buf_ring_ms;
        h.avg_a_tex_desc_ms = h.a_tex_desc_ms;
        h.avg_a_state_draw_ms = h.a_state_draw_ms;
        h.avg_a_submit_sync_ms = h.a_submit_sync_ms;
        h.avg_b_total_ms = h.b_total_ms;
        h.avg_b_buffers_ms = h.b_buffers_ms;
        h.avg_b_tex_desc_ms = h.b_tex_desc_ms;
        h.avg_b_state_pass_ms = h.b_state_pass_ms;
        h.avg_b_tasks_ms = h.b_tasks_ms;
        h.avg_b_packet_misc_ms = h.b_packet_misc_ms;
        h.avg_b_busy_pct = h.b_busy_pct;
        h.avg_gpu_wait_ms = gpu_wait_now_ms;
        h.avg_hw_gpu_busy_ms = h.hw_gpu_busy_ms;
        h.avg_hw_gpu_gap_ms = h.hw_gpu_gap_ms;
        h.avg_hw_gpu_inter_gap_ms = h.hw_gpu_inter_gap_ms;
        h.avg_hw_gpu_cat_ms = h.hw_gpu_cat_ms;
        h.avg_hw_gpu_subcat_ms = h.hw_gpu_subcat_ms;
    }

    // Determine primary bottleneck across parallel stages (and detect active FPS limiter):
    const float cap_budget_ms = fps_cap > 0 ? (1000.0f / float(fps_cap)) : 0.0f;
    const float game_cpu_bound_ms = std::max(0.0f, h.game_cpu_work_ms - h.a_drain_ms);
    const float stage_a_work_ms = h.a_total_ms;
    const float avg_stage_a_work_ms = h.avg_a_total_ms;
    const float serial_a_chain_ms = game_cpu_bound_ms + h.gnm_wait_ms + stage_a_work_ms;
    const float stage_b_work_ms = h.b_total_ms;
    const float gpu_sync_ms = h.gpu_present_ms >= 0.50f
                                  ? (h.b_total_ms + h.gpu_present_ms + h.sync_rec_ms)
                                  : gpu_wait_now_ms;
    const float max_active_ms =
        std::max({stage_b_work_ms, stage_a_work_ms, h.hw_gpu_busy_ms, h.gnm_wait_ms, game_cpu_bound_ms});

    // Only report FPS Cap Active when the limiter is genuinely sleeping / throttling the frame,
    // never when Stage A or GPU render passes consume ~90-100% of the frame budget with 0 ms sleep.
    const bool cap_throttling =
        fps_cap > 0 &&
        ((h.fps_cap_sleep_ms >= 0.15f && h.fps >= float(fps_cap) * 0.94f &&
          max_active_ms < cap_budget_ms * 0.95f) ||
         (h.fps >= float(fps_cap) * 0.99f && max_active_ms < cap_budget_ms * 0.90f));

    if (cap_throttling) {
        h.bottleneck_kind = 5;
        if (h.hw_gpu_busy_ms >= stage_b_work_ms && h.hw_gpu_busy_ms >= game_cpu_bound_ms &&
            h.hw_gpu_busy_ms >= stage_a_work_ms) {
            h.bottleneck_ms = h.hw_gpu_busy_ms;
            h.avg_bottleneck_ms = h.avg_hw_gpu_busy_ms;
            h.bottleneck_en = "FPS Cap (Max: GPU)";
        } else if (game_cpu_bound_ms >= stage_b_work_ms && game_cpu_bound_ms >= stage_a_work_ms) {
            h.bottleneck_ms = game_cpu_bound_ms;
            h.avg_bottleneck_ms = h.avg_game_cpu_work_ms;
            h.bottleneck_en = "FPS Cap (Max: Game CPU)";
        } else if (stage_b_work_ms >= stage_a_work_ms) {
            h.bottleneck_ms = stage_b_work_ms;
            h.avg_bottleneck_ms = h.avg_b_total_ms;
            h.bottleneck_en = "FPS Cap (Max: Stage B)";
        } else {
            h.bottleneck_ms = stage_a_work_ms;
            h.avg_bottleneck_ms = avg_stage_a_work_ms;
            h.bottleneck_en = "FPS Cap (Max: Stage A)";
        }
        h.bottleneck_ru = h.bottleneck_en;
    } else {
        const float max_unit_ms =
            std::max({stage_b_work_ms, stage_a_work_ms, h.hw_gpu_busy_ms, game_cpu_bound_ms});
        const bool ext_present_throttled =
            h.hw_gpu_inter_gap_ms >= 1.25f &&
            (h.frame_ms - max_unit_ms) >= std::max(1.25f, h.frame_ms * 0.14f) &&
            (h.gpu_present_ms >= 1.00f || h.gnm_wait_ms >= 1.50f);
        if (ext_present_throttled) {
            h.bottleneck_kind = 6;
            if (h.hw_gpu_busy_ms >= stage_b_work_ms && h.hw_gpu_busy_ms >= game_cpu_bound_ms &&
                h.hw_gpu_busy_ms >= stage_a_work_ms) {
                h.bottleneck_ms = h.hw_gpu_busy_ms;
                h.avg_bottleneck_ms = h.avg_hw_gpu_busy_ms;
                h.bottleneck_en = "VSync Cap (Max: GPU)";
            } else if (game_cpu_bound_ms >= stage_b_work_ms &&
                       game_cpu_bound_ms >= stage_a_work_ms) {
                h.bottleneck_ms = game_cpu_bound_ms;
                h.avg_bottleneck_ms = h.avg_game_cpu_work_ms;
                h.bottleneck_en = "VSync Cap (Max: Game CPU)";
            } else if (stage_b_work_ms >= stage_a_work_ms) {
                h.bottleneck_ms = stage_b_work_ms;
                h.avg_bottleneck_ms = h.avg_b_total_ms;
                h.bottleneck_en = "VSync Cap (Max: Stage B)";
            } else {
                h.bottleneck_ms = stage_a_work_ms;
                h.avg_bottleneck_ms = avg_stage_a_work_ms;
                h.bottleneck_en = "VSync Cap (Max: Stage A)";
            }
        } else if (h.gnm_wait_ms >= 1.50f && stage_a_work_ms < h.frame_ms * 0.78f &&
                   h.b_busy_pct < 78.0f && h.gpu_present_ms < 0.50f) {
            h.bottleneck_kind = 4;
            h.bottleneck_ms = h.gnm_wait_ms;
            h.avg_bottleneck_ms = h.avg_gnm_wait_ms;
            h.bottleneck_en = "CPU<->GPU Frame Sync (Guest GnmWait)";
        } else if (h.hw_gpu_busy_ms >= game_cpu_bound_ms && h.hw_gpu_busy_ms >= stage_b_work_ms &&
                   h.hw_gpu_busy_ms >= stage_a_work_ms) {
            h.bottleneck_kind = 0;
            h.bottleneck_ms = h.hw_gpu_busy_ms;
            h.avg_bottleneck_ms = h.avg_hw_gpu_busy_ms;
            h.bottleneck_en = "GPU Bound (HW Render Passes)";
        } else if ((h.b_busy_pct >= 90.0f || stage_b_work_ms >= serial_a_chain_ms ||
                    (stage_b_work_ms >= stage_a_work_ms && stage_b_work_ms >= game_cpu_bound_ms)) &&
                   stage_b_work_ms >= gpu_sync_ms) {
            h.bottleneck_kind = 3;
            h.bottleneck_ms = stage_b_work_ms;
            h.avg_bottleneck_ms = h.avg_b_total_ms;
            h.bottleneck_en = "CPU Stage B (Vulkan Cmd Record)";
        } else if (game_cpu_bound_ms >= stage_a_work_ms && game_cpu_bound_ms >= gpu_sync_ms) {
            h.bottleneck_kind = 1;
            h.bottleneck_ms = game_cpu_bound_ms;
            h.avg_bottleneck_ms = std::max(0.0f, h.avg_game_cpu_work_ms - h.avg_a_drain_ms);
            h.bottleneck_en = "Game Engine CPU (Havok / AI / Logic)";
        } else if (stage_a_work_ms >= gpu_sync_ms) {
            h.bottleneck_kind = 2;
            h.bottleneck_ms = stage_a_work_ms;
            h.avg_bottleneck_ms = avg_stage_a_work_ms;
            h.bottleneck_en = "CPU Stage A (DirectVk RHI + FastPSO)";
        } else {
            h.bottleneck_kind = 0;
            h.bottleneck_ms = gpu_sync_ms;
            h.avg_bottleneck_ms = h.avg_gpu_wait_ms;
            h.bottleneck_en = "GPU Execution (Present / Sync)";
        }
        h.bottleneck_ru = h.bottleneck_en;
    }

    last_time = now;
    last_tsc = tsc;
    last_frames = cur_frames;
    last_draws = cur_draws;
    last_dispatches = cur_dispatches;
    last_submits = cur_submits;
    last_idle_ns = cur_idle_ns;
    last_gnm_wait_ns = cur_gnm_wait_ns;
    if (d_main_cpu_frames > 0) {
        last_main_cpu_ns = cur_main_cpu_ns;
        last_main_cpu_frames = cur_main_cpu_frames;
        last_main_sync_wait_ns = cur_main_sync_wait_ns;
    }
    if (d_pacer_frames > 0) {
        last_pacer_sleep_ns = cur_pacer_sleep_ns;
        last_pacer_frames = cur_pacer_frames;
        last_ll_sleep_ns = cur_ll_sleep_ns;
    } else if (d_main_cpu_frames > 0) {
        last_ll_sleep_ns = cur_ll_sleep_ns;
    }
    last_present_ns = cur_present_ns;
    last_sync_rec_ns = cur_sync_rec_ns;
    last_host_copy_ns = cur_host_copy_ns;
    last_pipe_drains = cur_pipe_drains;
    last_pipe_drain_cyc = cur_pipe_drain_cyc;
    last_pipe_busy_cyc = cur_pipe_busy_cyc;
    last_pipe_pkts = cur_pipe_pkts;
    last_pipe_tasks = cur_pipe_tasks;
    last_res_pkts = cur_res_pkts;
    last_res_busy_cyc = cur_res_busy_cyc;
    last_res_wakes = cur_res_wakes;
    last_b_wait_res_cyc = cur_b_wait_res_cyc;
    last_ring_bufs = cur_ring_bufs;
    last_ring_copies = cur_ring_copies;
    last_ring_bytes = cur_ring_bytes;
    last_fpso_hits = cur_fpso_hits;
    last_fpso_full = cur_fpso_full;
    last_faults = cur_faults;
    last_eop = cur_eop;
    last_native_hits = cur_native_hits;
    last_native_misses = cur_native_misses;
    last_native_tex_hits = cur_native_tex_hits;
    last_native_tex_misses = cur_native_tex_misses;
    last_native_stream_draws = cur_native_stream_draws;
    last_legacy_stream_draws = cur_legacy_stream_draws;
    last_desc_saved = cur_desc_saved;
    last_desc_total = cur_desc_total;
    if (d_hw_frames > 0) {
        last_hw_busy_ns = cur_hw_busy_ns;
        last_hw_gap_ns = cur_hw_gap_ns;
        last_hw_inter_gap_ns = cur_hw_inter_gap_ns;
        last_hw_frames = cur_hw_frames;
        last_hw_cat_ns = cur_hw_cat_ns;
        last_hw_subcat_ns = cur_hw_subcat_ns;
    }

    if (std::chrono::duration<double>(now - last_file_dump).count() >= 1.0) {
        last_file_dump = now;
        BbSysInfo::LogSettingsIfChanged();
        const auto& s = BbSettings::Get();
        const auto out = BbSettings::CurrentOutput();
        const auto shd = Vulkan::DirectShaders::ReadTelemetry();
        const std::string up_label = BbSysInfo::FormatActiveUpscalerLabel();
        const int cap_limit = BbFrameRate::EffectiveLimit();
        char sys_hw_line[192]{};
        if (h.has_sys_ram || h.sys_cpu_pct >= 0 || h.cpu_clock_mhz > 0 || h.cpu_temp_c > 0) {
            int pos = std::snprintf(sys_hw_line, sizeof(sys_hw_line), "SYS HW:");
            if (h.has_sys_ram) {
                pos += std::snprintf(sys_hw_line + pos, sizeof(sys_hw_line) - std::size_t(pos),
                                     " RAM Proc %.2f GB (Sys %.1f/%.1f GB)",
                                     h.ram_proc_gb, h.ram_sys_used_gb, h.ram_sys_total_gb);
            }
            if (h.proc_cpu_pct >= 0 && h.sys_cpu_pct >= 0) {
                pos += std::snprintf(sys_hw_line + pos, sizeof(sys_hw_line) - std::size_t(pos),
                                     " | CPU Proc %d%% (Sys %d%%)", h.proc_cpu_pct, h.sys_cpu_pct);
            } else if (h.sys_cpu_pct >= 0) {
                pos += std::snprintf(sys_hw_line + pos, sizeof(sys_hw_line) - std::size_t(pos),
                                     " | SysCPU %d%%", h.sys_cpu_pct);
            }
            if (h.cpu_clock_mhz > 0) {
                pos += std::snprintf(sys_hw_line + pos, sizeof(sys_hw_line) - std::size_t(pos),
                                     " | %d MHz", h.cpu_clock_mhz);
            }
            if (h.cpu_temp_c > 0) {
                pos += std::snprintf(sys_hw_line + pos, sizeof(sys_hw_line) - std::size_t(pos),
                                     " | %d C", h.cpu_temp_c);
            }
            if (pos > 0 && std::size_t(pos) + 1 < sizeof(sys_hw_line)) {
                sys_hw_line[pos++] = '\n';
                sys_hw_line[pos] = '\0';
            }
        }
        char ll_hud_str[48]{};
        {
            const int ll_b = s.low_latency_backend.load(std::memory_order_relaxed);
            const int ll_m = Vulkan::LowLatency::EffectiveMode(
                ll_b, s.low_latency.load(std::memory_order_relaxed));
            const std::uint32_t pc_us =
                BbStats::reflex_pc_latency_us.load(std::memory_order_relaxed);
            if (ll_b == BbSettings::LowLatencyBackendNvReflex) {
                const char* m_str = ll_m == BbSettings::LowLatencyBoost ? "On+Boost"
                                    : (ll_m == BbSettings::LowLatencyOn ? "On" : "Off");
                if (ll_m != BbSettings::LowLatencyOff && pc_us > 0) {
                    std::snprintf(ll_hud_str, sizeof(ll_hud_str), " | Reflex: %s (%.1f ms PC)",
                                  m_str, double(pc_us) / 1000.0);
                } else {
                    std::snprintf(ll_hud_str, sizeof(ll_hud_str), " | Reflex: %s", m_str);
                }
            } else if (ll_b == BbSettings::LowLatencyBackendAmdAntiLag) {
                std::snprintf(ll_hud_str, sizeof(ll_hud_str), " | Anti-Lag 2: %s",
                              ll_m != BbSettings::LowLatencyOff ? "On" : "Off");
            }
        }
        char fg_hud_str[64]{};
        if (h.fg_active) {
            std::snprintf(fg_hud_str, sizeof(fg_hud_str),
                          " | FG: %s %dx (%.1f base, hudless %.0f%%)",
                          h.fg_backend == 2 ? "DLSS" : "FSR3", std::max(2, h.fg_mult),
                          h.base_fps, h.fg_hudless_pct);
        } else if (const int fg_eff = BbSettings::EffectiveFrameGen();
                   fg_eff != BbSettings::FrameGenOff) {
            std::snprintf(fg_hud_str, sizeof(fg_hud_str), " | FG: %s (paused)",
                          BbSettings::IsDlssFrameGen(fg_eff) ? "DLSS" : "FSR3");
        }
        const bool ns_on = bb_native_stream::Enabled();
        static std::uint64_t last_ac_submits = 0;
        static std::uint64_t last_ac_busy_ns = 0;
        static std::uint64_t last_ac_frames = cur_frames;
        const std::uint64_t cur_ac_submits =
            BbStats::async_compute_submits.load(std::memory_order_relaxed);
        const std::uint64_t cur_ac_busy_ns =
            BbStats::async_compute_busy_ns.load(std::memory_order_relaxed);
        const std::uint64_t d_ac_sub =
            cur_ac_submits >= last_ac_submits ? (cur_ac_submits - last_ac_submits) : 0ull;
        const std::uint64_t d_ac_ns =
            cur_ac_busy_ns >= last_ac_busy_ns ? (cur_ac_busy_ns - last_ac_busy_ns) : 0ull;
        const std::uint64_t d_ac_frames =
            cur_frames >= last_ac_frames ? (cur_frames - last_ac_frames) : 0ull;
        last_ac_submits = cur_ac_submits;
        last_ac_busy_ns = cur_ac_busy_ns;
        last_ac_frames = cur_frames;
        const double ac_frames = std::max(1.0, double(d_ac_frames));
        const double ac_busy_ms = (double(d_ac_ns) * 1e-6) / ac_frames;
        const double ac_sub_pf = double(d_ac_sub) / ac_frames;
        char hud_buf[4096];
        std::snprintf(
            hud_buf, sizeof(hud_buf),
            "FPS: %.1f (%.2f ms/f) | Avg15s: %.1f FPS (%.2f ms/f, Jit %.2f ms) | Scene: %dx%d -> %dx%d | Cap %d | Up: %s (%s)%s%s%s\n"
            "GPU HW: %.1f W | %d MHz | %d C | DrvBusy %d%% | VRAM Proc %.2f GB (Sys %.2f/%.2f GB)\n"
            "%s"
            "Counts/f: Draws %.0f (Avg %.0f) | Disp %.0f (Avg %.0f) | Subm %.1f (Avg %.1f) | PipeDrains %.1f | Faults/s %.1f | NativeVkBuf %.1f%% | NativeVkTex %.1f%% | NativeStream %.1f%% | DescSaved %.1f%% | DontCare %llu/%llu\n"
            "DirectShaders: reg %llu | manifest %llu/%u | stageA_hits %llu | worker_hits %llu\n"
            "CPU 1. Game Engine: Work %.2f ms (Avg %.2f) | ThreadSync %.2f ms (Avg %.2f) | FpsCapSleep %.2f ms (Avg %.2f) | LLSleep %.2f ms (Avg %.2f) | GnmWait %.2f ms (Avg %.2f)\n"
            "%s: Total %.2f ms (Avg %.2f) -> [%s %.2f | %s %.2f | %s %.2f | %s %.2f | %s %.2f]\n"
            "%s: Total %.2f ms (Avg %.2f) -> [3a.Buffers %.2f | 3b.Tex+Desc %.2f | 3c.Pass+Draw+Disp %.2f | 3d.Tasks %.2f | %s %.2f]\n"
            "PipeXRay/f: Pkts %.0f (Tasks %.0f, Resolve %.0f / %.2f ms, ResWakes %.0f, B_WaitRes %.2f ms) | FastPSO %.1f%% (full %.0f/f, Sig %.2f Flat %.2f Match %.2f) | A_Cull[Tot %.2f Micro %.2f Vsm %.2f Light %.2f Vel %.2f Vfx %.2f] | B_Sub[Unpack %.2f DrawMisc %.2f (OccSort %.2f DrawEmit %.2f) BindBuf %.2f VtxIdx %.2f BindTex %.2f PipeBind %.2f PrepSt %.2f BeginRP %.2f EmitVtx %.2f DynSt %.2f Kick %.2f Mot %.2f]\n"
            "GPU Render Passes: TotalBusy %.2f ms (Avg %.2f) | MidBubble %.2f ms (Avg %.2f) | InterWait %.2f ms (Avg %.2f) | PresentSync %.2f ms (Avg %.2f) | AsyncComp %.2f ms (Sub %.1f/f, VSM %llu, Bloom %llu)\n"
            "  1.Shadow %.2f ms (1a.CSM/Spot %.2f | 1b.VSM/PCF %.2f) | 2.GBuf %.2f ms (2a.World/Chr %.2f | 2b.Foliage %.2f)\n"
            "  3.SSAO %.2f ms (3a.RawGen %.2f | 3b.Blur/Up %.3f) | 4.DefPBR %.2f ms (4a.Sun/IBL/Local %.2f | 4b.Sky/Fog/Shafts %.2f | 4c.SSGI %.2f)\n"
            "  5.SSR %.2f ms (5a.Raymarch %.2f | 5b.HiZ/Mips %.2f) | 6.FwdAlpha %.2f ms (6a.Hair/Blood/Water %.2f | 6b.Particles/VFX %.2f)\n"
            "  7.CompCopy %.2f ms (7a.ParticleCS %.2f | 7b.Copies/HLE %.2f) | %s %.2f ms (8a.DoF %.2f | 8b.MotBlur %.2f | 8c.Bloom/Glow %.2f | 8d.Tonemap/LUT %.2f)\n"
            "  9.AA/Upscale %.2f ms (9a.Upscaler %.2f) | 10.UI/Present %.2f ms (10a.ScaleformHUD %.2f | 10b.RCAS+Overlay+Flip %.2f)\n"
            "BOTTLENECK: %s (Now %.2f ms / Avg %.2f ms)\n",
            h.fps, h.frame_ms, h.avg_fps, h.avg_frame_ms, h.avg_jitter_ms,
            s.active_render_width.load(), s.active_render_height.load(),
            out.width, out.height, cap_limit,
            up_label.c_str(),
            BbSettings::PresetName(BbSettings::RenderPreset()),
            fg_hud_str,
            ll_hud_str,
            BbSettings::ResolutionNeedsRestart() ? " [NEEDS RESTART]" : "",
            h.gpu_power_w, h.gpu_clock_mhz, h.gpu_temp_c, h.gpu_drv_util_pct,
            h.vram_proc_gb > 0.01f ? h.vram_proc_gb : h.vram_used_gb, h.vram_used_gb, h.vram_total_gb,
            sys_hw_line,
            h.draws_pf, h.avg_draws_pf, h.dispatches_pf, h.avg_dispatches_pf,
            h.submits_pf, h.avg_submits_pf, h.drains_pf,
            h.faults_ps, h.native_buf_pct, h.native_tex_pct, h.native_stream_pct,
            h.desc_saved_pct,
            static_cast<unsigned long long>(BbStats::dont_care_passes.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(BbStats::total_render_passes.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(shd.registered_binaries),
            static_cast<unsigned long long>(shd.manifest_binaries_bound),
            shd.manifest_total,
            static_cast<unsigned long long>(shd.stage_a_direct_hits),
            static_cast<unsigned long long>(shd.worker_direct_hits),
            h.game_cpu_work_ms, h.avg_game_cpu_work_ms, h.main_sync_wait_ms, h.avg_main_sync_wait_ms,
            h.fps_cap_sleep_ms, h.avg_fps_cap_sleep_ms, h.ll_sleep_ms, h.avg_ll_sleep_ms,
            h.gnm_wait_ms, h.avg_gnm_wait_ms,
            h.a_pipelined_breakdown
                ? (ns_on ? "CPU 2. Native Stream (Cull & Pack)" : "CPU 2. Stage A (DirectVk RHI)")
                : (ns_on ? "CPU 2. Native Vulkan (Unified)" : "CPU 2. DirectVk RHI (Unified)"),
            h.a_total_ms, h.avg_a_total_ms,
            h.a_pipelined_breakdown ? (ns_on ? "2a.CmdStream" : "2a.PM4+Regs") : "2a.Cmd+Cull+PSO",
            h.a_decode_pso_ms,
            h.a_pipelined_breakdown ? (ns_on ? "2b.DirectPso" : "2b.FastPSO") : "2b.Buf+Vtx+Ring",
            h.a_buf_ring_ms,
            h.a_pipelined_breakdown ? (ns_on ? "2c.StreamPack" : "2c.PostDraw") : "2c.Tex+PushDesc",
            h.a_tex_desc_ms,
            h.a_pipelined_breakdown ? "2d.Ring" : "2d.Pass+State+Draw", h.a_state_draw_ms,
            h.a_pipelined_breakdown ? (ns_on ? "2e.Cull+Sync" : "2e.Misc+Sync") : "2e.Submit+Sync",
            h.a_submit_sync_ms,
            ns_on ? "CPU 3. Vulkan Record (Native)" : "CPU 3. Stage B (Vulkan Record)",
            h.b_total_ms, h.avg_b_total_ms, h.b_buffers_ms,
            h.b_tex_desc_ms, h.b_state_pass_ms,
            h.b_tasks_ms, ns_on ? "3e.UI+Bridge" : "3e.Packet+Regs", h.b_packet_misc_ms,
            h.pipe_pkts_pf, h.pipe_tasks_pf, h.resolve_pkts_pf, h.resolve_busy_ms,
            h.resolve_wakes_pf, h.stage_b_wait_res_ms,
            h.fast_pso_hit_pct, h.fast_pso_full_pf,
            h.a_fpso_sig_ms, h.a_fpso_flat_ms, h.a_fpso_match_ms,
            h.a_cull_batch_ms, h.a_cull_micro_ms, h.a_cull_vsm_ms, h.a_cull_light_ms,
            h.a_cull_vel_ms, h.a_cull_vfx_ms,
            h.b_unpack_ms, h.b_draw_misc_ms, h.b_occ_sort_ms, h.b_draw_emit_ms,
            h.b_bind_buf_ms, h.b_vtx_idx_ms, h.b_bind_tex_ms, h.b_pipe_bind_ms,
            h.b_prep_state_ms, h.b_begin_rp_ms, h.b_emit_vtx_ms, h.b_dyn_state_ms, h.b_kick_ms,
            h.b_motion_hle_ms,
            h.hw_gpu_busy_ms, h.avg_hw_gpu_busy_ms, h.hw_gpu_gap_ms, h.avg_hw_gpu_gap_ms,
            h.hw_gpu_inter_gap_ms, h.avg_hw_gpu_inter_gap_ms,
            gpu_wait_now_ms, h.avg_gpu_wait_ms,
            ac_busy_ms, ac_sub_pf,
            static_cast<unsigned long long>(BbStats::async_compute_vsm_waves.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(BbStats::async_compute_bloom_waves.load(std::memory_order_relaxed)),
            h.hw_gpu_cat_ms[0], h.hw_gpu_subcat_ms[BbStats::GpuSub_Shadow_CascadeAtlas], h.hw_gpu_subcat_ms[BbStats::GpuSub_Shadow_VsmAndPcf],
            h.hw_gpu_cat_ms[1], h.hw_gpu_subcat_ms[BbStats::GpuSub_GBuf_WorldAndChr], h.hw_gpu_subcat_ms[BbStats::GpuSub_GBuf_FoliageAndCloth],
            h.hw_gpu_cat_ms[2], h.hw_gpu_subcat_ms[BbStats::GpuSub_Ssao_GenReproj], h.hw_gpu_subcat_ms[BbStats::GpuSub_Ssao_BilateralBlur],
            h.hw_gpu_cat_ms[3], h.hw_gpu_subcat_ms[BbStats::GpuSub_Def_DirectLocalPbr], h.hw_gpu_subcat_ms[BbStats::GpuSub_Def_SkyFogShafts], h.hw_gpu_subcat_ms[BbStats::GpuSub_Def_Ssgi],
            h.hw_gpu_cat_ms[4], h.hw_gpu_subcat_ms[BbStats::GpuSub_Ssr_Raymarch], h.hw_gpu_subcat_ms[BbStats::GpuSub_Ssr_HiZAndMips],
            h.hw_gpu_cat_ms[5], h.hw_gpu_subcat_ms[BbStats::GpuSub_Fwd_HairClothAlpha], h.hw_gpu_subcat_ms[BbStats::GpuSub_Fwd_SoftParticles],
            h.hw_gpu_cat_ms[6], h.hw_gpu_subcat_ms[BbStats::GpuSub_Comp_ParticlesCs], h.hw_gpu_subcat_ms[BbStats::GpuSub_Comp_CopiesAndHle],
            BbSettings::NativePostFxActive() ? "8.NativePostFX" : "8.Yebis2",
            h.hw_gpu_cat_ms[7], h.hw_gpu_subcat_ms[BbStats::GpuSub_Post_DoF], h.hw_gpu_subcat_ms[BbStats::GpuSub_Post_MotionBlur],
            h.hw_gpu_subcat_ms[BbStats::GpuSub_Post_BloomGlare], h.hw_gpu_subcat_ms[BbStats::GpuSub_Post_TonemapLut],
            h.hw_gpu_cat_ms[8], h.hw_gpu_subcat_ms[BbStats::GpuSub_Aa_Upscaler],
            h.hw_gpu_cat_ms[9], h.hw_gpu_subcat_ms[BbStats::GpuSub_Ui_ScaleformHud], h.hw_gpu_subcat_ms[BbStats::GpuSub_Ui_RcasPresent],
            h.bottleneck_en, h.bottleneck_ms, h.avg_bottleneck_ms);
        static const bool explicit_hud_file = [] {
            const char* e = std::getenv("BB_HUD_FILE");
            return e && e[0] != '\0' && e[0] != '0';
        }();
        const bool write_hud_file =
            explicit_hud_file || BbStats::enabled ||
            (s.show_fps.load(std::memory_order_relaxed) &&
             s.show_additional_debug.load(std::memory_order_relaxed));
        if (write_hud_file) {
            AsyncTelemetryWorker::Get().EnqueueHudFileWrite(std::string(hud_buf));
        }
        static Clock::time_point last_log_print = now;
        static std::uint64_t last_log_frames = cur_frames;
#ifndef _WIN32
        static const bool frame_stats_on = [] {
            const char* e = std::getenv("BB_FRAME_STATS");
            return e && e[0] != '\0' && e[0] != '0';
        }();
        static bool log_cpu_seeded = false;
        if (!log_cpu_seeded && h.draws_pf >= 10.0f) {
            log_cpu_seeded = true;
            last_log_print = now;
            last_log_frames = cur_frames;
            if (!frame_stats_on) {
                AsyncTelemetryWorker::Get().EnqueueThreadCpuAndFlush(true, 0, 0.0, false);
            }
        }
#endif
        static bool log_pacing_seeded = false;
        static std::uint64_t prev_pres_pace_ns = 0;
        static std::uint64_t prev_swap_acq_ns = 0;
        static std::uint64_t prev_swap_pres_ns = 0;
        static std::uint64_t prev_ll_sleep_ns = 0;
        static std::uint64_t prev_mouse_ev = 0;
        static std::uint64_t prev_mouse_polls = 0;
        static std::uint64_t prev_mouse_zero = 0;
        static std::uint64_t prev_mouse_wake = 0;
        if (!log_pacing_seeded && h.draws_pf >= 10.0f) {
            log_pacing_seeded = true;
            last_log_print = now;
            last_log_frames = cur_frames;
            log_frame_ms_cnt = 0;
            log_max_frame_ms = 0.0f;
            prev_pres_pace_ns = BbStats::present_pace_sleep_ns.load(std::memory_order_relaxed);
            prev_swap_acq_ns = BbStats::swapchain_acquire_wait_ns.load(std::memory_order_relaxed);
            prev_swap_pres_ns = BbStats::swapchain_present_wait_ns.load(std::memory_order_relaxed);
            prev_ll_sleep_ns = BbStats::low_latency_sleep_ns.load(std::memory_order_relaxed);
            prev_mouse_ev = BbStats::mouse_raw_events.load(std::memory_order_relaxed);
            prev_mouse_polls = BbStats::mouse_active_polls.load(std::memory_order_relaxed);
            prev_mouse_zero = BbStats::mouse_zero_polls_moving.load(std::memory_order_relaxed);
            prev_mouse_wake = BbStats::mouse_window_wakeups.load(std::memory_order_relaxed);
            BbStats::sim_dt_min_us.store(0xFFFFFFFFu, std::memory_order_relaxed);
            BbStats::sim_dt_max_us.store(0u, std::memory_order_relaxed);
            BbStats::mouse_ev_per_poll_min.store(0xFFFFFFFFu, std::memory_order_relaxed);
            BbStats::mouse_ev_per_poll_max.store(0u, std::memory_order_relaxed);
        }
        static const double hud_log_interval_sec = [] {
            if (const char* e = std::getenv("BB_HUD_LOG_SEC"); e && e[0] != '\0') {
                const double v = std::atof(e);
                if (v >= 2.0 && v <= 300.0) {
                    return v;
                }
            }
            return 15.0;
        }();
        static bool first_hud_logged = false;
        const double log_dt = std::chrono::duration<double>(now - last_log_print).count();
        const int eff_cap_hitch = BbFrameRate::EffectiveLimit();
        const float cap_ms_hitch =
            eff_cap_hitch > 0 ? (1000.0f / static_cast<float>(eff_cap_hitch)) : 0.0f;
        const float hitch_thresh_ms = std::max(50.0f, cap_ms_hitch * 1.5f);
        const bool hitch_trigger = (log_max_frame_ms >= hitch_thresh_ms && log_dt >= 5.0);
        const double target_dt = first_hud_logged ? hud_log_interval_sec : std::min(5.0, hud_log_interval_sec);
        const bool auto_hud_log = s.dbg_auto_hud_log_15s.load(std::memory_order_relaxed);
        if (!auto_hud_log) {
            // Keep timers/peak reset while muted so re-enabling starts a clean 15s window.
            last_log_print = now;
            last_log_frames = cur_frames;
            log_max_frame_ms = 0.0f;
            log_frame_ms_cnt = 0;
        } else if ((log_dt >= target_dt || hitch_trigger) && h.draws_pf >= 10.0f) {
            const float peak_hitch = log_max_frame_ms;
            log_max_frame_ms = 0.0f;
            first_hud_logged = true;
            const std::uint32_t log_df32 =
                static_cast<std::uint32_t>(cur_frames) - static_cast<std::uint32_t>(last_log_frames);
            const std::uint64_t log_df = log_df32 > 0 ? static_cast<std::uint64_t>(log_df32) : 1ULL;
            last_log_print = now;
            last_log_frames = cur_frames;
            std::string log_out;
            log_out.reserve(4096);
            const std::string loc_label = BbGuestHooks::CurrentLocationLabel();
            const std::string loc_pose = BbGuestHooks::CurrentLocationTelemetrySuffix();
            if (hitch_trigger) {
                AppendLogFmt(log_out, "\n[HUD Telemetry] [HITCH %.1fms] [Loc: %s%s]\n%s",
                             peak_hitch, loc_label.c_str(), loc_pose.c_str(), hud_buf);
            } else {
                AppendLogFmt(log_out, "\n[HUD Telemetry] [Loc: %s%s]\n%s",
                             loc_label.c_str(), loc_pose.c_str(), hud_buf);
            }
            if (BbSections::main_xray.installed.load(std::memory_order_relaxed)) {
                static std::array<std::uint64_t, BbSections::MainXRay::MaxGroups> prev_t0{};
                static std::array<std::uint64_t, BbSections::MainXRay::MaxGroups> prev_wk{};
                static bool mx_seeded = false;
                struct MxRow {
                    std::size_t idx;
                    double ms;
                };
                auto print_band = [&](const char* label,
                                      const std::array<std::atomic<std::uint64_t>,
                                                       BbSections::MainXRay::MaxGroups>& src,
                                      std::array<std::uint64_t, BbSections::MainXRay::MaxGroups>& prev,
                                      std::size_t max_show) {
                    std::array<MxRow, BbSections::MainXRay::MaxGroups> rows{};
                    std::size_t n = 0;
                    double tot_ms = 0.0;
                    const std::size_t cnt = std::min<std::size_t>(
                        BbSections::main_xray.group_count.load(std::memory_order_acquire),
                        BbSections::MainXRay::MaxGroups);
                    for (std::size_t g = 0; g < cnt; ++g) {
                        const std::uint64_t cur_c = src[g].load(std::memory_order_relaxed);
                        const std::uint64_t d_c =
                            (mx_seeded && cur_c >= prev[g]) ? (cur_c - prev[g]) : 0ULL;
                        prev[g] = cur_c;
                        if (d_c > 0 && cyc_per_ms > 0.0) {
                            const double ms = (double(d_c) / cyc_per_ms) / double(log_df);
                            tot_ms += ms;
                            if (ms >= 0.015) {
                                rows[n++] = {g, ms};
                            }
                        }
                    }
                    if (mx_seeded && n > 0) {
                        std::sort(rows.begin(), rows.begin() + n,
                                  [](const MxRow& a, const MxRow& b) { return a.ms > b.ms; });
                        AppendLogFmt(log_out, "%s (%.2f ms tracked):", label, tot_ms);
                        const std::size_t show = std::min<std::size_t>(n, max_show);
                        for (std::size_t k = 0; k < show; ++k) {
                            const auto idx = rows[k].idx;
                            const char* nm =
                                BbSections::main_xray.name_ready[idx].load(std::memory_order_acquire)
                                    ? BbSections::main_xray.names[idx]
                                    : "?";
                            AppendLogFmt(log_out, "%s %s %.2f", k ? " |" : "", nm, rows[k].ms);
                        }
                        log_out += '\n';
                    }
                };
                print_band("MainXRay/f [T0]", BbSections::main_xray.cycles_t0, prev_t0, 10);
                if (BbSections::main_xray.deep_enabled.load(std::memory_order_relaxed)) {
                    print_band("WorkXRay/f [T1+]", BbSections::main_xray.cycles_wk, prev_wk, 8);
                    {
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxTasks> prev_tc{};
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxTasks> prev_tn{};
                    struct TfRow {
                        std::size_t idx;
                        double ms;
                        double calls;
                    };
                    std::array<TfRow, BbSections::MainXRay::MaxTasks> trows{};
                    std::size_t tn = 0;
                    const std::size_t tcnt = std::min<std::size_t>(
                        BbSections::main_xray.task_count.load(std::memory_order_acquire),
                        BbSections::MainXRay::MaxTasks);
                    for (std::size_t t = 0; t < tcnt; ++t) {
                        const std::uint64_t cc =
                            BbSections::main_xray.task_cycles[t].load(std::memory_order_relaxed);
                        const std::uint64_t cn =
                            BbSections::main_xray.task_calls[t].load(std::memory_order_relaxed);
                        const std::uint64_t dc =
                            (mx_seeded && cc >= prev_tc[t]) ? (cc - prev_tc[t]) : 0ULL;
                        const std::uint64_t dn =
                            (mx_seeded && cn >= prev_tn[t]) ? (cn - prev_tn[t]) : 0ULL;
                        prev_tc[t] = cc;
                        prev_tn[t] = cn;
                        if (dc > 0 && cyc_per_ms > 0.0) {
                            const double ms = (double(dc) / cyc_per_ms) / double(log_df);
                            if (ms >= 0.005) {
                                trows[tn++] = {t, ms, double(dn) / double(log_df)};
                            }
                        }
                    }
                    if (mx_seeded && tn > 0) {
                        std::sort(trows.begin(), trows.begin() + tn,
                                  [](const TfRow& a, const TfRow& b) { return a.ms > b.ms; });
                        log_out += "TaskFnXRay/f:";
                        const std::size_t show = std::min<std::size_t>(tn, 24);
                        for (std::size_t k = 0; k < show; ++k) {
                            const auto ti = trows[k].idx;
                            const auto gs = BbSections::main_xray.task_group_slot[ti];
                            const char* gnm =
                                (gs >= 0 &&
                                 static_cast<std::size_t>(gs) < BbSections::MainXRay::MaxGroups &&
                                 BbSections::main_xray.name_ready[static_cast<std::size_t>(gs)].load(
                                     std::memory_order_acquire))
                                    ? BbSections::main_xray.names[static_cast<std::size_t>(gs)]
                                    : "?";
                            AppendLogFmt(log_out, "%s %s@0x%llx %.3f (%.0f/f)", k ? " |" : "", gnm,
                                         static_cast<unsigned long long>(
                                             BbSections::main_xray.task_fn_off[ti]),
                                         trows[k].ms, trows[k].calls);
                        }
                        log_out += '\n';
                    }
                    // Per-TaskGroup ThreadSync (wall - cpu sleep) attribution on T0 (BB_MAIN_XRAY=1 only).
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxGroups> prev_sync_ns{};
                    struct SwRow {
                        std::size_t idx;
                        double ms;
                    };
                    std::array<SwRow, BbSections::MainXRay::MaxGroups> swrows{};
                    std::size_t swn = 0;
                    double sw_tot = 0.0;
                    const std::size_t gcnt = std::min<std::size_t>(
                        BbSections::main_xray.group_count.load(std::memory_order_acquire),
                        BbSections::MainXRay::MaxGroups);
                    for (std::size_t g = 0; g < gcnt; ++g) {
                        const std::uint64_t c =
                            BbSections::main_xray.sync_wait_ns_t0[g].load(std::memory_order_relaxed);
                        const std::uint64_t d =
                            (mx_seeded && c >= prev_sync_ns[g]) ? (c - prev_sync_ns[g]) : 0ULL;
                        prev_sync_ns[g] = c;
                        if (d > 0) {
                            const double ms = (double(d) * 1e-6) / double(log_df);
                            sw_tot += ms;
                            if (ms >= 0.002) {
                                swrows[swn++] = {g, ms};
                            }
                        }
                    }
                    if (mx_seeded && (sw_tot >= 0.002 || h.main_sync_wait_ms >= 0.005f)) {
                        std::sort(swrows.begin(), swrows.begin() + swn,
                                  [](const SwRow& a, const SwRow& b) { return a.ms > b.ms; });
                        const double outside_ms =
                            std::max(0.0, double(h.main_sync_wait_ms) - sw_tot);
                        AppendLogFmt(log_out,
                                     "SyncWaitXRay/f [T0] (in_groups=%.3f ms, outside=%.3f ms, total=%.3f ms):",
                                     sw_tot, outside_ms, double(h.main_sync_wait_ms));
                        const std::size_t show_sw = std::min<std::size_t>(swn, 12);
                        for (std::size_t k = 0; k < show_sw; ++k) {
                            const auto gi = swrows[k].idx;
                            const char* gnm =
                                BbSections::main_xray.name_ready[gi].load(std::memory_order_acquire)
                                    ? BbSections::main_xray.names[gi]
                                    : "?";
                            AppendLogFmt(log_out, "%s %s %.3f", k ? " |" : "", gnm, swrows[k].ms);
                        }
                        log_out += '\n';
                    }
                }
                if (BbSections::main_xray.adhoc_sub_installed.load(std::memory_order_relaxed)) {
                    static std::array<std::uint64_t, BbSections::MainXRay::AdhocSubCount> prev_adhoc{};
                    std::array<double, BbSections::MainXRay::AdhocSubCount> ms{};
                    double tot = 0.0;
                    for (std::size_t i = 0; i < BbSections::MainXRay::AdhocSubCount; ++i) {
                        const std::uint64_t c =
                            BbSections::main_xray.adhoc_sub_cycles[i].load(std::memory_order_relaxed);
                        const std::uint64_t dc =
                            (mx_seeded && c >= prev_adhoc[i]) ? (c - prev_adhoc[i]) : 0ULL;
                        prev_adhoc[i] = c;
                        ms[i] = (cyc_per_ms > 0.0) ? ((double(dc) / cyc_per_ms) / double(log_df)) : 0.0;
                        tot += ms[i];
                    }
                    if (mx_seeded && tot > 0.005) {
                        AppendLogFmt(
                            log_out,
                            "SceneSubXRay/f (%.2f ms): GX_LightCull %.2f | Scene_1f5c1b0 %.2f | "
                            "Draw_1db6d70 %.2f | Queue_f5d780 %.2f | Init_Misc %.2f | MoveMapState #%d\n",
                            tot, ms[0], ms[1], ms[2], ms[3], ms[4],
                            BbSections::main_xray.movemap_last_state.load(std::memory_order_relaxed));
                    }
                }
                if (BbSections::main_xray.movemap_sub_installed.load(std::memory_order_relaxed)) {
                    static std::array<std::uint64_t, BbSections::MainXRay::MoveMapSubCount> prev_mmc{};
                    static std::array<std::uint64_t, BbSections::MainXRay::MoveMapSubCount> prev_mmn{};
                    struct MmRow {
                        std::size_t idx;
                        double ms;
                        double calls;
                    };
                    std::array<MmRow, BbSections::MainXRay::MoveMapSubCount> mrows{};
                    std::size_t mn = 0;
                    double mtot = 0.0;
                    for (std::size_t i = 0; i < BbSections::MainXRay::MoveMapSubCount; ++i) {
                        const std::uint64_t cc =
                            BbSections::main_xray.movemap_sub_cycles[i].load(std::memory_order_relaxed);
                        const std::uint64_t cn =
                            BbSections::main_xray.movemap_sub_calls[i].load(std::memory_order_relaxed);
                        const std::uint64_t dc =
                            (mx_seeded && cc >= prev_mmc[i]) ? (cc - prev_mmc[i]) : 0ULL;
                        const std::uint64_t dn =
                            (mx_seeded && cn >= prev_mmn[i]) ? (cn - prev_mmn[i]) : 0ULL;
                        prev_mmc[i] = cc;
                        prev_mmn[i] = cn;
                        if (dc > 0 && cyc_per_ms > 0.0) {
                            const double m = (double(dc) / cyc_per_ms) / double(log_df);
                            mtot += m;
                            if (m >= 0.005) {
                                mrows[mn++] = {i, m, double(dn) / double(log_df)};
                            }
                        }
                    }
                    if (mx_seeded && mn > 0) {
                        std::sort(mrows.begin(), mrows.begin() + mn,
                                  [](const MmRow& a, const MmRow& b) { return a.ms > b.ms; });
                        AppendLogFmt(log_out, "MoveMapSubXRay/f (%.2f ms tracked):", mtot);
                        const std::size_t show = std::min<std::size_t>(mn, 24);
                        for (std::size_t k = 0; k < show; ++k) {
                            const auto mi = mrows[k].idx;
                            AppendLogFmt(
                                log_out, "%s %s@0x%llx %.3f (%.0f/f)", k ? " |" : "",
                                BbSections::main_xray.movemap_sub_names[mi]
                                    ? BbSections::main_xray.movemap_sub_names[mi]
                                    : "?",
                                static_cast<unsigned long long>(
                                    BbSections::main_xray.movemap_sub_targets[mi]),
                                mrows[k].ms, mrows[k].calls);
                        }
                        log_out += '\n';
                    }
                }
                {
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxPassCallbacks> prev_pc{};
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxPassCallbacks> prev_pn{};
                    struct PRow {
                        std::size_t idx;
                        double ms;
                        double calls;
                    };
                    std::array<PRow, BbSections::MainXRay::MaxPassCallbacks> prows{};
                    std::size_t pn = 0;
                    double ptot = 0.0;
                    const std::size_t pcnt = std::min<std::size_t>(
                        BbSections::main_xray.pass_count.load(std::memory_order_acquire),
                        BbSections::MainXRay::MaxPassCallbacks);
                    for (std::size_t i = 0; i < pcnt; ++i) {
                        const std::uint64_t cc =
                            BbSections::main_xray.pass_cycles[i].load(std::memory_order_relaxed);
                        const std::uint64_t cn =
                            BbSections::main_xray.pass_calls[i].load(std::memory_order_relaxed);
                        const std::uint64_t dc =
                            (mx_seeded && cc >= prev_pc[i]) ? (cc - prev_pc[i]) : 0ULL;
                        const std::uint64_t dn =
                            (mx_seeded && cn >= prev_pn[i]) ? (cn - prev_pn[i]) : 0ULL;
                        prev_pc[i] = cc;
                        prev_pn[i] = cn;
                        if (dc > 0 && cyc_per_ms > 0.0) {
                            const double ms = (double(dc) / cyc_per_ms) / double(log_df);
                            ptot += ms;
                            if (ms >= 0.01) {
                                prows[pn++] = {i, ms, double(dn) / double(log_df)};
                            }
                        }
                    }
                    if (mx_seeded && pn > 0) {
                        std::sort(prows.begin(), prows.begin() + pn,
                                  [](const PRow& a, const PRow& b) { return a.ms > b.ms; });
                        static constexpr const char* kKindTag[5] = {"?", "prep", "exec", "sort", "subm"};
                        AppendLogFmt(log_out, "Pass2293060XRay/f (items=%u, %.2f ms):",
                                     BbSections::main_xray.pass_last_items.load(std::memory_order_relaxed),
                                     ptot);
                        const std::size_t show = std::min<std::size_t>(pn, 10);
                        for (std::size_t k = 0; k < show; ++k) {
                            const auto pi = prows[k].idx;
                            const auto kd = BbSections::main_xray.pass_kind[pi];
                            AppendLogFmt(log_out, "%s %s@0x%llx %.2f (%.0f/f)", k ? " |" : "",
                                         kKindTag[kd < 5u ? kd : 0u],
                                         static_cast<unsigned long long>(
                                             BbSections::main_xray.pass_fn_off[pi]),
                                         prows[k].ms, prows[k].calls);
                        }
                        log_out += '\n';
                    }
                }
                } // if (deep_enabled)
                {
                    static std::array<std::uint64_t, 10> prev_gp{};
                    std::array<std::uint64_t, 10> dgp{};
                    for (std::size_t i = 0; i < 10; ++i) {
                        const std::uint64_t cur =
                            BbSections::main_xray.gxpool_stats[i].load(std::memory_order_relaxed);
                        dgp[i] = (mx_seeded && cur >= prev_gp[i]) ? (cur - prev_gp[i]) : 0ULL;
                        prev_gp[i] = cur;
                    }
                    if (mx_seeded && dgp[4] > 0 && cyc_per_ms > 0.0) {
                        const auto to_ms = [&](std::uint64_t c) {
                            return (double(c) / cyc_per_ms) / double(log_df);
                        };
                        AppendLogFmt(
                            log_out,
                            "GxPoolXRay/f (workers=%u, flushes=%.1f/f, wakes=%.1f/f): "
                            "MainWork %.2f | MainSpin %.2f (294=%.2f oth=%.2f last=c0:%.1f/c1:%.1f) | "
                            "WakeSem %.2f | WaitIdle %.2f\n",
                            BbSections::main_xray.gxpool_workers.load(std::memory_order_relaxed),
                            double(dgp[4]) / double(log_df), double(dgp[5]) / double(log_df),
                            to_ms(dgp[0]), to_ms(dgp[1]), to_ms(dgp[6]), to_ms(dgp[7]),
                            double(dgp[8]) / double(log_df), double(dgp[9]) / double(log_df),
                            to_ms(dgp[2]), to_ms(dgp[3]));
                    }
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxParTasks> prev_ptot{};
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxParTasks> prev_pt0{};
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxParTasks> prev_pcnt{};
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxParTasks> prev_pitm{};
                    struct ParRow {
                        std::size_t idx;
                        double tot_ms;
                        double t0_ms;
                        double calls;
                        double items;
                        double max_ms;
                    };
                    std::array<ParRow, BbSections::MainXRay::MaxParTasks> parrows{};
                    std::size_t pn2 = 0;
                    const std::size_t pcnt2 = std::min<std::size_t>(
                        BbSections::main_xray.par_count.load(std::memory_order_acquire),
                        BbSections::MainXRay::MaxParTasks);
                    for (std::size_t i = 0; i < pcnt2; ++i) {
                        const std::uint64_t ct =
                            BbSections::main_xray.par_tot_cycles[i].load(std::memory_order_relaxed);
                        const std::uint64_t c0 =
                            BbSections::main_xray.par_t0_cycles[i].load(std::memory_order_relaxed);
                        const std::uint64_t cc =
                            BbSections::main_xray.par_calls[i].load(std::memory_order_relaxed);
                        const std::uint64_t ci =
                            BbSections::main_xray.par_items[i].load(std::memory_order_relaxed);
                        const std::uint64_t cm =
                            BbSections::main_xray.par_max_cycles[i].exchange(0ULL, std::memory_order_relaxed);
                        const std::uint64_t dt_ = (mx_seeded && ct >= prev_ptot[i]) ? (ct - prev_ptot[i]) : 0ULL;
                        const std::uint64_t d0_ = (mx_seeded && c0 >= prev_pt0[i]) ? (c0 - prev_pt0[i]) : 0ULL;
                        const std::uint64_t dc_ = (mx_seeded && cc >= prev_pcnt[i]) ? (cc - prev_pcnt[i]) : 0ULL;
                        const std::uint64_t di_ = (mx_seeded && ci >= prev_pitm[i]) ? (ci - prev_pitm[i]) : 0ULL;
                        prev_ptot[i] = ct;
                        prev_pt0[i] = c0;
                        prev_pcnt[i] = cc;
                        prev_pitm[i] = ci;
                        if (dt_ > 0 && cyc_per_ms > 0.0) {
                            const double tms = (double(dt_) / cyc_per_ms) / double(log_df);
                            if (tms >= 0.02) {
                                parrows[pn2++] = {i, tms, (double(d0_) / cyc_per_ms) / double(log_df),
                                                  double(dc_) / double(log_df), double(di_) / double(log_df),
                                                  double(cm) / cyc_per_ms};
                            }
                        }
                    }
                    if (mx_seeded && pn2 > 0) {
                        std::sort(parrows.begin(), parrows.begin() + pn2,
                                  [](const ParRow& a, const ParRow& b) { return a.tot_ms > b.tot_ms; });
                        log_out += "GxParTaskXRay/f:";
                        const std::size_t show = std::min<std::size_t>(
                            pn2, BbSections::main_xray.deep_enabled.load(std::memory_order_relaxed) ? 8 : 5);
                        for (std::size_t k = 0; k < show; ++k) {
                            const auto& r = parrows[k];
                            AppendLogFmt(log_out, "%s 0x%llx tot=%.2f(t0=%.2f,max=%.2f,%.0fc/%.0fi)",
                                         k ? " |" : "",
                                         static_cast<unsigned long long>(BbSections::main_xray.par_fn_off[r.idx]),
                                         r.tot_ms, r.t0_ms, r.max_ms, r.calls, r.items);
                        }
                        log_out += '\n';
                    }
                    if (mx_seeded && log_df > 0 && cyc_per_ms > 0.0 && BbGameEngine::Enabled()) {
                        const BbGameEngine::Cmd294XRaySnapshot c294 =
                            BbGameEngine::ConsumeCmd294XRaySnapshot();
                        if (c294.count > 0) {
                            log_out += "Cmd294XRay/f:";
                            const std::size_t show294 = std::min<std::size_t>(c294.count, 44u);
                            for (std::size_t k = 0; k < show294; ++k) {
                                const auto& r = c294.rows[k];
                                const double ms = (double(r.cycles) / cyc_per_ms) / double(log_df);
                                const double cnt = double(r.calls) / double(log_df);
                                const std::uint32_t kind = static_cast<std::uint32_t>(r.tag >> 56u);
                                const std::uint64_t off = r.tag & 0x00FFFFFFFFFFFFFFULL;
                                if (kind == 0xFEu) {
                                    AppendLogFmt(log_out, "%s replay=%.2f(%.0fc)", k ? " |" : "", ms, cnt);
                                } else if (kind == 0xFFu) {
                                    AppendLogFmt(log_out, "%s ovfl=%.2f(%.0fc)", k ? " |" : "", ms, cnt);
                                } else if (kind == 0x01u) {
                                    AppendLogFmt(log_out, "%s prep=%.2f(%.0fc)", k ? " |" : "", ms, cnt);
                                } else if (kind == 0x02u || kind == 0x06u || kind == 0x07u) {
                                    AppendLogFmt(log_out, "%s op%u=%.2f(%.0fc)", k ? " |" : "", kind, ms, cnt);
                                } else if (kind == 0x05u) {
                                    AppendLogFmt(log_out, "%s in@0x%llx=%.2f(%.0fc)", k ? " |" : "",
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                } else if (kind == 0xF0u) {
                                    AppendLogFmt(log_out, "%s sfx@0x%llx=%.2f(%.0fc)", k ? " |" : "",
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                } else if (kind == 0xF1u) {
                                    AppendLogFmt(log_out, "%s mat@0x%llx=%.2f(%.0fc)", k ? " |" : "",
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                } else if (kind == 0xF2u) {
                                    AppendLogFmt(log_out, "%s pass@0x%llx=%.2f(%.0fc)", k ? " |" : "",
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                } else if (kind == 0xF3u) {
                                    AppendLogFmt(log_out, "%s lis@0x%llx=%.2f(%.0fc)", k ? " |" : "",
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                } else if (kind == 0xF4u) {
                                    AppendLogFmt(log_out, "%s emit@0x%llx=%.2f(%.0fc)", k ? " |" : "",
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                } else if (kind == 0xF5u) {
                                    AppendLogFmt(log_out, "%s item@0x%llx=%.2f(%.0fc)", k ? " |" : "",
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                } else if (kind == 0xF6u) {
                                    AppendLogFmt(log_out, "%s perm@0x%llx=%.2f(%.0fc)", k ? " |" : "",
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                } else if (kind == 0xF8u) {
                                    AppendLogFmt(log_out, "%s opF8=%.2f(%.0fc)", k ? " |" : "", ms, cnt);
                                } else {
                                    AppendLogFmt(log_out, "%s op%u@0x%llx=%.2f(%.0fc)",
                                                 k ? " |" : "", kind,
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                }
                            }
                            log_out += '\n';
                        }
                    }
                    static std::array<std::uint64_t, 9> prev_ao{};
                    std::array<std::uint64_t, 9> cur_ao{};
                    gx_adhoc_opt_snapshot(cur_ao.data());
                    std::array<std::uint64_t, 9> dao{};
                    for (std::size_t i = 1; i <= 6; ++i) {
                        dao[i] = (mx_seeded && cur_ao[i] >= prev_ao[i]) ? (cur_ao[i] - prev_ao[i]) : 0ULL;
                        prev_ao[i] = cur_ao[i];
                    }
                    dao[8] = (mx_seeded && cur_ao[8] >= prev_ao[8]) ? (cur_ao[8] - prev_ao[8]) : 0ULL;
                    prev_ao[8] = cur_ao[8];
                    if (mx_seeded && log_df > 0) {
                        const double inv_f = 1.0 / double(log_df);
                        const std::uint32_t act_w = static_cast<std::uint32_t>(cur_ao[7] & 0xFFFFFFFFULL);
                        const std::uint32_t ext_w = static_cast<std::uint32_t>(cur_ao[7] >> 32);
                        AppendLogFmt(
                            log_out,
                            "AdhocOpt/f [%s, w=%u+%u]: CullAVX2=%.0f | SkinAVX2=%.0fb (IdSkip=%.0fb) | "
                            "DequeFast=%.0f | ExtraW=%.1f | RBLinear=%.0f | Tlsf294=%.0f\n",
                            cur_ao[0] ? "ON" : "OFF", act_w, ext_w,
                            double(dao[1]) * inv_f, double(dao[2]) * inv_f, double(dao[3]) * inv_f,
                            double(dao[4]) * inv_f, double(dao[5]) * inv_f,
                            double(dao[6]) * inv_f, double(dao[8]) * inv_f);
                    }
                }
                if (BbSections::main_xray.deep_enabled.load(std::memory_order_relaxed) &&
                    BbGameEngine::Enabled()) {
                    const BbGameEngine::Stage2XRaySnapshot s2 = BbGameEngine::ConsumeStage2XRaySnapshot();
                    if (s2.loc_samples > 0) {
                        const double inv_l = 1.0 / double(s2.loc_samples);
                        AppendLogFmt(
                            log_out,
                            "Stage2LocXRay/f (n=%llu): Q1=%.3f ms (%.0f/f bones=%.0f/%.0f "
                            "eb0p=0x%llx rag[p=0x%llx ext=%.3f sync=%.3f]) | "
                            "Q2=%.3f ms (%.0f/f) | Vtbls:",
                            static_cast<unsigned long long>(s2.loc_samples),
                            double(s2.loc_q1_ns) * 1e-6 * inv_l,
                            double(s2.loc_q1_items) * inv_l,
                            double(s2.loc_bones_dirty) * inv_l,
                            double(s2.loc_bones_tot) * inv_l,
                            static_cast<unsigned long long>(s2.loc_eb0_parent_vtbl),
                            static_cast<unsigned long long>(s2.loc_rag_parent_vtbl),
                            double(s2.loc_rag_ext_ns) * 1e-6 * inv_l,
                            double(s2.loc_rag_sync_ns) * 1e-6 * inv_l,
                            double(s2.loc_q2_ns) * 1e-6 * inv_l,
                            double(s2.loc_q2_items) * inv_l);
                        std::array<BbGameEngine::Stage2LocVtblBucket,
                                   BbGameEngine::Stage2XRaySnapshot::kMaxLocVtbls>
                            vts{};
                        for (std::size_t i = 0; i < vts.size(); ++i) vts[i] = s2.loc_q1_vtbls[i];
                        std::sort(vts.begin(), vts.end(), [](const auto& a, const auto& b) {
                            return a.ns > b.ns;
                        });
                        for (std::size_t i = 0; i < vts.size() && vts[i].items > 0; ++i) {
                            AppendLogFmt(log_out, "%s 0x%llx=%.3f(%.0f)", i ? " |" : "",
                                         static_cast<unsigned long long>(vts[i].vtable),
                                         double(vts[i].ns) * 1e-6 * inv_l,
                                         double(vts[i].items) * inv_l);
                        }
                        log_out += '\n';
                    }
                    if (s2.gfx_samples > 0) {
                        const double inv_g = 1.0 / double(s2.gfx_samples);
                        const auto ms_g = [inv_g](std::uint64_t ns) {
                            return double(ns) * 1e-6 * inv_g;
                        };
                        AppendLogFmt(
                            log_out,
                            "Stage2GfxXRay/f (n=%llu): Timer=%.3f | GParam=%.3f | Env10=%.3f | "
                            "L22e0=%.3f(%.0f) | Le92a=%.3f(%.0f) | S222d=%.3f | Le720=%.3f(%.0f) | "
                            "S226a=%.3f | DefQ=%.3f(sk=%.0f) | S1062=%.3f | S231c=%.3f | "
                            "L1da2=%.3f(%.0f) | M2Lst=%.3f(%.0f) | M2_1f6e=%.3f | M2_vt40=%.3f(vt=0x%llx)\n",
                            static_cast<unsigned long long>(s2.gfx_samples),
                            ms_g(s2.gfx_timer_ns), ms_g(s2.gfx_gparam_ns), ms_g(s2.gfx_env10_ns),
                            ms_g(s2.gfx_l22e0_ns), double(s2.gfx_l22e0_cnt) * inv_g,
                            ms_g(s2.gfx_le92a_ns), double(s2.gfx_le92a_cnt) * inv_g,
                            ms_g(s2.gfx_s222d_ns),
                            ms_g(s2.gfx_le720_ns), double(s2.gfx_le720_cnt) * inv_g,
                            ms_g(s2.gfx_s226a_ns),
                            ms_g(s2.gfx_defq_ns), double(s2.gfx_defq_skips) * inv_g,
                            ms_g(s2.gfx_sub1062_ns), ms_g(s2.gfx_sub231c_ns),
                            ms_g(s2.gfx_list1da2_ns), double(s2.gfx_list1da2_cnt) * inv_g,
                            ms_g(s2.gfx_m2_list_ns), double(s2.gfx_m2_list_cnt) * inv_g,
                            ms_g(s2.gfx_m2_1f6e_ns), ms_g(s2.gfx_m2_vt40_ns),
                            static_cast<unsigned long long>(s2.gfx_m2_vt40_vtable));
                    }
                    const BbGameEngine::Stage4ClothXRaySnapshot s4 =
                        BbGameEngine::ConsumeStage4ClothXRaySnapshot();
                    if (s4.samples > 0 || s4.hw_samples > 0) {
                        const double inv_c = s4.samples > 0 ? (1.0 / double(s4.samples)) : 0.0;
                        const double inv_hw = s4.hw_samples > 0 ? (1.0 / double(s4.hw_samples)) : 0.0;
                        AppendLogFmt(
                            log_out,
                            "Stage4ClothXRay/f (n=%llu, ST=%llu MT=%llu): PreCM=%.3f | PostCM=%.3f | "
                            "FinWait=%.3f || HwPre(n=%llu): s17fd=%.3f s1806=%.3f disp=%.3f "
                            "s1e42=%.3f b5a2=%.3f b5b1=%.3f ms\n",
                            static_cast<unsigned long long>(s4.samples),
                            static_cast<unsigned long long>(s4.st_frames),
                            static_cast<unsigned long long>(s4.mt_frames),
                            double(s4.pre_ns) * 1e-6 * inv_c,
                            double(s4.post_ns) * 1e-6 * inv_c,
                            double(s4.wait_ns) * 1e-6 * inv_c,
                            static_cast<unsigned long long>(s4.hw_samples),
                            double(s4.hw_17fd_ns) * 1e-6 * inv_hw,
                            double(s4.hw_1806_ns) * 1e-6 * inv_hw,
                            double(s4.hw_disp_ns) * 1e-6 * inv_hw,
                            double(s4.hw_1e42_ns) * 1e-6 * inv_hw,
                            double(s4.hw_b5a2_ns) * 1e-6 * inv_hw,
                            double(s4.hw_b5b1_ns) * 1e-6 * inv_hw);
                    }
                    const BbGameEngine::Stage5XRaySnapshot s5 =
                        BbGameEngine::ConsumeStage5XRaySnapshot();
                    if (s5.pool_waves > 0 && log_df > 0) {
                        const double inv_f = 1.0 / double(log_df);
                        const double inv_ps =
                            s5.pool_samples > 0 ? (1.0 / double(s5.pool_samples)) : 0.0;
                        const double waves_per_f = double(s5.pool_waves) * inv_f;
                        AppendLogFmt(
                            log_out,
                            "Stage5HavokPoolXRay/f (w=%u, waves=%.1f/f, fast=%llu/%llu): "
                            "Disp=%.3f | Wait=%.3f ms (wFutex=%.2f/f mFutex=%.2f/f)\n",
                            s5.pool_workers, waves_per_f,
                            static_cast<unsigned long long>(s5.pool_fast_waves),
                            static_cast<unsigned long long>(s5.pool_waves),
                            double(s5.pool_dispatch_ns) * 1e-6 * inv_ps * waves_per_f,
                            double(s5.pool_wait_ns) * 1e-6 * inv_ps * waves_per_f,
                            double(s5.pool_worker_futex_wakes) * inv_f,
                            double(s5.pool_main_futex_waits) * inv_f);
                    }
                    if (s5.hkb_samples > 0 || s5.lua_samples > 0) {
                        const double inv_h =
                            s5.hkb_samples > 0 ? (1.0 / double(s5.hkb_samples)) : 0.0;
                        const double inv_u =
                            s5.lua_samples > 0 ? (1.0 / double(s5.lua_samples)) : 0.0;
                        AppendLogFmt(
                            log_out,
                            "Stage5MoveMapXRay/f (hkb=%llu w=%.1f): Pre=%.3f | Chr=%.3f | "
                            "Add=%.3f | Disp=%.3f | Main=%.3f | Wait=%.3f | Post=%.3f "
                            "[ae30=%.3f(p992=%.3f n=%.0f vt=0x%llx) cc20=%.3f b380=%.3f "
                            "cdb0=%.3f lst=%.3f] || Lua(n=%llu): s1312=%.3f [1339=%.3f "
                            "12f0=%.3f(ev=%.0f grp=%.0f c=%.0f ef=%.0f/%.0f",
                            static_cast<unsigned long long>(s5.hkb_samples),
                            double(s5.hkb_waves_tot) * inv_h,
                            double(s5.hkb_pre_ns) * 1e-6 * inv_h,
                            double(s5.hkb_char_ns) * 1e-6 * inv_h,
                            double(s5.hkb_add_ns) * 1e-6 * inv_h,
                            double(s5.hkb_wave_disp_ns) * 1e-6 * inv_h,
                            double(s5.hkb_wave_main_ns) * 1e-6 * inv_h,
                            double(s5.hkb_wave_wait_ns) * 1e-6 * inv_h,
                            double(s5.hkb_post_ns) * 1e-6 * inv_h,
                            double(s5.hkb_post_ae30_ns) * 1e-6 * inv_h,
                            double(s5.hkb_p992_ns) * 1e-6 * inv_h,
                            double(s5.hkb_p992_cnt) * inv_h,
                            static_cast<unsigned long long>(s5.hkb_p992_hot_vt),
                            double(s5.hkb_post_cc20_ns) * 1e-6 * inv_h,
                            double(s5.hkb_post_b380_ns) * 1e-6 * inv_h,
                            double(s5.hkb_post_cdb0_ns) * 1e-6 * inv_h,
                            double(s5.hkb_post_lst_ns) * 1e-6 * inv_h,
                            static_cast<unsigned long long>(s5.lua_samples),
                            double(s5.lua_1312_ns) * 1e-6 * inv_u,
                            double(s5.lua_1339_ns) * 1e-6 * inv_u,
                            double(s5.lua_12f0_ns) * 1e-6 * inv_u,
                            double(s5.emevd_events) * inv_u,
                            double(s5.emevd_groups) * inv_u,
                            double(s5.emevd_conds) * inv_u,
                            double(s5.eflag_hits) * inv_u,
                            double(s5.eflag_total) * inv_u);
                        std::array<BbGameEngine::Stage5XRaySnapshot::EmevdCondVtBucket,
                                   BbGameEngine::Stage5XRaySnapshot::kMaxEmevdCondVts>
                            ec_vts{};
                        for (std::size_t i = 0; i < ec_vts.size(); ++i) {
                            ec_vts[i] = s5.emevd_cond_vts[i];
                        }
                        std::sort(ec_vts.begin(), ec_vts.end(),
                                  [](const auto& a, const auto& b) { return a.count > b.count; });
                        if (ec_vts[0].count > 0) {
                            log_out += " cvt=[";
                            for (std::size_t i = 0; i < 4u && i < ec_vts.size() && ec_vts[i].count > 0; ++i) {
                                AppendLogFmt(log_out, "%s0x%llx=%.0f", i ? " " : "",
                                             static_cast<unsigned long long>(ec_vts[i].vt_vma),
                                             double(ec_vts[i].count) * inv_u);
                            }
                            log_out += "]";
                        } else {
                            AppendLogFmt(log_out, " cvt=0x%llx",
                                         static_cast<unsigned long long>(s5.emevd_cond_hot_vt));
                        }
                        AppendLogFmt(log_out, ") 1322=%.3f] | s13c6=%.3f\n",
                                     double(s5.lua_1322_ns) * 1e-6 * inv_u,
                                     double(s5.lua_13c6_ns) * 1e-6 * inv_u);
                        const double inv_f_dl = log_df > 0 ? (1.0 / double(log_df)) : 0.0;
                        std::array<BbGameEngine::Stage5XRaySnapshot::DlEvCallerBucket,
                                   BbGameEngine::Stage5XRaySnapshot::kMaxDlEvCallers>
                            dl_callers{};
                        for (std::size_t i = 0; i < dl_callers.size(); ++i) {
                            dl_callers[i] = s5.dlev_callers[i];
                        }
                        std::sort(dl_callers.begin(), dl_callers.end(),
                                  [](const auto& a, const auto& b) { return a.ns > b.ns; });
                        AppendLogFmt(
                            log_out,
                            "Stage5SmXRay/f: CC=%.3f[L1=%.3f Ph=%.3f L2=%.3f n=%.0f cc=0x%llx ph=0x%llx] | "
                            "Rag=%.3f | Foot=%.3f(n=%.0f) | Hand=%.3f | Dock=%.3f || "
                            "DlEv/f: mW=%.1f(fast=%.1f spin=%.1f cond=%.1f %.3f ms) wSpin=%.1f wCond=%.1f",
                            double(s5.hkb_sm_cc_l1_ns + s5.hkb_sm_cc_ph_ns + s5.hkb_sm_cc_l2_ns) * 1e-6 * inv_h,
                            double(s5.hkb_sm_cc_l1_ns) * 1e-6 * inv_h,
                            double(s5.hkb_sm_cc_ph_ns) * 1e-6 * inv_h,
                            double(s5.hkb_sm_cc_l2_ns) * 1e-6 * inv_h,
                            double(s5.hkb_sm_cc_cnt) * inv_h,
                            static_cast<unsigned long long>(s5.hkb_sm_cc_vt),
                            static_cast<unsigned long long>(s5.hkb_sm_phys_vt),
                            double(s5.hkb_sm_rag_ns) * 1e-6 * inv_h,
                            double(s5.hkb_sm_foot_ns) * 1e-6 * inv_h,
                            double(s5.hkb_sm_foot_cnt) * inv_h,
                            double(s5.hkb_sm_hand_ns) * 1e-6 * inv_h,
                            double(s5.hkb_sm_dock_ns) * 1e-6 * inv_h,
                            double(s5.dlev_main_waits) * inv_f_dl,
                            double(s5.dlev_main_fast) * inv_f_dl,
                            double(s5.dlev_main_spin) * inv_f_dl,
                            double(s5.dlev_main_cond) * inv_f_dl,
                            double(s5.dlev_main_ns) * 1e-6 * inv_f_dl,
                            double(s5.dlev_wrk_spin) * inv_f_dl,
                            double(s5.dlev_wrk_cond) * inv_f_dl);
                        for (std::size_t i = 0; i < dl_callers.size() && dl_callers[i].waits > 0; ++i) {
                            AppendLogFmt(log_out, " [0x%llx=%.3f(%.1f)]",
                                         static_cast<unsigned long long>(dl_callers[i].caller_vma),
                                         double(dl_callers[i].ns) * 1e-6 * inv_f_dl,
                                         double(dl_callers[i].waits) * inv_f_dl);
                        }
                        if (s5.dlpool_sync_flushes > 0) {
                            AppendLogFmt(log_out, " | DlPool(fl=%.1f q=%.1f help=%.1f wk=%.1f)",
                                         double(s5.dlpool_sync_flushes) * inv_f_dl,
                                         double(s5.dlpool_q_sum) * inv_f_dl,
                                         double(s5.dlpool_main_helped) * inv_f_dl,
                                         double(s5.dlpool_wakes_sent) * inv_f_dl);
                        }
                        log_out += '\n';
                    }
                    if (s5.wcm_samples > 0) {
                        const double inv_w = 1.0 / double(s5.wcm_samples);
                        AppendLogFmt(
                            log_out,
                            "Stage5WcmXRay/f (n=%llu act=%.0f lod=%.0f dorm=%.0f): "
                            "Bld=%.3f Srt=%.3f W0=%.3f | "
                            "W1[pre=%.3f k+h=%.3f(wk=%.3f p0=%.3f rst=%.3f m=%.1f) wt=%.3f post=%.3f] | "
                            "P2=%.3f | Hkb=%.3f W2=%.3f | "
                            "W3[vte0=%.3f k+h=%.3f(wk=%.3f p0=%.3f rst=%.3f m=%.1f) wt=%.3f] | tk=%.3f | "
                            "vtf8=%.3f[1a4d=%.3f 1515=%.3f sp=%.3f tl=%.3f] | vt110=%.3f\n",
                            static_cast<unsigned long long>(s5.wcm_samples),
                            double(s5.wcm_n_act) * inv_w,
                            double(s5.wcm_n_lod) * inv_w,
                            double(s5.wcm_n_dorm) * inv_w,
                            double(s5.wcm_build_ns) * 1e-6 * inv_w,
                            double(s5.wcm_sort_ns) * 1e-6 * inv_w,
                            double(s5.wcm_wait0_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w1_pre_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w1_kick_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w1_wake_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w1_p0_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w1_rest_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w1_mcnt) * inv_w,
                            double(s5.wcm_w1_wait_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w1_post_ns) * 1e-6 * inv_w,
                            double(s5.wcm_p2_ns) * 1e-6 * inv_w,
                            double(s5.wcm_hkb_ns) * 1e-6 * inv_w,
                            double(s5.wcm_wait2_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w3_pre_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w3_kick_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w3_wake_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w3_p0_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w3_rest_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w3_mcnt) * inv_w,
                            double(s5.wcm_w3_wait_ns) * 1e-6 * inv_w,
                            double(s5.wcm_tail_kick_ns) * 1e-6 * inv_w,
                            double(s5.wcm_vtf8_ns) * 1e-6 * inv_w,
                            double(s5.wcm_vtf8_1a4d_ns) * 1e-6 * inv_w,
                            double(s5.wcm_vtf8_1515_ns) * 1e-6 * inv_w,
                            double(s5.wcm_vtf8_speff_ns) * 1e-6 * inv_w,
                            double(s5.wcm_vtf8_tail_ns) * 1e-6 * inv_w,
                            double(s5.wcm_vt110_ns) * 1e-6 * inv_w);
                    }
                    if (s5.nvm_samples > 0) {
                        const double inv_n = 1.0 / double(s5.nvm_samples);
                        AppendLogFmt(
                            log_out,
                            "Stage5NvmXRay/f (n=%llu): blk=%.3f ai=%.3f[mt=%.0f%% sec=%.0f dir=%.1f rr=%.3f sil=%.3f path=%.3f chr=%.3f] "
                            "fr=%.3f s34b0=%.3f s8ad0=%.3f dbg=%.3f(%.0f/%.0f) tail=%.3f\n",
                            static_cast<unsigned long long>(s5.nvm_samples),
                            double(s5.nvm_blk_ns) * 1e-6 * inv_n,
                            double(s5.nvm_ai_ns) * 1e-6 * inv_n,
                            double(s5.nvm_ai_mt) * 100.0 * inv_n,
                            double(s5.nvm_ai_sec) * inv_n,
                            double(s5.nvm_ai_dirty) * inv_n,
                            double(s5.nvm_ai_rr_ns) * 1e-6 * inv_n,
                            double(s5.nvm_ai_sil_ns) * 1e-6 * inv_n,
                            double(s5.nvm_ai_path_ns) * 1e-6 * inv_n,
                            double(s5.nvm_ai_chr_ns) * 1e-6 * inv_n,
                            double(s5.nvm_frust_ns) * 1e-6 * inv_n,
                            double(s5.nvm_s34b0_ns) * 1e-6 * inv_n,
                            double(s5.nvm_s8ad0_ns) * 1e-6 * inv_n,
                            double(s5.nvm_dbgloop_ns) * 1e-6 * inv_n,
                            double(s5.nvm_dbg_called) * inv_n,
                            double(s5.nvm_dbg_tot) * inv_n,
                            double(s5.nvm_tail_ns) * 1e-6 * inv_n);
                    }
                    if (s5.wai_samples > 0) {
                        const double inv_w = 1.0 / double(s5.wai_samples);
                        AppendLogFmt(
                            log_out,
                            "Stage5AiXRay/14b (n=%llu, sub=%.2f act=%.2f): d41d0=%.3f b9230=%.3f(%.1fc) tmr=%.3f vt10=%.3f\n",
                            static_cast<unsigned long long>(s5.wai_samples),
                            double(s5.wai_sub_cnt) * inv_w,
                            double(s5.wai_act_cnt) * inv_w,
                            double(s5.wai_d41d0_ns) * 1e-6 * inv_w * 14.0,
                            double(s5.wai_b9230_ns) * 1e-6 * inv_w * 14.0,
                            double(s5.wai_b9230_cnt) * inv_w * 14.0,
                            double(s5.wai_tmr_ns) * 1e-6 * inv_w * 14.0,
                            double(s5.wai_vt10_ns) * 1e-6 * inv_w * 14.0);
                    }
                    if (s5.wcm_samples > 0) {
                        const double inv_w = 1.0 / double(s5.wcm_samples);
                        AppendLogFmt(
                            log_out,
                            "Stage5RagXRay/f: d3c5=%.3f(%.1f) df90=%.3f(%.1f) 11040=%.3f(%.1f) 11650=%.3f(%.1f) | "
                            "f5e0=%.3f(%.1f bl=%.1f) f450=%.3f(%.1f map=%.3f syn=%.3f lp=%.3f sk=%.0f ac=%.0f)\n",
                            double(s5.rag_d3c5_ns) * 1e-6 * inv_w,
                            double(s5.rag_d3c5_cnt) * inv_w,
                            double(s5.rag_df90_ns) * 1e-6 * inv_w,
                            double(s5.rag_df90_cnt) * inv_w,
                            double(s5.rag_11040_ns) * 1e-6 * inv_w,
                            double(s5.rag_11040_cnt) * inv_w,
                            double(s5.rag_11650_ns) * 1e-6 * inv_w,
                            double(s5.rag_11650_cnt) * inv_w,
                            double(s5.rag_f5e0_ns) * 1e-6 * inv_w,
                            double(s5.rag_f5e0_cnt) * inv_w,
                            double(s5.rag_f5e0_blend) * inv_w,
                            double(s5.rag_f450_ns) * 1e-6 * inv_w,
                            double(s5.rag_f450_cnt) * inv_w,
                            double(s5.rag_f450_map_ns) * 1e-6 * inv_w,
                            double(s5.rag_f450_syn_ns) * 1e-6 * inv_w,
                            double(s5.rag_f450_lp_ns) * 1e-6 * inv_w,
                            double(s5.rag_f450_skip) * inv_w,
                            double(s5.rag_f450_act) * inv_w);
                    }
                    const auto s3 = BbGameEngine::ConsumeStage3MenuXRaySnapshot();
                    if (s3.samples > 0) {
                        const double inv_m = 1.0 / double(s3.samples);
                        AppendLogFmt(
                            log_out,
                            "Stage3MenuXRay/f (n=%llu): osk=%.3f | ctrl1baf=%.3f | act1cd9=%.3f | act16d8=%.3f | flt16dc=%.3f | misc=%.3f | sf1f62=%.3f[mtx=%.3f sync=%.3f push=%.3f mv=%.1f]\n",
                            static_cast<unsigned long long>(s3.samples),
                            double(s3.s2016_ns) * 1e-6 * inv_m,
                            double(s3.s1baf_ns) * 1e-6 * inv_m,
                            double(s3.s1cd9_ns) * 1e-6 * inv_m,
                            double(s3.s16d8_ns) * 1e-6 * inv_m,
                            double(s3.s16dc_ns) * 1e-6 * inv_m,
                            double(s3.misc_ns) * 1e-6 * inv_m,
                            double(s3.s1f62_ns) * 1e-6 * inv_m,
                            double(s3.sf_mtx_ns) * 1e-6 * inv_m,
                            double(s3.sf_sync_ns) * 1e-6 * inv_m,
                            double(s3.sf_push_ns) * 1e-6 * inv_m,
                            double(s3.sf_movies) * inv_m);
                    }
                }
                mx_seeded = true;
            }
            {
                static BbCpu2Opt::Counters prev_c2{};
                static bool c2_seeded = false;
                const BbCpu2Opt::Counters cur_c2 = BbCpu2Opt::g_counters;
                const auto c2_delta = [&](std::uint64_t cur, std::uint64_t& prev) -> std::uint64_t {
                    const std::uint64_t d = (c2_seeded && cur >= prev) ? (cur - prev) : 0ULL;
                    prev = cur;
                    return d;
                };
                const std::uint64_t d_smp_h = c2_delta(cur_c2.smp_l1_hits, prev_c2.smp_l1_hits);
                const std::uint64_t d_smp_t = c2_delta(cur_c2.smp_l1_total, prev_c2.smp_l1_total);
                const std::uint64_t d_pass_h =
                    c2_delta(cur_c2.pass_skip_hits, prev_c2.pass_skip_hits);
                const std::uint64_t d_pass_t =
                    c2_delta(cur_c2.pass_skip_total, prev_c2.pass_skip_total);
                const std::uint64_t d_cull_s =
                    c2_delta(cur_c2.cull_pre_skips, prev_c2.cull_pre_skips);
                const std::uint64_t d_pso_f =
                    c2_delta(cur_c2.pso_fast_hits, prev_c2.pso_fast_hits);
                const std::uint64_t d_finv_s =
                    c2_delta(cur_c2.flat_inv_skips, prev_c2.flat_inv_skips);
                const std::uint64_t d_vdup_s =
                    c2_delta(cur_c2.vel_dup_skips, prev_c2.vel_dup_skips);
                const std::uint64_t d_vsm_s =
                    c2_delta(cur_c2.vsm_page_skips, prev_c2.vsm_page_skips);
                if (c2_seeded && log_df > 0 && (d_smp_t + d_pass_t + d_pso_f + d_cull_s) > 0) {
                    const double inv_f = 1.0 / double(log_df);
                    AppendLogFmt(
                        log_out,
                        "Cpu2Opt/f [%s]: SmpL1=%.0f/%.0f | PassSkip=%.0f/%.0f | CullSkip=%.0f | "
                        "PsoFast=%.0f | FlatInvSkip=%.0f | VelDupSkip=%.0f | VsmPgSkip=%.0f\n",
                        BbCpu2Opt::Enabled() ? "ON" : "OFF",
                        double(d_smp_h) * inv_f, double(d_smp_t) * inv_f,
                        double(d_pass_h) * inv_f, double(d_pass_t) * inv_f,
                        double(d_cull_s) * inv_f, double(d_pso_f) * inv_f,
                        double(d_finv_s) * inv_f, double(d_vdup_s) * inv_f,
                        double(d_vsm_s) * inv_f);
                }
                c2_seeded = true;
            }
            {
                const BbClothExp::XpbdTelemetrySnapshot xpbd =
                    BbClothExp::Xpbd_ConsumeTelemetrySnapshot();
                if (xpbd.sim_calls > 0 && log_df > 0) {
                    const double inv_f = 1.0 / double(log_df);
                    const double inv_c = 1.0 / double(xpbd.sim_calls);
                    const double aero_skip_pct =
                        xpbd.aero_substeps > 0
                            ? (100.0 * double(xpbd.aero_skipped) / double(xpbd.aero_substeps))
                            : 0.0;
                    const double ccd_skip_pct =
                        xpbd.ccd_substeps > 0
                            ? (100.0 * double(xpbd.ccd_skipped) / double(xpbd.ccd_substeps))
                            : 0.0;
                    std::uint64_t tot_links = 0;
                    for (int b = 0; b < 6; ++b) {
                        tot_links += xpbd.stretch_hist[b];
                    }
                    const char* p99_bucket = "<=2%";
                    double over15_pct = 0.0;
                    if (tot_links > 0) {
                        static constexpr const char* kBuckets[6] = {
                            "<=2%", "<=5%", "<=15%", "<=50%", "<=100%", ">100%"};
                        const std::uint64_t p99_target = (tot_links * 99u + 99u) / 100u;
                        std::uint64_t acc = 0;
                        for (int b = 0; b < 6; ++b) {
                            acc += xpbd.stretch_hist[b];
                            if (acc >= p99_target) {
                                p99_bucket = kBuckets[b];
                                break;
                            }
                        }
                        over15_pct = 100.0 *
                                     double(xpbd.stretch_hist[3] + xpbd.stretch_hist[4] +
                                            xpbd.stretch_hist[5]) /
                                     double(tot_links);
                    }
                    const double pre4f_over15_pct =
                        xpbd.pre4f_links_total > 0
                            ? (100.0 * double(xpbd.pre4f_links_over15) /
                               double(xpbd.pre4f_links_total))
                            : 0.0;
                    AppendLogFmt(
                        log_out,
                        "ClothXPBD/f: calls=%.1f (re=%llu lod=%.1f) | sub=%.2f | sim=%.3f ms (%.1f us/call) | "
                        "free_str: p99%s >15%%=%.2f%%(pre4f=%.2f%%) max=%.1f%%(%c,%s,p=%u,L=%.0fmm|pre4f=%.1f%%) "
                        "wake=%.1f%%(p=%u) | pen: pre4g=%.1fmm(gt20=%llu) res=%.2fmm | "
                        "aero_skip=%.0f%% | ccd_skip=%.0f%%\n",
                        double(xpbd.sim_calls) * inv_f,
                        static_cast<unsigned long long>(xpbd.reinit_calls),
                        double(xpbd.lod_throttled_calls) * inv_f,
                        double(xpbd.substeps_total) * inv_c,
                        double(xpbd.sim_ns_total) * 1e-6 * inv_f,
                        double(xpbd.sim_ns_total) * 1e-3 * inv_c,
                        p99_bucket,
                        over15_pct,
                        pre4f_over15_pct,
                        xpbd.free_max_stretch_pct,
                        xpbd.worst_stretch_is_tether ? 'T' : 'D',
                        xpbd.worst_stretch_has_pin ? "PF" : "FF",
                        xpbd.worst_stretch_npart,
                        xpbd.worst_stretch_rest_mm,
                        xpbd.pre4f_max_stretch_pct,
                        xpbd.wake_max_stretch_pct,
                        xpbd.wake_stretch_npart,
                        xpbd.pre4g_pen_mm,
                        static_cast<unsigned long long>(xpbd.pre4g_pen_gt20_verts),
                        xpbd.post_res_pen_mm,
                        aero_skip_pct,
                        ccd_skip_pct);
                }
                const BbClothExp::HavokBaselineTelemetrySnapshot havok =
                    BbClothExp::Xpbd_ConsumeHavokBaselineSnapshot();
                if (havok.sampled_steps > 0 && log_df > 0) {
                    std::uint64_t h_tot = 0;
                    for (int b = 0; b < 6; ++b) {
                        h_tot += havok.stretch_hist[b];
                    }
                    const char* h_p99 = "<=2%";
                    double h_over15 = 0.0;
                    if (h_tot > 0) {
                        static constexpr const char* kHBuckets[6] = {
                            "<=2%", "<=5%", "<=15%", "<=50%", "<=100%", ">100%"};
                        const std::uint64_t target = (h_tot * 99u + 99u) / 100u;
                        std::uint64_t acc = 0;
                        for (int b = 0; b < 6; ++b) {
                            acc += havok.stretch_hist[b];
                            if (acc >= target) {
                                h_p99 = kHBuckets[b];
                                break;
                            }
                        }
                        h_over15 = 100.0 *
                                   double(havok.stretch_hist[3] + havok.stretch_hist[4] +
                                          havok.stretch_hist[5]) /
                                   double(h_tot);
                    }
                    AppendLogFmt(
                        log_out,
                        "ClothHavok/f: sampled=%llu | free_str: p99%s >15%%=%.2f%% "
                        "max=%.1f%%(%c,%s,p=%u,L=%.0fmm)\n",
                        static_cast<unsigned long long>(havok.sampled_steps),
                        h_p99,
                        h_over15,
                        havok.free_max_stretch_pct,
                        havok.worst_stretch_is_tether ? 'T' : 'D',
                        havok.worst_stretch_has_pin ? "PF" : "FF",
                        havok.worst_stretch_npart,
                        havok.worst_stretch_rest_mm);
                }
            }
            {
                const std::uint32_t cnt = log_frame_ms_cnt;
                log_frame_ms_cnt = 0;
                float min_ms = 0.0f, p50_ms = 0.0f, p95_ms = 0.0f, p99_ms = 0.0f, max_ms = 0.0f;
                std::uint32_t over_125 = 0, over_150 = 0;
                if (cnt > 0) {
                    std::sort(log_frame_ms_buf.begin(), log_frame_ms_buf.begin() + cnt);
                    min_ms = log_frame_ms_buf[0];
                    p50_ms = log_frame_ms_buf[cnt / 2];
                    p95_ms = log_frame_ms_buf[(cnt * 95u) / 100u];
                    p99_ms = log_frame_ms_buf[(cnt * 99u) / 100u];
                    max_ms = log_frame_ms_buf[cnt - 1u];
                    const int cap_now = BbFrameRate::EffectiveLimit();
                    // Compare against max(cap_ms, p50_ms) so steady GPU/CPU-bound play below the
                    // cap (e.g. 95-115 FPS with Cap 170) is not falsely flagged as >1.25x hitches.
                    const float ref_ms =
                        cap_now > 0 ? std::max(1000.0f / float(cap_now), p50_ms) : p50_ms;
                    for (std::uint32_t i = 0; i < cnt; ++i) {
                        if (log_frame_ms_buf[i] > ref_ms * 1.25f) {
                            ++over_125;
                        }
                        if (log_frame_ms_buf[i] > ref_ms * 1.50f) {
                            ++over_150;
                        }
                    }
                }
                const std::uint64_t cur_pres_pace =
                    BbStats::present_pace_sleep_ns.load(std::memory_order_relaxed);
                const double pres_pace_ms =
                    cur_pres_pace >= prev_pres_pace_ns
                        ? double(cur_pres_pace - prev_pres_pace_ns) / (double(log_df) * 1e6)
                        : 0.0;
                prev_pres_pace_ns = cur_pres_pace;
                const std::uint64_t cur_swap_acq =
                    BbStats::swapchain_acquire_wait_ns.load(std::memory_order_relaxed);
                const double swap_acq_ms =
                    cur_swap_acq >= prev_swap_acq_ns
                        ? double(cur_swap_acq - prev_swap_acq_ns) / (double(log_df) * 1e6)
                        : 0.0;
                prev_swap_acq_ns = cur_swap_acq;
                const std::uint64_t cur_swap_pres =
                    BbStats::swapchain_present_wait_ns.load(std::memory_order_relaxed);
                const double swap_pres_ms =
                    cur_swap_pres >= prev_swap_pres_ns
                        ? double(cur_swap_pres - prev_swap_pres_ns) / (double(log_df) * 1e6)
                        : 0.0;
                prev_swap_pres_ns = cur_swap_pres;

                const std::uint32_t dt_min_u =
                    BbStats::sim_dt_min_us.exchange(0xFFFFFFFFu, std::memory_order_relaxed);
                const std::uint32_t dt_max_u =
                    BbStats::sim_dt_max_us.exchange(0u, std::memory_order_relaxed);
                const float sim_min_ms = dt_min_u != 0xFFFFFFFFu ? float(dt_min_u) * 1e-3f : 0.0f;
                const float sim_max_ms = float(dt_max_u) * 1e-3f;

                const std::uint64_t cur_m_ev =
                    BbStats::mouse_raw_events.load(std::memory_order_relaxed);
                const std::uint64_t cur_m_polls =
                    BbStats::mouse_active_polls.load(std::memory_order_relaxed);
                const std::uint64_t cur_m_zero =
                    BbStats::mouse_zero_polls_moving.load(std::memory_order_relaxed);
                const std::uint64_t cur_m_wake =
                    BbStats::mouse_window_wakeups.load(std::memory_order_relaxed);
                const std::uint64_t d_m_ev = cur_m_ev >= prev_mouse_ev ? (cur_m_ev - prev_mouse_ev) : 0;
                const std::uint64_t d_m_polls =
                    cur_m_polls >= prev_mouse_polls ? (cur_m_polls - prev_mouse_polls) : 0;
                const std::uint64_t d_m_zero =
                    cur_m_zero >= prev_mouse_zero ? (cur_m_zero - prev_mouse_zero) : 0;
                const std::uint64_t d_m_wake =
                    cur_m_wake >= prev_mouse_wake ? (cur_m_wake - prev_mouse_wake) : 0;
                prev_mouse_ev = cur_m_ev;
                prev_mouse_polls = cur_m_polls;
                prev_mouse_zero = cur_m_zero;
                prev_mouse_wake = cur_m_wake;

                const std::uint32_t m_min =
                    BbStats::mouse_ev_per_poll_min.exchange(0xFFFFFFFFu, std::memory_order_relaxed);
                const std::uint32_t m_max =
                    BbStats::mouse_ev_per_poll_max.exchange(0u, std::memory_order_relaxed);
                const double ev_per_poll =
                    d_m_polls > 0 ? (double(d_m_ev) / double(d_m_polls)) : 0.0;

                const std::uint64_t cur_ll_sleep_ns =
                    BbStats::low_latency_sleep_ns.load(std::memory_order_relaxed);
                const double ll_sleep_ms =
                    (log_df > 0 && cur_ll_sleep_ns >= prev_ll_sleep_ns)
                        ? (double(cur_ll_sleep_ns - prev_ll_sleep_ns) / (double(log_df) * 1e6))
                        : 0.0;
                prev_ll_sleep_ns = cur_ll_sleep_ns;
                const double pc_lat_ms =
                    double(BbStats::reflex_pc_latency_us.load(std::memory_order_relaxed)) / 1000.0;
                const auto& ll_s = BbSettings::Get();
                const int ll_b = ll_s.low_latency_backend.load(std::memory_order_relaxed);
                const int ll_m = Vulkan::LowLatency::EffectiveMode(
                    ll_b, ll_s.low_latency.load(std::memory_order_relaxed));
                const char* ll_tag =
                    ll_b == BbSettings::LowLatencyBackendNvReflex
                        ? (ll_m == BbSettings::LowLatencyBoost
                               ? "Reflex+Boost"
                               : (ll_m == BbSettings::LowLatencyOn ? "Reflex" : "Reflex(Off)"))
                        : (ll_b == BbSettings::LowLatencyBackendAmdAntiLag
                               ? (ll_m != BbSettings::LowLatencyOff
                                      ? "AntiLag2"
                                      : (Vulkan::LowLatency::IsAmdWatchdogPaused()
                                             ? "AntiLag2(Paused)"
                                             : (Vulkan::LowLatency::IsAmdFrameGenAutoPaused()
                                                    ? "AntiLag2(FGOff)"
                                                    : (Vulkan::LowLatency::IsAmdCappedAutoPaused()
                                                           ? "AntiLag2(CapOff)"
                                                           : "AntiLag2(Off)"))))
                               : "None");

                AppendLogFmt(
                    log_out,
                    "Pacing (%uf): min %.2f | p50 %.2f | p95 %.2f | p99 %.2f | max %.2f ms"
                    " | >1.25x:%u >1.5x:%u | PresPace %.2f Acq %.2f Pres %.2f ms | SimDt %.2f..%.2f ms"
                    " | LL:%s(slp=%.2f pc=%.1fms)\n"
                    "Input (%.0fs): Mouse %llu ev / %llu active-f (%.1f ev/f, batch %u..%u, 0-ev-gaps %llu)"
                    " | WinWake %llu\n",
                    cnt, min_ms, p50_ms, p95_ms, p99_ms, max_ms, over_125, over_150, pres_pace_ms,
                    swap_acq_ms, swap_pres_ms,
                    sim_min_ms, sim_max_ms, ll_tag, ll_sleep_ms, pc_lat_ms,
                    log_dt, static_cast<unsigned long long>(d_m_ev),
                    static_cast<unsigned long long>(d_m_polls), ev_per_poll,
                    m_min != 0xFFFFFFFFu ? m_min : 0u, m_max,
                    static_cast<unsigned long long>(d_m_zero),
                    static_cast<unsigned long long>(d_m_wake));
            }
#ifndef _WIN32
            AsyncTelemetryWorker::Get().EnqueueThreadCpuAndFlush(
                !frame_stats_on, log_df, log_dt, true, std::move(log_out));
#else
            AsyncTelemetryWorker::Get().EnqueueThreadCpuAndFlush(
                false, 0, 0.0, false, std::move(log_out));
#endif
        }
    }
}

namespace {

struct AbThreadCpuSample {
    int tid{0};
    std::uint64_t runtime_ns{0};
    char name[24]{};
};

std::string FormatAbTimestamp(bool iso) {
    const auto now = std::chrono::system_clock::now();
    const std::time_t now_t = std::chrono::system_clock::to_time_t(now);
    std::tm tm_now{};
#ifdef _WIN32
    localtime_s(&tm_now, &now_t);
#else
    localtime_r(&now_t, &tm_now);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), iso ? "%Y-%m-%d %H:%M:%S" : "%Y%m%d_%H%M%S", &tm_now);
    return std::string(buf);
}

std::string CreateAbSnapshotSessionFilePath() {
    std::error_code ec;
    std::filesystem::path log_dir{"logs"};
    if (!std::filesystem::is_directory(log_dir, ec) &&
        !std::filesystem::create_directories(log_dir, ec)) {
        log_dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
        std::filesystem::create_directories(log_dir, ec);
    }
    const std::string stamp = FormatAbTimestamp(false);
    std::filesystem::path candidate = log_dir / ("ab_snapshots_" + stamp + ".txt");
    for (int suffix = 2; std::filesystem::exists(candidate, ec) && suffix < 1000; ++suffix) {
        candidate = log_dir / ("ab_snapshots_" + stamp + "_" + std::to_string(suffix) + ".txt");
    }
    return candidate.string();
}

#ifndef _WIN32
std::vector<AbThreadCpuSample> CaptureLinuxThreadCpuSamples() {
    static const long clk_tck = std::max<long>(1, sysconf(_SC_CLK_TCK));
    std::vector<AbThreadCpuSample> samples;
    samples.reserve(64);
    if (DIR* dir = opendir("/proc/self/task")) {
        char path[128];
        char buf[512];
        while (struct dirent* ent = readdir(dir)) {
            if (ent->d_name[0] < '0' || ent->d_name[0] > '9') {
                continue;
            }
            const int tid = std::atoi(ent->d_name);
            if (tid <= 0) {
                continue;
            }
            std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
            const int fd = open(path, O_RDONLY);
            if (fd < 0) {
                continue;
            }
            const ssize_t n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (n <= 0) {
                continue;
            }
            buf[n] = '\0';
            const char* rparen = std::strrchr(buf, ')');
            if (!rparen || rparen[1] == '\0') {
                continue;
            }
            const char* p = rparen + 2;
            for (int field = 0; field < 11 && *p; ++field) {
                while (*p == ' ') ++p;
                while (*p && *p != ' ') ++p;
            }
            char* endp = nullptr;
            const unsigned long long utime = std::strtoull(p, &endp, 10);
            if (!endp || endp == p) {
                continue;
            }
            const unsigned long long stime = std::strtoull(endp, &endp, 10);
            AbThreadCpuSample row{};
            row.tid = tid;
            row.runtime_ns =
                static_cast<std::uint64_t>((double(utime + stime) * 1e9) / double(clk_tck));
            const char* lparen = std::strchr(buf, '(');
            if (lparen && rparen > lparen + 1) {
                const std::size_t len = std::min<std::size_t>(
                    static_cast<std::size_t>(rparen - lparen - 1), sizeof(row.name) - 1);
                std::memcpy(row.name, lparen + 1, len);
                row.name[len] = '\0';
            }
            if (row.name[0] == '\0') {
                std::snprintf(row.name, sizeof(row.name), "tid:%d", tid);
            }
            samples.push_back(row);
        }
        closedir(dir);
    }
    return samples;
}
#endif

struct AbRawSnapshot {
    std::chrono::steady_clock::time_point tp{};
    std::uint64_t tsc{0};
    std::uint64_t frames{0};
    std::uint64_t fg_frames{0};
    std::uint64_t fg_hudless{0};
    std::uint64_t fg_dispatches{0};
    std::uint64_t draws{0};
    std::uint64_t dispatches{0};
    std::uint64_t submits{0};
    std::uint64_t idle_ns{0};
    std::uint64_t gnm_wait_ns{0};
    std::uint64_t main_cpu_ns{0};
    std::uint64_t main_cpu_frames{0};
    std::uint64_t pacer_sleep_ns{0};
    std::uint64_t pacer_frames{0};
    std::uint64_t main_sync_wait_ns{0};
    std::uint64_t ll_sleep_ns{0};
    std::uint64_t present_ns{0};
    std::uint64_t swap_acq_ns{0};
    std::uint64_t swap_pres_ns{0};
    std::uint64_t sync_rec_ns{0};
    std::uint64_t host_copy_ns{0};
    std::uint64_t pipe_drains{0};
    std::uint64_t pipe_drain_cyc{0};
    std::uint64_t pipe_busy_cyc{0};
    std::uint64_t pipe_pkts{0};
    std::uint64_t pipe_tasks{0};
    std::uint64_t res_pkts{0};
    std::uint64_t res_busy_cyc{0};
    std::uint64_t res_wakes{0};
    std::uint64_t b_wait_res_cyc{0};
    std::uint64_t fpso_hits{0};
    std::uint64_t fpso_full{0};
    std::uint64_t faults{0};
    std::uint64_t eop{0};
    std::uint64_t native_buf_hits{0};
    std::uint64_t native_buf_misses{0};
    std::uint64_t native_tex_hits{0};
    std::uint64_t native_tex_misses{0};
    std::uint64_t native_stream_draws{0};
    std::uint64_t legacy_stream_draws{0};
    std::uint64_t desc_saved{0};
    std::uint64_t desc_total{0};
    std::uint64_t dont_care_passes{0};
    std::uint64_t total_render_passes{0};
    std::uint64_t async_comp_submits{0};
    std::uint64_t async_comp_busy_ns{0};
    std::uint64_t async_comp_vsm{0};
    std::uint64_t async_comp_bloom{0};
    std::uint64_t hw_busy_ns{0};
    std::uint64_t hw_gap_ns{0};
    std::uint64_t hw_inter_gap_ns{0};
    std::uint64_t hw_frames{0};
    std::array<std::uint64_t, BbStats::GpuCat_Count> hw_cat_ns{};
    std::array<std::uint64_t, BbStats::GpuSub_Count> hw_subcat_ns{};
    std::array<std::uint64_t, BbSections::Count> ca{};
    std::array<std::uint64_t, BbSections::Count> cb{};
    bool main_xray_ok{false};
    std::array<std::uint64_t, 5> main_xray_buckets{}; // 0=AdhocDraw,1=MoveMap,2=GfxLoc,3=Havok,4=Misc
#ifndef _WIN32
    std::vector<AbThreadCpuSample> thread_cpu{};
#endif
    Vulkan::ShadowMdiGlobalTelemetry shadow_mdi{};
    Vulkan::GbufMdiGlobalTelemetry gbuf_mdi{};
    Vulkan::BindlessRegistry::GlobalTelemetry bindless{};
    Vulkan::StaticMeshRegistry::GlobalTelemetry static_reg{};
    Vulkan::ClusteredLightsGlobalTelemetry clustered_lights{};
    Vulkan::GpuSkinningGlobalTelemetry gpu_skinning{};
};

AbRawSnapshot CaptureAbRawSnapshot() noexcept {
    AbRawSnapshot s{};
    s.tp = std::chrono::steady_clock::now();
    s.tsc = __rdtsc();
    s.frames = BbStats::frame_number.load(std::memory_order_relaxed);
    s.fg_frames = BbStats::fg_interpolated_frames.load(std::memory_order_relaxed);
    s.fg_hudless = BbStats::fg_hudless_frames.load(std::memory_order_relaxed);
    s.fg_dispatches = BbStats::fg_total_dispatches.load(std::memory_order_relaxed);
    s.draws = BbStats::draws.load(std::memory_order_relaxed);
    s.dispatches = BbStats::dispatches.load(std::memory_order_relaxed);
    s.submits = Vulkan::Scheduler::recorded_submissions.load(std::memory_order_relaxed);
    s.idle_ns = BbStats::gpu_idle_ns.load(std::memory_order_relaxed);
    s.gnm_wait_ns = BbStats::gnm_frame_wait_ns.load(std::memory_order_relaxed);
    s.main_cpu_ns = BbStats::main_cpu_busy_ns.load(std::memory_order_relaxed);
    s.main_cpu_frames = BbStats::main_cpu_frames.load(std::memory_order_relaxed);
    s.pacer_sleep_ns = BbStats::pacer_sleep_ns.load(std::memory_order_relaxed);
    s.pacer_frames = BbStats::pacer_frames.load(std::memory_order_relaxed);
    s.main_sync_wait_ns = BbStats::main_sync_wait_ns.load(std::memory_order_relaxed);
    s.ll_sleep_ns = BbStats::low_latency_sleep_ns.load(std::memory_order_relaxed);
    s.present_ns = BbStats::present_wait_ns.load(std::memory_order_relaxed);
    s.swap_acq_ns = BbStats::swapchain_acquire_wait_ns.load(std::memory_order_relaxed);
    s.swap_pres_ns = BbStats::swapchain_present_wait_ns.load(std::memory_order_relaxed);
    s.sync_rec_ns = BbStats::sync_recording_ns.load(std::memory_order_relaxed) +
                    BbStats::tick_wait_ns.load(std::memory_order_relaxed);
    s.host_copy_ns = BbStats::host_copies_wait_ns.load(std::memory_order_relaxed) +
                     BbStats::copy_threads_wait_ns.load(std::memory_order_relaxed);
    s.pipe_drains = BbSections::pipe_drains.load(std::memory_order_relaxed);
    s.pipe_drain_cyc = BbSections::pipe_drain_cycles.load(std::memory_order_relaxed);
    s.pipe_busy_cyc = BbSections::pipe_busy_cycles.load(std::memory_order_relaxed);
    s.pipe_pkts = BbSections::pipe_packets.load(std::memory_order_relaxed);
    s.pipe_tasks = BbSections::pipe_tasks.load(std::memory_order_relaxed);
    s.res_pkts = BbSections::resolve_packets.load(std::memory_order_relaxed);
    s.res_busy_cyc = BbSections::resolve_busy_cycles.load(std::memory_order_relaxed);
    s.res_wakes = BbSections::resolve_wakes.load(std::memory_order_relaxed);
    s.b_wait_res_cyc = BbSections::stage_b_wait_res_cycles.load(std::memory_order_relaxed);
    s.fpso_hits = BbSections::fast_pso_hits.load(std::memory_order_relaxed);
    s.fpso_full = BbSections::fast_pso_full.load(std::memory_order_relaxed);
    s.faults = BbStats::tracker_faults_total.load(std::memory_order_relaxed);
    s.eop = BbStats::legacy_eop_decoded.load(std::memory_order_relaxed);
    s.native_buf_hits = BbStats::native_buf_hits.load(std::memory_order_relaxed);
    s.native_buf_misses = BbStats::native_buf_misses.load(std::memory_order_relaxed);
    s.native_tex_hits = BbStats::native_tex_hits.load(std::memory_order_relaxed);
    s.native_tex_misses = BbStats::native_tex_misses.load(std::memory_order_relaxed);
    s.native_stream_draws = BbStats::native_stream_draws.load(std::memory_order_relaxed);
    s.legacy_stream_draws = BbStats::legacy_stream_draws.load(std::memory_order_relaxed);
    s.desc_saved = BbStats::desc_push_saved.load(std::memory_order_relaxed);
    s.desc_total = BbStats::desc_push_total.load(std::memory_order_relaxed);
    s.dont_care_passes = BbStats::dont_care_passes.load(std::memory_order_relaxed);
    s.total_render_passes = BbStats::total_render_passes.load(std::memory_order_relaxed);
    s.async_comp_submits = BbStats::async_compute_submits.load(std::memory_order_relaxed);
    s.async_comp_busy_ns = BbStats::async_compute_busy_ns.load(std::memory_order_relaxed);
    s.async_comp_vsm = BbStats::async_compute_vsm_waves.load(std::memory_order_relaxed);
    s.async_comp_bloom = BbStats::async_compute_bloom_waves.load(std::memory_order_relaxed);
    s.hw_busy_ns = BbStats::hw_gpu_busy_ns.load(std::memory_order_relaxed);
    s.hw_gap_ns = BbStats::hw_gpu_gap_ns.load(std::memory_order_relaxed);
    s.hw_inter_gap_ns = BbStats::hw_gpu_inter_gap_ns.load(std::memory_order_relaxed);
    s.hw_frames = BbStats::hw_gpu_frames.load(std::memory_order_relaxed);
    for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
        s.hw_cat_ns[c] = BbStats::hw_gpu_cat_ns[c].load(std::memory_order_relaxed);
    }
    for (std::size_t sc = 0; sc < BbStats::GpuSub_Count; ++sc) {
        s.hw_subcat_ns[sc] = BbStats::hw_gpu_subcat_ns[sc].load(std::memory_order_relaxed);
    }
    for (std::size_t i = 0; i < BbSections::Count; ++i) {
        s.ca[i] = BbSections::cycles_a[i].load(std::memory_order_relaxed);
        s.cb[i] = BbSections::cycles_b[i].load(std::memory_order_relaxed);
    }
    if (BbSections::main_xray.installed.load(std::memory_order_relaxed)) {
        s.main_xray_ok = true;
        const std::size_t gcnt = std::min<std::size_t>(
            BbSections::main_xray.group_count.load(std::memory_order_acquire),
            BbSections::MainXRay::MaxGroups);
        for (std::size_t g = 0; g < gcnt; ++g) {
            const std::uint64_t cyc =
                BbSections::main_xray.cycles_t0[g].load(std::memory_order_relaxed);
            if (cyc == 0u) {
                continue;
            }
            std::size_t bi = 4u;
            if (BbSections::main_xray.name_ready[g].load(std::memory_order_acquire)) {
                const char* nm = BbSections::main_xray.names[g];
                if (std::strcmp(nm, "AdhocDraw") == 0) {
                    bi = 0u;
                } else if (std::strcmp(nm, "MoveMapStep") == 0) {
                    bi = 1u;
                } else if (std::strcmp(nm, "GraphicsStep") == 0 ||
                           std::strcmp(nm, "LocationStep") == 0) {
                    bi = 2u;
                } else if (std::strncmp(nm, "Havok", 5) == 0) {
                    bi = 3u;
                }
            }
            s.main_xray_buckets[bi] += cyc;
        }
    }
#ifndef _WIN32
    s.thread_cpu = CaptureLinuxThreadCpuSamples();
#endif
    s.shadow_mdi = Vulkan::VkShadowMdiPass::SnapshotTelemetryGlobal();
    s.gbuf_mdi = Vulkan::VkGbufMdiPass::SnapshotTelemetryGlobal();
    s.bindless = Vulkan::BindlessRegistry::SnapshotTelemetryGlobal();
    s.static_reg = Vulkan::StaticMeshRegistry::SnapshotTelemetryGlobal();
    s.clustered_lights = Vulkan::VkClusteredLightPass::SnapshotTelemetryGlobal();
    s.gpu_skinning = Vulkan::VkGpuSkinningPass::SnapshotTelemetryGlobal();
    return s;
}

struct AbTelemetryBench {
    static constexpr std::uint32_t kWarmupFrames = 15u;
    static constexpr std::uint32_t kCaptureFrames = 120u;

    enum class State : int {
        Idle = 0,
        Warmup = 1,
        Capturing = 2,
        Done = 3,
    };

    std::atomic<bool> active{false};
    std::mutex mtx;
    State state{State::Idle};
    std::uint32_t warmup_done{0};
    std::uint32_t capture_done{0};
    std::uint32_t snapshot_seq{0};
    std::uint64_t last_seen_frame{0};
    AbRawSnapshot start{};
    double ms_sum{0.0};
    double ms_sq_sum{0.0};
    std::array<float, 256> ms_samples{};
    std::uint32_t ms_count{0};
    std::string session_file_path;
    std::string last_text;
};

AbTelemetryBench g_ab_bench{};

std::string FormatAbSnapshotReport(std::uint32_t snap_id, const AbRawSnapshot& a,
                                   const AbRawSnapshot& b, double ms_sum, double ms_sq_sum,
                                   const float* ms_samples, std::uint32_t ms_count,
                                   const HudBreakdown& h) {
    const auto d64 = [](std::uint64_t end_v, std::uint64_t start_v) noexcept -> std::uint64_t {
        return end_v >= start_v ? (end_v - start_v) : 0ULL;
    };
    const std::uint64_t df = std::max<std::uint64_t>(
        1ULL, static_cast<std::uint64_t>(static_cast<std::uint32_t>(b.frames) -
                                         static_cast<std::uint32_t>(a.frames)));
    const std::uint64_t d_fg = d64(b.fg_frames, a.fg_frames);
    const std::uint64_t disp_frames = df + d_fg;
    const double dt = std::max(1e-4, std::chrono::duration<double>(b.tp - a.tp).count());
    const double inv_f = 1.0 / double(df);
    const std::uint64_t dtsc = b.tsc > a.tsc ? (b.tsc - a.tsc) : 1ULL;
    const double cyc_per_ms = double(dtsc) / (dt * 1000.0);
    const auto cyc_to_ms = [&](std::uint64_t c) -> double {
        return cyc_per_ms > 0.0 ? (double(c) / cyc_per_ms) * inv_f : 0.0;
    };
    const auto ns_to_ms = [&](std::uint64_t ns) -> double {
        return (double(ns) * 1e-6) * inv_f;
    };

    const double fps = double(disp_frames) / dt;
    const double frame_ms = (dt * 1000.0) / double(disp_frames);
    double jitter_ms = 0.0;
    float p50_ms = 0.0f, p95_ms = 0.0f, p99_ms = 0.0f, max_ms = 0.0f;
    if (ms_count > 1u) {
        const double mean_p = ms_sum / double(ms_count);
        const double var_p = std::max(0.0, (ms_sq_sum / double(ms_count)) - mean_p * mean_p);
        jitter_ms = std::sqrt(var_p);
    }
    if (ms_count > 0u) {
        std::vector<float> sorted(ms_samples, ms_samples + ms_count);
        std::sort(sorted.begin(), sorted.end());
        p50_ms = sorted[ms_count / 2u];
        p95_ms = sorted[(ms_count * 95u) / 100u];
        p99_ms = sorted[(ms_count * 99u) / 100u];
        max_ms = sorted[ms_count - 1u];
    }

    const double draws_pf = double(d64(b.draws, a.draws)) * inv_f;
    const double disps_pf = double(d64(b.dispatches, a.dispatches)) * inv_f;
    const double submits_pf = double(d64(b.submits, a.submits)) * inv_f;

    std::array<std::uint64_t, BbSections::Count> dca{}, dcb{};
    for (std::size_t i = 0; i < BbSections::Count; ++i) {
        dca[i] = d64(b.ca[i], a.ca[i]);
        dcb[i] = d64(b.cb[i], a.cb[i]);
    }

    // CPU 1 Game Engine
    const double idle_a_ms = ns_to_ms(d64(b.idle_ns, a.idle_ns));
    const double raw_gnm_wait_ms = ns_to_ms(d64(b.gnm_wait_ns, a.gnm_wait_ns));
    const std::uint64_t d_main_cpu_f = d64(b.main_cpu_frames, a.main_cpu_frames);
    double c1_work_ms = idle_a_ms;
    double c1_gnm_ms = std::min(raw_gnm_wait_ms, frame_ms);
    if (d_main_cpu_f > 0u) {
        const double raw_m = (double(d64(b.main_cpu_ns, a.main_cpu_ns)) * 1e-6) / double(d_main_cpu_f);
        c1_work_ms = std::clamp(raw_m, 0.02, std::max(0.02, frame_ms));
        c1_gnm_ms = std::min(raw_gnm_wait_ms, std::max(0.0, frame_ms - c1_work_ms));
    }
    const int cap_limit = BbFrameRate::EffectiveLimit();
    const std::uint64_t d_pacer_f = d64(b.pacer_frames, a.pacer_frames);
    double c1_cap_ms = 0.0, c1_ll_ms = 0.0, c1_sync_ms = 0.0;
    if (d_pacer_f > 0u) {
        const double max_non_cpu = std::max(0.0, frame_ms - c1_work_ms - c1_gnm_ms);
        const double meas_pace =
            (double(d64(b.pacer_sleep_ns, a.pacer_sleep_ns)) * 1e-6) / double(d_pacer_f);
        const double meas_ll =
            (double(d64(b.ll_sleep_ns, a.ll_sleep_ns)) * 1e-6) / double(d_pacer_f);
        c1_cap_ms = cap_limit > 0 ? std::clamp(meas_pace, 0.0, max_non_cpu) : 0.0;
        c1_ll_ms = std::clamp(meas_ll, 0.0, std::max(0.0, max_non_cpu - c1_cap_ms));
        const double raw_sync =
            d_main_cpu_f > 0u
                ? ((double(d64(b.main_sync_wait_ns, a.main_sync_wait_ns)) * 1e-6) /
                   double(d_main_cpu_f))
                : 0.0;
        c1_sync_ms = std::clamp(raw_sync - c1_gnm_ms, 0.0,
                                std::max(0.0, max_non_cpu - c1_cap_ms - c1_ll_ms));
    }
    const double c1_adhoc = b.main_xray_ok ? cyc_to_ms(d64(b.main_xray_buckets[0], a.main_xray_buckets[0])) : 0.0;
    const double c1_movemap = b.main_xray_ok ? cyc_to_ms(d64(b.main_xray_buckets[1], a.main_xray_buckets[1])) : 0.0;
    const double c1_gfxloc = b.main_xray_ok ? cyc_to_ms(d64(b.main_xray_buckets[2], a.main_xray_buckets[2])) : 0.0;
    const double c1_havok = b.main_xray_ok ? cyc_to_ms(d64(b.main_xray_buckets[3], a.main_xray_buckets[3])) : 0.0;
    const double c1_misc = b.main_xray_ok ? cyc_to_ms(d64(b.main_xray_buckets[4], a.main_xray_buckets[4])) : 0.0;

    // CPU 2 & CPU 3 + PipeXRay (exact parity with UpdateHudBreakdown)
    const double gpu_present_ms = ns_to_ms(d64(b.present_ns, a.present_ns));
    const double raw_sync_rec_ms = ns_to_ms(d64(b.sync_rec_ns, a.sync_rec_ns));
    const double sync_rec_ms = std::max(0.0, raw_sync_rec_ms - gpu_present_ms);
    const double host_copy_ms = ns_to_ms(d64(b.host_copy_ns, a.host_copy_ns));
    const double present_sync_ms = gpu_present_ms + sync_rec_ms + host_copy_ms;
    const double swap_acq_ms = ns_to_ms(d64(b.swap_acq_ns, a.swap_acq_ns));
    const double swap_pres_ms = ns_to_ms(d64(b.swap_pres_ns, a.swap_pres_ns));

    const double a_decode_ms = cyc_to_ms(dca[BbSections::ADecode]);
    const double a_ring_ms = cyc_to_ms(dca[BbSections::ARing]);
    const double a_drain_ms = cyc_to_ms(d64(b.pipe_drain_cyc, a.pipe_drain_cyc));
    const double a_flush_ms = cyc_to_ms(dca[BbSections::Flush]);
    const double a_pm4_ms = std::max(0.0, a_decode_ms - a_ring_ms);
    const double a_total_ms = a_pm4_ms + a_ring_ms + a_drain_ms;

    const double raw_b_total_ms = cyc_to_ms(d64(b.pipe_busy_cyc, a.pipe_busy_cyc));
    const double b_total_ms = std::max(0.0, raw_b_total_ms - gpu_present_ms);
    const double b_vram_ms = cyc_to_ms(dcb[BbSections::ObtainVram]);
    double b_bind_buf_ms = cyc_to_ms(dcb[BbSections::BindBuffers]);
    double b_vtx_idx_ms =
        cyc_to_ms(dcb[BbSections::ResolveVertexBuffers] + dcb[BbSections::ResolveIndexBuffer]);
    double b_bind_tex_ms = cyc_to_ms(dcb[BbSections::BindTextures]);
    double b_pipe_bind_ms = cyc_to_ms(dcb[BbSections::PipelineBind]);
    double b_prep_state_ms = cyc_to_ms(dcb[BbSections::PrepareRenderState]);
    double b_begin_rp_ms = cyc_to_ms(dcb[BbSections::BeginRendering]);
    double b_emit_vtx_ms = cyc_to_ms(dcb[BbSections::EmitVertexBuffers]);
    double b_dyn_state_ms = cyc_to_ms(dcb[BbSections::UpdateDynamicState]);
    double b_kick_ms = cyc_to_ms(dcb[BbSections::Kick]);
    double b_motion_hle_ms =
        cyc_to_ms(dcb[BbSections::Motion] + dcb[BbSections::Preupload] +
                  dcb[BbSections::DispatchRecord]);
    const double b_buffers_ms = b_bind_buf_ms + b_vtx_idx_ms + b_vram_ms;
    const double b_tex_desc_ms = b_bind_tex_ms + b_pipe_bind_ms;
    const double b_state_pass_ms = b_prep_state_ms + b_begin_rp_ms + b_emit_vtx_ms +
                                   b_dyn_state_ms + b_kick_ms + b_motion_hle_ms;
    const double b_tasks_ms = std::max(0.0, cyc_to_ms(dcb[BbSections::Task]) - gpu_present_ms);
    const double b_packet_misc_ms = std::max(
        0.0, b_total_ms - (b_buffers_ms + b_tex_desc_ms + b_state_pass_ms + b_tasks_ms));

    const double pipe_pkts_pf = double(d64(b.pipe_pkts, a.pipe_pkts)) * inv_f;
    const double pipe_tasks_pf = double(d64(b.pipe_tasks, a.pipe_tasks)) * inv_f;
    const double res_pkts_pf = double(d64(b.res_pkts, a.res_pkts)) * inv_f;
    const double res_busy_ms = cyc_to_ms(d64(b.res_busy_cyc, a.res_busy_cyc));
    const double b_wait_res_ms = cyc_to_ms(d64(b.b_wait_res_cyc, a.b_wait_res_cyc));
    const double b_draw_rec_ms = cyc_to_ms(dcb[BbSections::DrawRecord]);
    const double b_disp_rec_ms = cyc_to_ms(dcb[BbSections::DispatchRecord]);
    const double b_packet_ms = std::max(0.0, cyc_to_ms(dcb[BbSections::Packet]) - gpu_present_ms);
    const double b_unpack_ms =
        std::max(0.0, b_packet_ms - b_draw_rec_ms - b_tasks_ms - b_disp_rec_ms);
    double b_draw_misc_ms =
        std::max(0.0, b_draw_rec_ms - (b_buffers_ms + b_tex_desc_ms + b_state_pass_ms));

    const double a_tasks_ms = std::max(0.0, cyc_to_ms(dca[BbSections::Task]) - gpu_present_ms);
    const double a_sync_base_ms = a_flush_ms + a_tasks_ms + a_drain_ms;
    const double a_draw_ms = cyc_to_ms(dca[BbSections::ADraw]);
    const double a_pipeline_ms = cyc_to_ms(dca[BbSections::APipeline]);
    const double a_postdraw_ms = cyc_to_ms(dca[BbSections::APostDraw]);
    const std::uint64_t dfh = d64(b.fpso_hits, a.fpso_hits);
    const std::uint64_t dff = d64(b.fpso_full, a.fpso_full);
    const double fpso_pct = (dfh + dff) > 0u ? (100.0 * double(dfh) / double(dfh + dff)) : 100.0;
    const double fpso_full_pf = double(dff) * inv_f;

    const bool a_pipelined = (b_total_ms >= 0.02);
    double a_2a = 0.0, a_2b = 0.0, a_2c = 0.0, a_2d = 0.0, a_2e = 0.0;
    if (a_pipelined) {
        const double a_post_only = std::max(0.0, a_postdraw_ms - a_ring_ms);
        const double a_draw_misc = std::max(0.0, a_draw_ms - a_pipeline_ms - a_postdraw_ms);
        a_2b = a_pipeline_ms;
        a_2c = a_post_only;
        a_2d = a_ring_ms;
        a_2e = a_draw_misc + a_sync_base_ms;
        a_2a = std::max(0.0, a_total_ms - (a_2b + a_2c + a_2d + a_2e));
    } else {
        const double a_buf_only = cyc_to_ms(dca[BbSections::BindBuffers] +
                                            dca[BbSections::ResolveVertexBuffers] +
                                            dca[BbSections::ResolveIndexBuffer]);
        a_2b = a_buf_only + a_ring_ms;
        a_2c = cyc_to_ms(dca[BbSections::BindTextures] + dca[BbSections::PipelineBind]);
        const double a_dd = cyc_to_ms(dca[BbSections::DrawRecord] + dca[BbSections::DispatchRecord]);
        a_2d = std::max(0.0, a_dd - (a_buf_only + a_2c));
        a_2e = a_sync_base_ms;
        a_2a = std::max(0.0, a_total_ms - (a_2b + a_2c + a_2d + a_2e));
        b_bind_buf_ms = cyc_to_ms(dca[BbSections::BindBuffers]);
        b_vtx_idx_ms =
            cyc_to_ms(dca[BbSections::ResolveVertexBuffers] + dca[BbSections::ResolveIndexBuffer]);
        b_bind_tex_ms = cyc_to_ms(dca[BbSections::BindTextures]);
        b_pipe_bind_ms = cyc_to_ms(dca[BbSections::PipelineBind]);
        b_prep_state_ms = cyc_to_ms(dca[BbSections::PrepareRenderState]);
        b_begin_rp_ms = cyc_to_ms(dca[BbSections::BeginRendering]);
        b_emit_vtx_ms = cyc_to_ms(dca[BbSections::EmitVertexBuffers]);
        b_dyn_state_ms = cyc_to_ms(dca[BbSections::UpdateDynamicState]);
        b_kick_ms = cyc_to_ms(dca[BbSections::Kick]);
        b_motion_hle_ms = cyc_to_ms(dca[BbSections::Motion] + dca[BbSections::Preupload] +
                                    dca[BbSections::DispatchRecord]);
        const double u_sum = b_prep_state_ms + b_begin_rp_ms + b_emit_vtx_ms + b_dyn_state_ms +
                             b_kick_ms + b_motion_hle_ms;
        b_draw_misc_ms = std::max(0.0, cyc_to_ms(dca[BbSections::DrawRecord]) -
                                           (a_buf_only + a_2c + u_sum));
    }

    // GPU HW Timestamps
    const std::uint64_t d_hw_f = d64(b.hw_frames, a.hw_frames);
    const double inv_hw = d_hw_f > 0u ? (1.0 / double(d_hw_f)) : 0.0;
    const double gpu_busy = double(d64(b.hw_busy_ns, a.hw_busy_ns)) * 1e-6 * inv_hw;
    const double gpu_gap = double(d64(b.hw_gap_ns, a.hw_gap_ns)) * 1e-6 * inv_hw;
    const double gpu_inter = double(d64(b.hw_inter_gap_ns, a.hw_inter_gap_ns)) * 1e-6 * inv_hw;
    std::array<double, BbStats::GpuCat_Count> cat{};
    for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
        cat[c] = double(d64(b.hw_cat_ns[c], a.hw_cat_ns[c])) * 1e-6 * inv_hw;
    }
    std::array<double, BbStats::GpuSub_Count> sub{};
    for (std::size_t sc = 0; sc < BbStats::GpuSub_Count; ++sc) {
        sub[sc] = double(d64(b.hw_subcat_ns[sc], a.hw_subcat_ns[sc])) * 1e-6 * inv_hw;
    }

    // Mode line metadata
    const auto& cfg = BbSettings::Get();
    const auto out_dim = BbSettings::CurrentOutput();
    const auto sh_mode = Vulkan::GetShadowMdiMode();
    const bool sh_force = cfg.dbg_shadow_mdi_force_legacy.load(std::memory_order_relaxed);
    const bool sh_bisect =
        BbUnifiedBisect::IsAllEverythingActive(cfg) ||
        (cfg.dbg_draw_bisect.load(std::memory_order_relaxed) &&
         cfg.dbg_draw_filter.load(std::memory_order_relaxed) == BbUnifiedBisect::kFilterShadowPasses &&
         cfg.dbg_draw_force_legacy_shadows.load(std::memory_order_relaxed));
    const char* sh_str =
        sh_mode == Vulkan::ShadowMdiMode::Off ? "OFF(env=0)"
        : sh_mode == Vulkan::ShadowMdiMode::DryRunAudit ? "AUDIT(env=2)"
        : sh_force ? "OFF(ForceLegacy)"
        : sh_bisect ? "OFF(BisectLegacy)"
                    : "ON";
    const auto gb_mode = Vulkan::GetGbufMdiMode();
    const bool gb_force = cfg.dbg_gbuf_mdi_force_legacy.load(std::memory_order_relaxed);
    const bool gb_blocked = Vulkan::StaticMeshRegistry::IsGbufMotionOrProxyBlockedGlobal() ||
                            !Vulkan::BindlessRegistry::IsAvailableGlobal();
    const bool gb_hiz_env = Vulkan::GetGbufHiZEnvEnabled();
    const bool gb_hiz_cfg = cfg.dbg_gbuf_mdi_hiz_enable.load(std::memory_order_relaxed);
    const bool gb_lod_env = Vulkan::GetGbufLodEnvEnabled();
    const bool gb_lod_cfg = cfg.dbg_gbuf_mdi_gpu_lod_enable.load(std::memory_order_relaxed);
    const bool gb_dp_locked_off = Vulkan::GetGbufDepthPrepassEnvLockedOff();
    const bool gb_dp_force_off =
        cfg.dbg_gbuf_mdi_depth_prepass_force_off.load(std::memory_order_relaxed);
    const char* gb_str =
        gb_mode == Vulkan::GbufMdiMode::Off ? "OFF(env=0)"
        : gb_mode == Vulkan::GbufMdiMode::DryRunAudit ? "AUDIT(env=2)"
        : gb_force ? "OFF(ForceLegacy)"
        : gb_blocked ? "OFF(Target/Bindless)"
                     : "ON";
    const char* hiz_str =
        !gb_hiz_env ? "OFF(env=0)"
        : gb_force ? "OFF(GbufLegacy)"
        : !gb_hiz_cfg ? "OFF(ForceLegacy)"
                      : "ON";
    const char* lod_str =
        !gb_lod_env ? "OFF(env=0)"
        : (gb_force && sh_force) ? "OFF(MdiLegacy)"
        : !gb_lod_cfg ? "OFF(ForceLegacy)"
                      : "ON";
    const char* dp_str =
        gb_dp_locked_off ? "OFF(env=0)"
        : gb_force ? "OFF(GbufLegacy)"
        : gb_dp_force_off ? "OFF(Default)"
                          : "ON";
    const char* bl_str =
        !b.bindless.available ? "OFF"
        : (b.bindless.mode == Vulkan::BindlessMode::Active ? "ON" : "AUDIT");
    const auto cl_mode = b.clustered_lights.mode;
    const bool cl_force = cfg.dbg_clustered_lights_force_legacy.load(std::memory_order_relaxed);
    const char* cl_str =
        cl_mode == Vulkan::ClusteredLightsMode::Off ? "OFF(env=0)"
        : cl_mode == Vulkan::ClusteredLightsMode::Audit ? "AUDIT(env=2)"
        : cl_force ? "OFF(ForceLegacy)"
        : b.clustered_lights.recent_overflow ? "OFF(Overflow)"
                                             : "ON";
    const auto skin_mode = b.gpu_skinning.mode;
    const bool skin_force = cfg.dbg_gpu_skinning_force_legacy.load(std::memory_order_relaxed);
    const char* skin_str =
        skin_mode == Vulkan::GpuSkinningMode::Off ? "OFF(env=0)"
        : skin_mode == Vulkan::GpuSkinningMode::Audit ? "AUDIT(env=2)"
        : skin_force ? "OFF(ForceLegacy)"
                     : "ON";
    const auto skin_gb_mode = b.gpu_skinning.gbuf_mode;
    const bool skin_gb_force = cfg.dbg_skin_gbuf_force_legacy.load(std::memory_order_relaxed);
    const char* skin_gb_str =
        (skin_mode == Vulkan::GpuSkinningMode::Off ||
         skin_gb_mode == Vulkan::GpuSkinGbufMode::Off) ? "OFF(env=0)"
        : (skin_mode == Vulkan::GpuSkinningMode::Audit ||
           skin_gb_mode == Vulkan::GpuSkinGbufMode::Audit) ? "AUDIT(env=2)"
        : skin_force ? "OFF(SkinLegacy)"
        : skin_gb_force ? "OFF(ForceLegacy)"
                        : "ON";
    const bool skin_vel_env = Vulkan::IsGpuSkinVelEnvEnabledGlobal();
    const bool skin_vel_force = cfg.dbg_skin_vel_force_legacy.load(std::memory_order_relaxed);
    const char* skin_vel_str =
        (skin_mode == Vulkan::GpuSkinningMode::Off || !skin_vel_env) ? "OFF(env=0)"
        : (skin_mode == Vulkan::GpuSkinningMode::Audit) ? "AUDIT(env=2)"
        : !BbSettings::NativePostFxActive() ? "OFF(Yebis2)"
        : skin_force ? "OFF(SkinLegacy)"
        : skin_vel_force ? "OFF(ForceLegacy)"
                         : "ON";
    const int legacy_toggle_cnt =
        (sh_force ? 1 : 0) + (gb_force ? 1 : 0) + (cl_force ? 1 : 0) + (skin_force ? 1 : 0) +
        (skin_gb_force ? 1 : 0) + (skin_vel_force ? 1 : 0) + (!gb_hiz_cfg ? 1 : 0) +
        (!gb_lod_cfg ? 1 : 0);
    const char* freeze_str = BbCheats::IsWorldFreezeAbLive() ? "ON" : "OFF";
    static constexpr const char* kSqNames[5] = {"Off", "Low", "Default", "High", "Ultra"};
    const int sq_idx = std::clamp(cfg.shadow_quality.load(std::memory_order_relaxed), 0, 4);
    const char* dyn_sh_name =
        BbSettings::DynamicShadowsModeLogName(BbSettings::EffectiveDynamicShadowsMode());
    const std::string up_label = BbSysInfo::FormatActiveUpscalerLabel();
    const std::string loc_label = BbGuestHooks::CurrentLocationLabel();
    const std::string loc_pose = BbGuestHooks::CurrentLocationTelemetrySuffix();
    const bool ns_on = bb_native_stream::Enabled();
    const std::string stamp_iso = FormatAbTimestamp(true);

    // Extra F9 / 15s-HUD metrics computed over the exact 120f window
    const double base_fps = double(df) / dt;
    const double base_frame_ms = (dt * 1000.0) / double(df);
    const double low1_fps = p99_ms > 0.05f ? (1000.0 / double(p99_ms)) : 0.0;
    const double cpu_sum_ms = c1_work_ms + a_total_ms + b_total_ms;
    const double gpu_busy_pct =
        base_frame_ms > 0.05 ? std::clamp(100.0 * gpu_busy / base_frame_ms, 0.0, 100.0) : 0.0;
    const double b_busy_pct =
        base_frame_ms > 0.05 ? std::clamp(100.0 * b_total_ms / base_frame_ms, 0.0, 100.0) : 0.0;
    const double pipe_drains_pf = double(d64(b.pipe_drains, a.pipe_drains)) * inv_f;
    const double res_wakes_pf = double(d64(b.res_wakes, a.res_wakes)) * inv_f;
    const double faults_ps = double(d64(b.faults, a.faults)) / dt;
    const double eop_pf = double(d64(b.eop, a.eop)) * inv_f;
    const std::uint64_t dh = d64(b.native_buf_hits, a.native_buf_hits);
    const std::uint64_t dm = d64(b.native_buf_misses, a.native_buf_misses);
    const double nat_buf_pct = (dh + dm) > 0u ? (100.0 * double(dh) / double(dh + dm)) : 0.0;
    const std::uint64_t dth = d64(b.native_tex_hits, a.native_tex_hits);
    const std::uint64_t dtm = d64(b.native_tex_misses, a.native_tex_misses);
    const double nat_tex_pct = (dth + dtm) > 0u ? (100.0 * double(dth) / double(dth + dtm)) : 0.0;
    const std::uint64_t dns = d64(b.native_stream_draws, a.native_stream_draws);
    const std::uint64_t dls = d64(b.legacy_stream_draws, a.legacy_stream_draws);
    const double nat_strm_pct = (dns + dls) > 0u ? (100.0 * double(dns) / double(dns + dls)) : 0.0;
    const std::uint64_t dds = d64(b.desc_saved, a.desc_saved);
    const std::uint64_t ddt = d64(b.desc_total, a.desc_total);
    const double desc_saved_pct = ddt > 0u ? (100.0 * double(dds) / double(ddt)) : 0.0;
    const std::uint64_t d_dc = d64(b.dont_care_passes, a.dont_care_passes);
    const std::uint64_t d_rp = d64(b.total_render_passes, a.total_render_passes);
    const double ac_busy_ms = ns_to_ms(d64(b.async_comp_busy_ns, a.async_comp_busy_ns));
    const double ac_sub_pf = double(d64(b.async_comp_submits, a.async_comp_submits)) * inv_f;
    const std::uint64_t d_ac_vsm = d64(b.async_comp_vsm, a.async_comp_vsm);
    const std::uint64_t d_ac_bloom = d64(b.async_comp_bloom, a.async_comp_bloom);

    const double a_fpso_sig_ms = cyc_to_ms(dca[BbSections::AFpsoSig]);
    const double a_fpso_flat_ms = cyc_to_ms(dca[BbSections::AFpsoFlat]);
    const double a_fpso_match_ms = cyc_to_ms(dca[BbSections::AFpsoMatch]);
    const double a_cull_batch_ms = cyc_to_ms(dca[BbSections::ACullBatch]);
    const double a_cull_micro_ms = cyc_to_ms(dca[BbSections::ACullMicro]);
    const double a_cull_vsm_ms = cyc_to_ms(dca[BbSections::ACullVsm]);
    const double a_cull_light_ms = cyc_to_ms(dca[BbSections::ACullLight]);
    const double a_cull_vel_ms = cyc_to_ms(dca[BbSections::ACullVel]);
    const double a_cull_vfx_ms = cyc_to_ms(dca[BbSections::ACullVfx]);
    const double b_occ_sort_ms =
        cyc_to_ms(a_pipelined ? dcb[BbSections::BOccSort] : dca[BbSections::BOccSort]);
    const double b_draw_emit_ms =
        cyc_to_ms(a_pipelined ? dcb[BbSections::BDrawEmit] : dca[BbSections::BDrawEmit]);

    // Bottleneck verdict over the 120f window (mirrors F9 LIMIT logic)
    const char* limit_name = "GPU";
    double limit_ms = gpu_busy;
    if (cap_limit > 0 && c1_cap_ms >= 0.40) {
        limit_name = "FPS Cap";
        limit_ms = base_frame_ms;
    } else {
        struct Cand { const char* name; double ms; };
        const Cand cands[] = {
            {"GPU", gpu_busy},
            {"CPU 1 (Game Engine)", c1_work_ms},
            {a_pipelined ? (ns_on ? "CPU 2 (Native Stream)" : "CPU 2 (Stage A)")
                         : "CPU 2 (Unified)", a_total_ms},
            {ns_on ? "CPU 3 (Vulkan Record)" : "CPU 3 (Stage B)", b_total_ms},
        };
        limit_name = cands[0].name;
        limit_ms = cands[0].ms;
        for (const auto& c : cands) {
            if (c.ms > limit_ms) {
                limit_name = c.name;
                limit_ms = c.ms;
            }
        }
    }

    char fg_str[64] = "";
    if (d_fg > 0u) {
        const int fg_mult = std::clamp(BbStats::fg_multiplier.load(std::memory_order_relaxed), 2, 4);
        const int fg_be = BbStats::fg_backend.load(std::memory_order_relaxed);
        const std::uint64_t d_fgh = d64(b.fg_hudless, a.fg_hudless);
        const std::uint64_t d_fgd = d64(b.fg_dispatches, a.fg_dispatches);
        const double hudless_pct = d_fgd > 0u ? (100.0 * double(d_fgh) / double(d_fgd)) : 0.0;
        std::snprintf(fg_str, sizeof(fg_str), " | FG=%s %dx (Base %.1f FPS, HUDless %.0f%%)",
                      fg_be == 2 ? "DLSS" : "FSR3", fg_mult, base_fps, hudless_pct);
    } else if (const int fg_eff = BbSettings::EffectiveFrameGen();
               fg_eff != BbSettings::FrameGenOff) {
        std::snprintf(fg_str, sizeof(fg_str), " | FG=%s(idle)",
                      BbSettings::IsDlssFrameGen(fg_eff) ? "DLSS" : "FSR3");
    }
    char ll_str[48] = "";
    {
        const int ll_b = cfg.low_latency_backend.load(std::memory_order_relaxed);
        const int ll_m = Vulkan::LowLatency::EffectiveMode(
            ll_b, cfg.low_latency.load(std::memory_order_relaxed));
        const std::uint32_t pc_us = BbStats::reflex_pc_latency_us.load(std::memory_order_relaxed);
        if (ll_b == BbSettings::LowLatencyBackendNvReflex) {
            const char* m_str = ll_m == BbSettings::LowLatencyBoost ? "+Boost"
                                : (ll_m == BbSettings::LowLatencyOn ? "On" : "Off");
            if (ll_m != BbSettings::LowLatencyOff && pc_us > 0u) {
                std::snprintf(ll_str, sizeof(ll_str), " | Reflex=%s (%.1fms PC)", m_str,
                              double(pc_us) / 1000.0);
            } else {
                std::snprintf(ll_str, sizeof(ll_str), " | Reflex=%s", m_str);
            }
        } else if (ll_b == BbSettings::LowLatencyBackendAmdAntiLag) {
            std::snprintf(ll_str, sizeof(ll_str), " | AntiLag2=%s",
                          ll_m != BbSettings::LowLatencyOff ? "On" : "Off");
        }
    }

    std::string out;
    out.reserve(6144u);
    AppendLogFmt(
        out,
        "\n=== [AB-SNAPSHOT #%u BEGIN] (%s) ===\n"
        "Mode (%d/8 Legacy): ShadowMDI=%s | GbufMDI=%s | GbufHiZ=%s | GbufLOD=%s | DepthPrePass=%s | "
        "Bindless=%s | ClusteredLights=%s | GpuSkinning=%s | SkinGbuf=%s | SkinVel=%s | WorldFreeze=%s\n"
        "Scene: ShadowQuality=%s/%s | Res=%dx%d->%dx%d | Cap=%d | Up=%s (%s)%s%s | Loc=%s%s\n"
        "Perf (%lluf / %.2fs): FPS=%.1f (%.2f ms/f, 1%%Low=%.1f, Jit=%.2f ms, "
        "p50=%.2f p95=%.2f p99=%.2f max=%.2f) | Draws/f=%.1f | Disp/f=%.1f | Subm/f=%.1f\n"
        "Summary: LIMIT=%s (%.2f ms) | CPU_Sum(1+2+3)=%.2f ms | HW_GPU_Busy=%.2f ms (%.0f%% of frame)\n"
        "RHI Health (120f): Faults=%.1f/s | EoP=%.1f/f | PipeDrains=%.1f/f | B-Busy=%.0f%% | "
        "NatBuf=%.1f%% | NatTex=%.1f%% | NatStrm=%.1f%% | DescSaved=%.1f%% | DontCare=%llu/%llu | "
        "AsyncComp=%.2f ms (Sub=%.1f/f, VSM=+%llu, Bloom=+%llu)\n"
        "CPU 1 Game Engine: Work %.2f ms (AdhocDraw %.2f | MoveMap %.2f | GfxLoc %.2f | Havok %.2f | Misc %.2f) | "
        "ThreadSync %.2f | FpsCapSleep %.2f | LLSleep %.2f | GnmWait %.2f ms\n"
        "%s: Total %.2f ms -> [%s %.2f | %s %.2f | %s %.2f | %s %.2f | %s %.2f]\n"
        "%s: Total %.2f ms -> [3a.Buffers %.2f | 3b.Tex+Desc %.2f | 3c.Pass+Draw+Disp %.2f | 3d.Tasks %.2f | %s %.2f]\n"
        "PipeXRay/f: Pkts %.0f (Tasks %.0f, Resolve %.0f / %.2f ms, ResWakes %.0f, B_WaitRes %.2f ms) | "
        "FastPSO %.1f%% (full %.0f/f, Sig %.2f Flat %.2f Match %.2f) | "
        "A_Cull[Tot %.2f Micro %.2f Vsm %.2f Light %.2f Vel %.2f Vfx %.2f] | "
        "B_Sub[Unpack %.2f DrawMisc %.2f (OccSort %.2f DrawEmit %.2f) BindBuf %.2f VtxIdx %.2f "
        "BindTex %.2f PipeBind %.2f PrepSt %.2f BeginRP %.2f EmitVtx %.2f DynSt %.2f Kick %.2f Mot %.2f]\n",
        snap_id, stamp_iso.c_str(),
        legacy_toggle_cnt, sh_str, gb_str, hiz_str, lod_str, dp_str, bl_str, cl_str, skin_str,
        skin_gb_str, skin_vel_str, freeze_str,
        kSqNames[sq_idx], dyn_sh_name,
        cfg.active_render_width.load(std::memory_order_relaxed),
        cfg.active_render_height.load(std::memory_order_relaxed),
        out_dim.width, out_dim.height, cap_limit,
        up_label.c_str(), BbSettings::PresetName(BbSettings::RenderPreset()),
        fg_str, ll_str, loc_label.c_str(), loc_pose.c_str(),
        static_cast<unsigned long long>(df), dt, fps, frame_ms, low1_fps, jitter_ms,
        p50_ms, p95_ms, p99_ms, max_ms, draws_pf, disps_pf, submits_pf,
        limit_name, limit_ms, cpu_sum_ms, gpu_busy, gpu_busy_pct,
        faults_ps, eop_pf, pipe_drains_pf, b_busy_pct, nat_buf_pct, nat_tex_pct, nat_strm_pct,
        desc_saved_pct, static_cast<unsigned long long>(d_dc),
        static_cast<unsigned long long>(d_rp), ac_busy_ms, ac_sub_pf,
        static_cast<unsigned long long>(d_ac_vsm), static_cast<unsigned long long>(d_ac_bloom),
        c1_work_ms, c1_adhoc, c1_movemap, c1_gfxloc, c1_havok, c1_misc,
        c1_sync_ms, c1_cap_ms, c1_ll_ms, c1_gnm_ms,
        a_pipelined ? (ns_on ? "CPU 2 Native Stream" : "CPU 2 Stage A")
                    : (ns_on ? "CPU 2 Native Vulkan (Unified)" : "CPU 2 DirectVk (Unified)"),
        a_total_ms,
        a_pipelined ? (ns_on ? "2a.CmdStream" : "2a.PM4+Regs") : "2a.Cmd+Cull+PSO", a_2a,
        a_pipelined ? (ns_on ? "2b.DirectPso" : "2b.FastPSO") : "2b.Buf+Vtx+Ring", a_2b,
        a_pipelined ? (ns_on ? "2c.StreamPack" : "2c.PostDraw") : "2c.Tex+PushDesc", a_2c,
        a_pipelined ? "2d.Ring" : "2d.Pass+State+Draw", a_2d,
        a_pipelined ? (ns_on ? "2e.Cull+Sync" : "2e.Misc+Sync") : "2e.Submit+Sync", a_2e,
        ns_on ? "CPU 3 Vulkan Record" : "CPU 3 Stage B",
        b_total_ms, b_buffers_ms, b_tex_desc_ms, b_state_pass_ms, b_tasks_ms,
        ns_on ? "3e.UI+Bridge" : "3e.Packet+Regs", b_packet_misc_ms,
        pipe_pkts_pf, pipe_tasks_pf, res_pkts_pf, res_busy_ms, res_wakes_pf, b_wait_res_ms,
        fpso_pct, fpso_full_pf, a_fpso_sig_ms, a_fpso_flat_ms, a_fpso_match_ms,
        a_cull_batch_ms, a_cull_micro_ms, a_cull_vsm_ms, a_cull_light_ms, a_cull_vel_ms,
        a_cull_vfx_ms,
        b_unpack_ms, b_draw_misc_ms, b_occ_sort_ms, b_draw_emit_ms, b_bind_buf_ms, b_vtx_idx_ms,
        b_bind_tex_ms, b_pipe_bind_ms, b_prep_state_ms, b_begin_rp_ms, b_emit_vtx_ms,
        b_dyn_state_ms, b_kick_ms, b_motion_hle_ms);

#ifndef _WIN32
    // Exact per-thread OS CPU time over this exact 120f window (matches SampleThreadCpu)
    if (!a.thread_cpu.empty() && !b.thread_cpu.empty()) {
        struct TRow {
            double ms;
            const char* name;
        };
        std::vector<TRow> trows;
        trows.reserve(b.thread_cpu.size());
        double all_ms = 0.0;
        for (const auto& cur : b.thread_cpu) {
            std::uint64_t prev_ns = 0u;
            bool found = false;
            for (const auto& prv : a.thread_cpu) {
                if (prv.tid == cur.tid) {
                    prev_ns = prv.runtime_ns;
                    found = true;
                    break;
                }
            }
            if (!found || cur.runtime_ns <= prev_ns) {
                continue;
            }
            const double ms = (double(cur.runtime_ns - prev_ns) * 1e-6) * inv_f;
            if (ms < 0.005) {
                continue;
            }
            all_ms += ms;
            trows.push_back({ms, cur.name});
        }
        std::sort(trows.begin(), trows.end(),
                  [](const TRow& x, const TRow& y) { return x.ms > y.ms; });
        AppendLogFmt(out, "Threads CPU (120f OS): All=%.2f ms/f |", all_ms);
        const std::size_t max_show = std::min<std::size_t>(trows.size(), 10u);
        for (std::size_t i = 0; i < max_show; ++i) {
            AppendLogFmt(out, "%s %s %.2f", i ? "," : "", trows[i].name, trows[i].ms);
        }
        out += "\n";
    }
#endif

    AppendLogFmt(
        out,
        "GPU Render Passes (%lluf): TotalBusy %.2f ms | MidBubble %.2f ms | InterWait %.2f ms | PresentSync %.2f ms | AcqWait %.2f ms | PresKHR %.2f ms\n"
        "  1.Shadow %.2f ms (1a.CSM/Spot %.2f | 1b.VSM/PCF %.2f) | 2.GBuf %.2f ms (2a.World/Chr %.2f | 2b.Foliage %.2f)\n"
        "  3.SSAO %.2f ms (3a.RawGen %.2f | 3b.Blur/Up %.3f) | 4.DefPBR %.2f ms (4a.Sun/IBL/Local %.2f | 4b.Sky/Fog/Shafts %.2f | 4c.SSGI %.2f)\n"
        "  5.SSR %.2f ms (5a.Raymarch %.2f | 5b.HiZ/Mips %.2f) | 6.FwdAlpha %.2f ms (6a.Hair/Blood/Water %.2f | 6b.Particles/VFX %.2f)\n"
        "  7.CompCopy %.2f ms (7a.ParticleCS %.2f | 7b.Copies/HLE %.2f) | %s %.2f ms (8a.DoF %.2f | 8b.MotBlur %.2f | 8c.Bloom/Glow %.2f | 8d.Tonemap/LUT %.2f)\n"
        "  9.AA/Upscale %.2f ms (9a.Upscaler %.2f) | 10.UI/Present %.2f ms (10a.ScaleformHUD %.2f | 10b.RCAS+Overlay+Flip %.2f)\n"
        "HW Sensors: CPU=%d%%/%d%% (%d MHz, %d C) | RAM Proc=%.2f GB (Sys %.2f/%.2f GB) | "
        "GPU=%.0f%%(Drv %d%%) %.1f W | %d MHz | %d C | VRAM Proc %.2f GB (Sys %.2f/%.2f GB)\n",
        static_cast<unsigned long long>(d_hw_f), gpu_busy, gpu_gap, gpu_inter, present_sync_ms,
        swap_acq_ms, swap_pres_ms,
        cat[0], sub[BbStats::GpuSub_Shadow_CascadeAtlas], sub[BbStats::GpuSub_Shadow_VsmAndPcf],
        cat[1], sub[BbStats::GpuSub_GBuf_WorldAndChr], sub[BbStats::GpuSub_GBuf_FoliageAndCloth],
        cat[2], sub[BbStats::GpuSub_Ssao_GenReproj], sub[BbStats::GpuSub_Ssao_BilateralBlur],
        cat[3], sub[BbStats::GpuSub_Def_DirectLocalPbr], sub[BbStats::GpuSub_Def_SkyFogShafts], sub[BbStats::GpuSub_Def_Ssgi],
        cat[4], sub[BbStats::GpuSub_Ssr_Raymarch], sub[BbStats::GpuSub_Ssr_HiZAndMips],
        cat[5], sub[BbStats::GpuSub_Fwd_HairClothAlpha], sub[BbStats::GpuSub_Fwd_SoftParticles],
        cat[6], sub[BbStats::GpuSub_Comp_ParticlesCs], sub[BbStats::GpuSub_Comp_CopiesAndHle],
        BbSettings::NativePostFxActive() ? "8.NativePostFX" : "8.Yebis2",
        cat[7], sub[BbStats::GpuSub_Post_DoF], sub[BbStats::GpuSub_Post_MotionBlur],
        sub[BbStats::GpuSub_Post_BloomGlare], sub[BbStats::GpuSub_Post_TonemapLut],
        cat[8], sub[BbStats::GpuSub_Aa_Upscaler],
        cat[9], sub[BbStats::GpuSub_Ui_ScaleformHud], sub[BbStats::GpuSub_Ui_RcasPresent],
        h.proc_cpu_pct, h.sys_cpu_pct, h.cpu_clock_mhz, h.cpu_temp_c,
        h.has_sys_ram ? h.ram_proc_gb : 0.0f, h.has_sys_ram ? h.ram_sys_used_gb : 0.0f,
        h.has_sys_ram ? h.ram_sys_total_gb : 0.0f,
        gpu_busy_pct, h.gpu_drv_util_pct, h.gpu_power_w, h.gpu_clock_mhz, h.gpu_temp_c,
        h.vram_proc_gb > 0.01f ? h.vram_proc_gb : h.vram_used_gb, h.vram_used_gb, h.vram_total_gb);

    // 1-line slice: [ShadowMDI] (120f deltas)
    {
        const auto& sa = a.shadow_mdi;
        const auto& sb = b.shadow_mdi;
        const std::uint64_t d_bat = d64(sb.pass.batches_culled, sa.pass.batches_culled);
        const std::uint64_t d_vws = d64(sb.pass.views_culled, sa.pass.views_culled);
        const std::uint64_t d_fac = d64(sb.pass.faces_drawn, sa.pass.faces_drawn);
        const std::uint64_t d_pcss = d64(sb.pass.pcss_faces, sa.pass.pcss_faces);
        const std::uint64_t d_vsm = d64(sb.pass.vsm_faces, sa.pass.vsm_faces);
        const std::uint64_t d_csm = d64(sb.pass.csm_cascades, sa.pass.csm_cascades);
        const std::uint64_t d_u32 = d64(sb.pass.u32_faces_drawn, sa.pass.u32_faces_drawn);
        const std::uint64_t d_lv = d64(sb.rb.local_views_sum, sa.rb.local_views_sum);
        const std::uint64_t d_ld = d64(sb.rb.local_draws_sum, sa.rb.local_draws_sum);
        const std::uint64_t d_li = d64(sb.rb.local_indices_sum, sa.rb.local_indices_sum);
        const std::uint64_t d_cv = d64(sb.rb.csm_views_sum, sa.rb.csm_views_sum);
        const std::uint64_t d_cd = d64(sb.rb.csm_draws_sum, sa.rb.csm_draws_sum);
        const std::uint64_t d_ci = d64(sb.rb.csm_indices_sum, sa.rb.csm_indices_sum);
        const double vpb = d_bat > 0u ? double(d_vws) / double(d_bat) : 0.0;
        const double avg_loc = d_lv > 0u ? double(d_ld) / double(d_lv) : 0.0;
        const double avg_loc_ki = d_lv > 0u ? double(d_li) / (1000.0 * double(d_lv)) : 0.0;
        const double avg_csm = d_cv > 0u ? double(d_cd) / double(d_cv) : 0.0;
        const double avg_csm_ki = d_cv > 0u ? double(d_ci) / (1000.0 * double(d_cv)) : 0.0;
        AppendLogFmt(
            out,
            "[ShadowMDI] batches=%llu (views/b=%.1f) faces=%llu (pcss=%llu vsm=%llu csm=%llu u32=%llu) "
            "avg_local=%.1fd (%.1fkIdx) avg_csm=%.1fd (%.1fkIdx) full_hits=%llu static_hits=%llu "
            "ovf=%llu ring_waits=%llu tgt_miss=%llu pipes=%u\n",
            static_cast<unsigned long long>(d_bat), vpb,
            static_cast<unsigned long long>(d_fac), static_cast<unsigned long long>(d_pcss),
            static_cast<unsigned long long>(d_vsm), static_cast<unsigned long long>(d_csm),
            static_cast<unsigned long long>(d_u32), avg_loc, avg_loc_ki, avg_csm, avg_csm_ki,
            static_cast<unsigned long long>(d64(sb.local_load_full_ok, sa.local_load_full_ok)),
            static_cast<unsigned long long>(d64(sb.local_load_static_ok, sa.local_load_static_ok)),
            static_cast<unsigned long long>(d64(sb.rb.bucket_overflows, sa.rb.bucket_overflows)),
            static_cast<unsigned long long>(d64(sb.rb.cull_ring_waits, sa.rb.cull_ring_waits)),
            static_cast<unsigned long long>(d64(sb.pass.target_misses, sa.pass.target_misses)),
            sb.pipelines);
    }

    // 1-line slice: [GbufMDI] (120f deltas)
    {
        const auto& ga = a.gbuf_mdi;
        const auto& gb = b.gbuf_mdi;
        const std::uint64_t d_fc = d64(gb.pass.frames_culled, ga.pass.frames_culled);
        const std::uint64_t d_fr = d64(gb.pass.frames_rendered, ga.pass.frames_rendered);
        const std::uint64_t d_rb = d64(gb.rb.frames_readback, ga.rb.frames_readback);
        const double f_rb = d_rb > 0u ? double(d_rb) : 1.0;
        const double f_tot = double(df);
        std::uint64_t tot_d = 0, tot_i = 0, d_1l = 0, d_near = 0, d_2la = 0, d_2lf = 0, d_cut = 0;
        for (std::size_t k = 0; k < Vulkan::kNumGbufMdiBuckets; ++k) {
            const std::uint64_t dk = d64(gb.rb.bucket_draws_sum[k], ga.rb.bucket_draws_sum[k]);
            const std::uint64_t ik = d64(gb.rb.bucket_indices_sum[k], ga.rb.bucket_indices_sum[k]);
            tot_d += dk;
            tot_i += ik;
            if (Vulkan::IsGbufMdiBucketNear(static_cast<std::uint32_t>(k))) {
                d_near += dk;
            }
            switch (Vulkan::ClassifyGbufMdiBucketPso(static_cast<std::uint32_t>(k))) {
            case 1u: d_1l += dk; break;
            case 2u: d_2la += dk; break;
            case 3u: d_2lf += dk; break;
            default: d_cut += dk; break;
            }
        }
        const std::uint64_t d_sk1 = d64(gb.skip.cpu1_skipped, ga.skip.cpu1_skipped);
        const std::uint64_t d_skr = d64(gb.skip.rt_skipped, ga.skip.rt_skipped);
        const double rend_d_pf =
            (d_fr > 0u && d_rb > 0u) ? double(d_1l + d_2la + d_2lf + d_cut) / f_rb : 0.0;
        const std::uint64_t d_hf = d64(gb.rb.hiz_frames_readback, ga.rb.hiz_frames_readback);
        const std::uint64_t d_hp1 = d64(gb.rb.p1_draws_sum, ga.rb.p1_draws_sum);
        const std::uint64_t d_hp2 = d64(gb.rb.p2_draws_sum, ga.rb.p2_draws_sum);
        const std::uint64_t d_hocc =
            d64(gb.rb.p1_occluded_draws_sum, ga.rb.p1_occluded_draws_sum);
        const std::uint64_t d_hresc =
            d64(gb.rb.p2_rescued_draws_sum, ga.rb.p2_rescued_draws_sum);
        const std::uint64_t d_hocc_i =
            d64(gb.rb.p1_occluded_indices_sum, ga.rb.p1_occluded_indices_sum);
        const std::uint64_t d_hresc_i =
            d64(gb.rb.p2_rescued_indices_sum, ga.rb.p2_rescued_indices_sum);
        const std::uint64_t h_occ_net = (d_hocc > d_hresc) ? (d_hocc - d_hresc) : 0u;
        const std::uint64_t h_idx_net = (d_hocc_i > d_hresc_i) ? (d_hocc_i - d_hresc_i) : 0u;
        const std::uint64_t h_tot_d = d_hp1 + d_hp2 + h_occ_net;
        const double f_hf = d_hf > 0u ? double(d_hf) : 1.0;
        const double h_p1_f = d_hf > 0u ? double(d_hp1) / f_hf : 0.0;
        const double h_p2_f = d_hf > 0u ? double(d_hp2) / f_hf : 0.0;
        const double h_occ_f = d_hf > 0u ? double(h_occ_net) / f_hf : 0.0;
        const double h_occ_pct =
            h_tot_d > 0u ? (100.0 * double(h_occ_net) / double(h_tot_d)) : 0.0;
        const double h_saved_ki = d_hf > 0u ? double(h_idx_net) / (f_hf * 1000.0) : 0.0;
        const std::uint64_t d_lod0 = d64(gb.rb.lod_draws_sum[0], ga.rb.lod_draws_sum[0]);
        const std::uint64_t d_lod1 = d64(gb.rb.lod_draws_sum[1], ga.rb.lod_draws_sum[1]);
        const std::uint64_t d_lod2 = d64(gb.rb.lod_draws_sum[2], ga.rb.lod_draws_sum[2]);
        const std::uint64_t d_dcull = d64(gb.rb.dist_culled_draws_sum, ga.rb.dist_culled_draws_sum);
        AppendLogFmt(
            out,
            "[GbufMDI] frames=%llu (rend=%llu rb=%llu) tgt_ok=%llu tgt_miss=%llu fetch_miss=%llu "
            "trig_st_bad=%llu | culled/f=%.1fd (%.1fkIdx) rend/f=%.1fd skip_cpu1/f=%.1f "
            "skip_rt/f=%.1f (skip_tot=%.1f) [1L=%.1f(near=%.1f) 2LAlb=%.1f 2LFull=%.1f Cutout=%.1f] | "
            "hiz(on=%u p1=%.1fd p2=%.1fd occ=%.1fd/%.1f%% saved=%.1fkIdx) | "
            "lod(on=%u 0=%.1f 1=%.1f 2=%.1f dist_cull=%.1f) | "
            "lset(res=%u ex=%u k0=%u miss=%u ucnt=%u) | ph_resync=%llu dup_ev=%llu ovf=%llu ring_waits=%llu\n",
            static_cast<unsigned long long>(d_fc), static_cast<unsigned long long>(d_fr),
            static_cast<unsigned long long>(d_rb),
            static_cast<unsigned long long>(d64(gb.pass.target_ok, ga.pass.target_ok)),
            static_cast<unsigned long long>(d64(gb.pass.target_misses, ga.pass.target_misses)),
            static_cast<unsigned long long>(
                d64(gb.pass.frame_fetch_misses, ga.pass.frame_fetch_misses)),
            static_cast<unsigned long long>(d64(gb.pass.trig_st_bad, ga.pass.trig_st_bad)),
            d_rb > 0u ? double(tot_d) / f_rb : 0.0,
            d_rb > 0u ? double(tot_i) / (f_rb * 1000.0) : 0.0,
            rend_d_pf, double(d_sk1) / f_tot, double(d_skr) / f_tot,
            double(d_sk1 + d_skr) / f_tot,
            d_rb > 0u ? double(d_1l) / f_rb : 0.0, d_rb > 0u ? double(d_near) / f_rb : 0.0,
            d_rb > 0u ? double(d_2la) / f_rb : 0.0, d_rb > 0u ? double(d_2lf) / f_rb : 0.0,
            d_rb > 0u ? double(d_cut) / f_rb : 0.0,
            gb.pass.last_hiz_active ? 1u : 0u, h_p1_f, h_p2_f, h_occ_f, h_occ_pct, h_saved_ki,
            gb.pass.last_gpu_lod_active ? 1u : 0u,
            d_rb > 0u ? double(d_lod0) / f_rb : 0.0,
            d_rb > 0u ? double(d_lod1) / f_rb : 0.0,
            d_rb > 0u ? double(d_lod2) / f_rb : 0.0,
            d_rb > 0u ? double(d_dcull) / f_rb : 0.0,
            gb.lset.resolved, gb.lset.fb_exact, gb.lset.fb_k0, gb.lset.miss, gb.lset.unique_cnt,
            static_cast<unsigned long long>(
                d64(gb.skip.placeholder_resynced, ga.skip.placeholder_resynced)),
            static_cast<unsigned long long>(d64(gb.dup_entities_evicted, ga.dup_entities_evicted)),
            static_cast<unsigned long long>(d64(gb.rb.bucket_overflows, ga.rb.bucket_overflows)),
            static_cast<unsigned long long>(d64(gb.rb.cull_ring_waits, ga.rb.cull_ring_waits)));
    }

    // 1-line slice: [Bindless] (live gauges + 120f deltas)
    {
        const auto& ba = a.bindless.stats;
        const auto& bb = b.bindless.stats;
        const double tex_pct =
            bb.mat_tex_total > 0u
                ? (100.0 * double(bb.mat_tex_resolved) / double(bb.mat_tex_total))
                : 0.0;
        AppendLogFmt(
            out,
            "[Bindless] tex=%u/%u (q=%llu recl=+%llu) | samp=%u/%u | mat=%u/%u (recl=+%llu) | "
            "mat_tex=%llu/%llu (%.1f%% pend=%llu matz=+%llu ret_hits=+%llu) | "
            "gbuf_static=%llu/%llu (%.1f%% | map=%.1f%%)\n",
            bb.tex_live, bb.tex_cap, static_cast<unsigned long long>(bb.tex_quarantined),
            static_cast<unsigned long long>(d64(bb.tex_reclaimed, ba.tex_reclaimed)),
            bb.sampler_live, bb.sampler_cap, bb.material_live, bb.material_cap,
            static_cast<unsigned long long>(d64(bb.material_reclaimed, ba.material_reclaimed)),
            static_cast<unsigned long long>(bb.mat_tex_resolved),
            static_cast<unsigned long long>(bb.mat_tex_total), tex_pct,
            static_cast<unsigned long long>(bb.mat_tex_pending),
            static_cast<unsigned long long>(d64(bb.mat_tex_materialized, ba.mat_tex_materialized)),
            static_cast<unsigned long long>(
                d64(bb.retired_range_sub_hits, ba.retired_range_sub_hits)),
            static_cast<unsigned long long>(bb.gbuf_audit.CoveredSubmeshes()),
            static_cast<unsigned long long>(bb.gbuf_audit.total_static_submeshes),
            bb.gbuf_audit.CoveragePercent(), bb.gbuf_audit.MapStaticCoveragePercent());
    }

    // 1-line slice: [StaticMeshReg] (live gauges + 120f deltas)
    {
        const auto& ra = a.static_reg.stats;
        const auto& rb = b.static_reg.stats;
        const double tot_e = double(std::max<std::uint64_t>(1ULL, rb.entities_registered));
        AppendLogFmt(
            out,
            "[StaticMeshReg] ents=%llu (Pure=%.1f%% Mixed=%.1f%% FB=%.1f%% ready=%llu) | "
            "meshes=%llu (dedup=%llu) insts=%llu dg=%llu | megaIB u16=%.2f/%.0f MiB u32=%.2f/%.0f MiB | "
            "rt_mixed_skip=+%llu wb_def=+%llu unavail=+%llu retire(m=+%llu i=+%llu dup=+%llu)\n",
            static_cast<unsigned long long>(rb.entities_registered),
            100.0 * double(rb.entities_pure_opaque) / tot_e,
            100.0 * double(rb.entities_mixed_mdi) / tot_e,
            100.0 * double(rb.entities_fallback) / tot_e,
            static_cast<unsigned long long>(rb.entities_ready),
            static_cast<unsigned long long>(rb.meshes_live),
            static_cast<unsigned long long>(rb.meshes_dedup_hits),
            static_cast<unsigned long long>(rb.instances_live),
            static_cast<unsigned long long>(rb.draw_groups_interned),
            double(rb.mega_ib_u16_used_bytes) / (1024.0 * 1024.0),
            double(rb.mega_ib_u16_cap_bytes) / (1024.0 * 1024.0),
            double(rb.mega_ib_u32_used_bytes) / (1024.0 * 1024.0),
            double(rb.mega_ib_u32_cap_bytes) / (1024.0 * 1024.0),
            static_cast<unsigned long long>(
                d64(rb.rt_mixed_submeshes_skipped, ra.rt_mixed_submeshes_skipped)),
            static_cast<unsigned long long>(
                d64(rb.pending_writeback_defers, ra.pending_writeback_defers)),
            static_cast<unsigned long long>(
                d64(rb.unavailable_buf_drops, ra.unavailable_buf_drops)),
            static_cast<unsigned long long>(d64(rb.retired_meshes, ra.retired_meshes)),
            static_cast<unsigned long long>(d64(rb.retired_instances, ra.retired_instances)),
            static_cast<unsigned long long>(d64(rb.dup_entities_evicted, ra.dup_entities_evicted)));
    }

    // 1-line slice: [ClusteredLights] (120f deltas)
    {
        const auto& ca = a.clustered_lights.stats;
        const auto& cb = b.clustered_lights.stats;
        const std::uint64_t d_fc = d64(cb.frames_culled, ca.frames_culled);
        const std::uint64_t d_fs = d64(cb.frames_shaded, ca.frames_shaded);
        const std::uint64_t d_rb = d64(cb.readbacks_completed, ca.readbacks_completed);
        const double f_c = d_fc > 0u ? double(d_fc) : 1.0;
        const double f_rb = d_rb > 0u ? double(d_rb) : 1.0;
        const double lights_pf = d_fc > 0u ? double(d64(cb.lights_total_sum, ca.lights_total_sum)) / f_c : 0.0;
        const double unsh_pf = d_fc > 0u ? double(d64(cb.unsh_lights_sum, ca.unsh_lights_sum)) / f_c : 0.0;
        const std::uint64_t d_ne = d64(cb.rb_non_empty_sum, ca.rb_non_empty_sum);
        const std::uint64_t d_idx = d64(cb.rb_indices_sum, ca.rb_indices_sum);
        const double avg_ne = d_rb > 0u ? double(d_ne) / f_rb : double(cb.last_non_empty_clusters);
        const double avg_per_ne = d_ne > 0u ? double(d_idx) / double(d_ne)
                                            : (cb.last_non_empty_clusters > 0u
                                                   ? double(cb.last_indices_written) /
                                                         double(cb.last_non_empty_clusters)
                                                   : 0.0);
        const double skip_pf = double(d64(cb.skipped_legacy_draws, ca.skipped_legacy_draws)) / double(df);
        const std::uint64_t d_c1 = d64(cb.cpu1_compacted_frames, ca.cpu1_compacted_frames);
        AppendLogFmt(
            out,
            "[ClusteredLights] mode=%s | cull/shade=%llu/%llu cpu1Cmp=%llu | "
            "lights/f=%.1f (unsh=%.1f) | grid(nonEmpty=%.1f/%u avgPerNE=%.2f peakMax=%u ovf=+%llu) | "
            "skip_legacy/f=%.2f | seq_sync=%llu/%llu(fb=%llu) drop=+%llu ring_waits=+%llu snap_miss=+%llu\n",
            cl_str, static_cast<unsigned long long>(d_fc), static_cast<unsigned long long>(d_fs),
            static_cast<unsigned long long>(d_c1), lights_pf, unsh_pf, avg_ne,
            Vulkan::kTotalClusters, avg_per_ne, cb.peak_lights_per_cluster,
            static_cast<unsigned long long>(d64(cb.total_overflow_events, ca.total_overflow_events)),
            skip_pf,
            static_cast<unsigned long long>(d64(cb.seq_sync_hits, ca.seq_sync_hits)),
            static_cast<unsigned long long>(d64(cb.seq_sync_misses, ca.seq_sync_misses)),
            static_cast<unsigned long long>(d64(cb.seq_fallback_latest, ca.seq_fallback_latest)),
            static_cast<unsigned long long>(d64(cb.snap_overwrites, ca.snap_overwrites)),
            static_cast<unsigned long long>(d64(cb.ring_waits, ca.ring_waits)),
            static_cast<unsigned long long>(d64(cb.snap_misses, ca.snap_misses)));
    }

    // 1-line slice: [GpuSkinning] (120f deltas)
    {
        const auto& sa = a.gpu_skinning;
        const auto& sb = b.gpu_skinning;
        const std::uint64_t d_fd = d64(sb.frames_dispatched, sa.frames_dispatched);
        const std::uint64_t d_tot = d64(sb.total_submeshes, sa.total_submeshes);
        const std::uint64_t d_cov = d64(sb.covered_submeshes, sa.covered_submeshes);
        const std::uint64_t d_pv = d64(sb.prev_valid_submeshes, sa.prev_valid_submeshes);
        const double cov_pct = d_tot > 0u ? (100.0 * double(d_cov) / double(d_tot)) : 0.0;
        const double pv_pct = d_cov > 0u ? (100.0 * double(d_pv) / double(d_cov)) : 0.0;
        const double f_d = d_fd > 0u ? double(d_fd) : 1.0;
        const double verts_pf =
            d_fd > 0u ? double(d64(sb.total_verts_skinned, sa.total_verts_skinned)) / f_d : 0.0;
        const double bones_pf =
            d_fd > 0u ? double(d64(sb.total_bones_uploaded, sa.total_bones_uploaded)) / f_d : 0.0;
        const std::uint64_t d_seq_miss = d64(sb.seq_miss, sa.seq_miss);
        AppendLogFmt(
            out,
            "[GpuSkinning] mode=%s gbuf=%s vel=%s | frames=%llu cov=%llu/%llu (%.1f%%) prev_valid=%.1f%% | "
            "verts/f=%.0f bones/f=%.0f (1s=%llu 2s=%llu u16b=%llu) | "
            "sh_mdi(draws=%llu cut=%llu rec=%llu skip_cpu1=%llu views=%llu) | "
            "sh_drop(ib=%llu vtx=%llu unexec_v=%llu unexec_d=%llu seq=%llu) | "
            "gb_mdi(draws=%llu rec=%llu skip_cpu1=%llu rt7=%llu) | "
            "gb_drop(ib=%llu vtx=%llu pipe=%llu unexec=%llu seq=%llu) | "
            "vel_mdi(draws=%llu rec=%llu skip_cpu1=%llu) | "
            "vel_drop(ib=%llu vtx=%llu tgt=%llu unexec=%llu seq=%llu) | "
            "fb(xpbd=%llu chr=%llu vfmt=%llu bone=%llu bud=%llu vb=%llu) | "
            "seq_sync=%llu/%llu drop=+%llu ring_waits=+%llu\n",
            skin_str, skin_gb_str, skin_vel_str, static_cast<unsigned long long>(d_fd),
            static_cast<unsigned long long>(d_cov), static_cast<unsigned long long>(d_tot),
            cov_pct, pv_pct, verts_pf, bones_pf,
            static_cast<unsigned long long>(d64(sb.single_stream_tasks, sa.single_stream_tasks)),
            static_cast<unsigned long long>(d64(sb.dual_stream_tasks, sa.dual_stream_tasks)),
            static_cast<unsigned long long>(d64(sb.u16_bone_idx_tasks, sa.u16_bone_idx_tasks)),
            static_cast<unsigned long long>(d64(sb.shadow_mdi_draws, sa.shadow_mdi_draws)),
            static_cast<unsigned long long>(
                d64(sb.shadow_mdi_cutout_draws, sa.shadow_mdi_cutout_draws)),
            static_cast<unsigned long long>(
                d64(sb.shadow_draws_recorded, sa.shadow_draws_recorded)),
            static_cast<unsigned long long>(
                d64(sb.shadow_skip_cpu1_submeshes, sa.shadow_skip_cpu1_submeshes)),
            static_cast<unsigned long long>(d64(sb.shadow_mdi_views, sa.shadow_mdi_views)),
            static_cast<unsigned long long>(d64(sb.sh_drop_ib, sa.sh_drop_ib)),
            static_cast<unsigned long long>(d64(sb.sh_drop_vtx, sa.sh_drop_vtx)),
            static_cast<unsigned long long>(
                d64(sb.sh_drop_unexec_views, sa.sh_drop_unexec_views)),
            static_cast<unsigned long long>(
                d64(sb.sh_drop_unexec_draws, sa.sh_drop_unexec_draws)),
            static_cast<unsigned long long>(d64(sb.sh_drop_seq, sa.sh_drop_seq)),
            static_cast<unsigned long long>(d64(sb.gbuf_mdi_draws, sa.gbuf_mdi_draws)),
            static_cast<unsigned long long>(
                d64(sb.gbuf_draws_recorded, sa.gbuf_draws_recorded)),
            static_cast<unsigned long long>(
                d64(sb.gbuf_skip_cpu1_submeshes, sa.gbuf_skip_cpu1_submeshes)),
            static_cast<unsigned long long>(d64(sb.gbuf_mdi_rt7_frames, sa.gbuf_mdi_rt7_frames)),
            static_cast<unsigned long long>(d64(sb.gb_drop_ib, sa.gb_drop_ib)),
            static_cast<unsigned long long>(d64(sb.gb_drop_vtx, sa.gb_drop_vtx)),
            static_cast<unsigned long long>(d64(sb.gb_drop_pipe, sa.gb_drop_pipe)),
            static_cast<unsigned long long>(d64(sb.gb_drop_unexec, sa.gb_drop_unexec)),
            static_cast<unsigned long long>(d64(sb.gb_drop_seq, sa.gb_drop_seq)),
            static_cast<unsigned long long>(d64(sb.vel_mdi_draws, sa.vel_mdi_draws)),
            static_cast<unsigned long long>(
                d64(sb.vel_draws_recorded, sa.vel_draws_recorded)),
            static_cast<unsigned long long>(
                d64(sb.vel_skip_cpu1_submeshes, sa.vel_skip_cpu1_submeshes)),
            static_cast<unsigned long long>(d64(sb.vel_drop_ib, sa.vel_drop_ib)),
            static_cast<unsigned long long>(d64(sb.vel_drop_vtx, sa.vel_drop_vtx)),
            static_cast<unsigned long long>(d64(sb.vel_drop_tgt, sa.vel_drop_tgt)),
            static_cast<unsigned long long>(d64(sb.vel_drop_unexec, sa.vel_drop_unexec)),
            static_cast<unsigned long long>(d64(sb.vel_drop_seq, sa.vel_drop_seq)),
            static_cast<unsigned long long>(d64(sb.fb_xpbd_cloth, sa.fb_xpbd_cloth)),
            static_cast<unsigned long long>(d64(sb.fb_chrmake_morph, sa.fb_chrmake_morph)),
            static_cast<unsigned long long>(d64(sb.fb_unsupported_vfmt, sa.fb_unsupported_vfmt)),
            static_cast<unsigned long long>(d64(sb.fb_no_bone_palette, sa.fb_no_bone_palette)),
            static_cast<unsigned long long>(d64(sb.fb_over_budget, sa.fb_over_budget)),
            static_cast<unsigned long long>(d64(sb.fb_unresolved_vb, sa.fb_unresolved_vb)),
            static_cast<unsigned long long>(d64(sb.seq_ok, sa.seq_ok)),
            static_cast<unsigned long long>(d_seq_miss),
            static_cast<unsigned long long>(d_seq_miss),
            static_cast<unsigned long long>(d64(sb.ring_waits, sa.ring_waits)));
    }

    AppendLogFmt(out, "=== [AB-SNAPSHOT #%u END] ===\n", snap_id);
    return out;
}

} // namespace

void StartAbTelemetrySnapshot() noexcept {
    {
        std::scoped_lock lk{g_ab_bench.mtx};
        g_ab_bench.state = AbTelemetryBench::State::Warmup;
        g_ab_bench.warmup_done = 0u;
        g_ab_bench.capture_done = 0u;
        g_ab_bench.last_seen_frame = BbStats::frame_number.load(std::memory_order_relaxed);
        g_ab_bench.ms_sum = 0.0;
        g_ab_bench.ms_sq_sum = 0.0;
        g_ab_bench.ms_count = 0u;
        g_ab_bench.active.store(true, std::memory_order_release);
        BbSettings::Get().dbg_ab_snapshot_active.store(true, std::memory_order_relaxed);
    }
    AsyncTelemetryWorker::Get().WakeForSensors();
}

bool IsAbTelemetrySnapshotActive() noexcept {
    return g_ab_bench.active.load(std::memory_order_relaxed);
}

void GetAbTelemetrySnapshotUiState(int& out_state, std::uint32_t& out_progress,
                                   std::uint32_t& out_target, std::uint32_t& out_last_id,
                                   bool& out_has_text) noexcept {
    std::scoped_lock lk{g_ab_bench.mtx};
    out_state = static_cast<int>(g_ab_bench.state);
    if (g_ab_bench.state == AbTelemetryBench::State::Warmup) {
        out_progress = g_ab_bench.warmup_done;
        out_target = AbTelemetryBench::kWarmupFrames;
    } else if (g_ab_bench.state == AbTelemetryBench::State::Capturing) {
        out_progress = g_ab_bench.capture_done;
        out_target = AbTelemetryBench::kCaptureFrames;
    } else {
        out_progress = 0u;
        out_target = AbTelemetryBench::kCaptureFrames;
    }
    out_last_id = g_ab_bench.snapshot_seq;
    out_has_text = !g_ab_bench.last_text.empty();
}

std::string GetLastAbTelemetrySnapshotPath() {
    std::scoped_lock lk{g_ab_bench.mtx};
    return g_ab_bench.session_file_path;
}

std::string CopyLastAbTelemetrySnapshot() {
    std::scoped_lock lk{g_ab_bench.mtx};
    return g_ab_bench.last_text;
}

void AbSnapshotNotePresent(float ms) noexcept {
    if (!g_ab_bench.active.load(std::memory_order_relaxed)) {
        return;
    }
    if (ms <= 0.0f || ms >= 1000.0f) {
        return;
    }
    std::scoped_lock lk{g_ab_bench.mtx};
    if (g_ab_bench.state != AbTelemetryBench::State::Capturing) {
        return;
    }
    g_ab_bench.ms_sum += double(ms);
    g_ab_bench.ms_sq_sum += double(ms) * double(ms);
    if (g_ab_bench.ms_count < g_ab_bench.ms_samples.size()) {
        g_ab_bench.ms_samples[g_ab_bench.ms_count] = ms;
    }
    ++g_ab_bench.ms_count;
}

void TickAbTelemetrySnapshot(HudBreakdown& h) {
    if (!g_ab_bench.active.load(std::memory_order_acquire)) {
        return;
    }
    const std::uint64_t cur_frame = BbStats::frame_number.load(std::memory_order_relaxed);
    std::string completed_report;
    std::string file_path;
    std::string file_payload;
    {
        std::scoped_lock lk{g_ab_bench.mtx};
        if (g_ab_bench.state != AbTelemetryBench::State::Warmup &&
            g_ab_bench.state != AbTelemetryBench::State::Capturing) {
            g_ab_bench.active.store(false, std::memory_order_release);
            BbSettings::Get().dbg_ab_snapshot_active.store(false, std::memory_order_relaxed);
            return;
        }
        const std::uint32_t df32 =
            static_cast<std::uint32_t>(cur_frame) -
            static_cast<std::uint32_t>(g_ab_bench.last_seen_frame);
        if (df32 == 0u) {
            return;
        }
        g_ab_bench.last_seen_frame = cur_frame;
        if (g_ab_bench.state == AbTelemetryBench::State::Warmup) {
            g_ab_bench.warmup_done += df32;
            if (g_ab_bench.warmup_done >= AbTelemetryBench::kWarmupFrames) {
                g_ab_bench.state = AbTelemetryBench::State::Capturing;
                g_ab_bench.capture_done = 0u;
                g_ab_bench.ms_sum = 0.0;
                g_ab_bench.ms_sq_sum = 0.0;
                g_ab_bench.ms_count = 0u;
                g_ab_bench.start = CaptureAbRawSnapshot();
            }
            return;
        }
        g_ab_bench.capture_done += df32;
        if (g_ab_bench.capture_done < AbTelemetryBench::kCaptureFrames) {
            return;
        }
        const AbRawSnapshot end_snap = CaptureAbRawSnapshot();
        AsyncTelemetryWorker::Get().CopySensorsInto(h);
        const std::uint32_t seq = ++g_ab_bench.snapshot_seq;
        const std::uint32_t sample_cnt =
            std::min<std::uint32_t>(g_ab_bench.ms_count,
                                    static_cast<std::uint32_t>(g_ab_bench.ms_samples.size()));
        completed_report = FormatAbSnapshotReport(seq, g_ab_bench.start, end_snap,
                                                  g_ab_bench.ms_sum, g_ab_bench.ms_sq_sum,
                                                  g_ab_bench.ms_samples.data(), sample_cnt, h);
        const bool need_file_header = g_ab_bench.session_file_path.empty();
        if (need_file_header) {
            g_ab_bench.session_file_path = CreateAbSnapshotSessionFilePath();
        }
        file_path = g_ab_bench.session_file_path;
        if (need_file_header) {
            const std::string cpu_brand = BbSysInfo::CpuBrandString();
            const std::string settings_line = BbSysInfo::FormatActiveSettingsLine();
            AppendLogFmt(
                file_payload,
                "================================================================================\n"
                "Bloodborne PC Vulkan — Manual A/B Telemetry Snapshots (120f Zero-Overhead)\n"
                "Created: %s | CPU: %s\n"
                "%s\n"
                "================================================================================\n",
                FormatAbTimestamp(true).c_str(),
                cpu_brand.empty() ? "Unknown CPU" : cpu_brand.c_str(), settings_line.c_str());
        }
        file_payload += completed_report;
        g_ab_bench.last_text = completed_report;
        g_ab_bench.state = AbTelemetryBench::State::Done;
        g_ab_bench.active.store(false, std::memory_order_release);
        BbSettings::Get().dbg_ab_snapshot_active.store(false, std::memory_order_relaxed);
    }
    if (!completed_report.empty()) {
        if (!file_path.empty()) {
            AsyncTelemetryWorker::Get().EnqueueFileAppend(file_path, std::move(file_payload));
            AppendLogFmt(completed_report, "[AB-SNAPSHOT] Saved -> %s\n", file_path.c_str());
        }
        AsyncTelemetryWorker::Get().EnqueueThreadCpuAndFlush(false, 0, 0.0, false,
                                                             std::move(completed_report));
    }
}

static HudBreakdown g_hud{};

void FpsCounter() {
    const HudBreakdown& h = g_hud;

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float pad = 12.0f * base_scale;
    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - pad, viewport->WorkPos.y + pad),
        ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowBgAlpha(0.78f);
    ImGui::Begin("##fps", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    if (menu_open.load(std::memory_order_relaxed)) {
        ImGui::BringWindowToDisplayBack(ImGui::GetCurrentWindow());
    }
    const auto& s = BbSettings::Get();
    const auto out = BbSettings::CurrentOutput();
    const int rw = s.active_render_width.load(std::memory_order_relaxed);
    const int rh = s.active_render_height.load(std::memory_order_relaxed);
    const int eff_up = BbSettings::EffectiveUpscaler();
    const int aa_mode = s.aa_mode.load(std::memory_order_relaxed);
    const int cur_p = s.dlss_preset.load(std::memory_order_relaxed);
    const bool dlaa_cnn =
        (s.upscaler.load(std::memory_order_relaxed) == BbSettings::UpscalerOff &&
         aa_mode == BbSettings::AaDlaaCnn) ||
        cur_p == 6 || cur_p == 5;
    const char* base_aa_str =
        eff_up == BbSettings::UpscalerFsr3     ? "FSR 3.1"
        : eff_up == BbSettings::UpscalerFsr4   ? "FSR 4"
        : eff_up == BbSettings::UpscalerFsr411 ? "FSR 4.1.1"
        : eff_up == BbSettings::UpscalerTaa    ? (aa_mode == BbSettings::AaSmaaT2x ? "SMAA T2x" : "TAA")
        : eff_up == BbSettings::UpscalerDlss
            ? (BbSettings::RenderPreset() == BbSettings::NativeAA
                   ? (dlaa_cnn ? "DLAA 3 CNN" : "DLAA 4")
                   : (cur_p == 13                   ? "DLSS 4.5 M"
                      : cur_p == 12                 ? "DLSS 4.5 L"
                      : (cur_p == 6 || cur_p == 5)  ? "DLSS 3 CNN"
                      : cur_p != 0                  ? "DLSS 4 K"
                                                    : "DLSS Auto"))
            : (aa_mode == BbSettings::AaSmaaT2x                ? "SMAA T2x"
               : aa_mode == BbSettings::AaSmaa                 ? "SMAA 1x"
               : s.effects[4].load(std::memory_order_relaxed)  ? "FXAA"
                                                               : "Off");
    char upscaler_str[48];
    const bool rcas_on = s.sharpen.load(std::memory_order_relaxed) &&
                         s.sharpness.load(std::memory_order_relaxed) > 0.01f;
    if (rcas_on) {
        std::snprintf(upscaler_str, sizeof(upscaler_str), "%s+RCAS", base_aa_str);
    } else {
        std::snprintf(upscaler_str, sizeof(upscaler_str), "%s", base_aa_str);
    }

    const bool xray = s.show_additional_debug.load(std::memory_order_relaxed);
    ImGui::SetWindowFontScale(0.82f);

    // Keep every header line <= ~58-60 chars so the auto-resized window tracks the breakdown
    // table width cleanly without trailing blank padding.
    const float now_fps = frame_ms_avg > 0.0f ? 1000.0f / frame_ms_avg : h.fps;
    const float now_ms = frame_ms_avg > 0.0f ? frame_ms_avg : h.frame_ms;
    const int fps_cap = h.fps_cap_active;
    char cap_buf[24];
    if (BbFastLoad::IsLoadingBurstActive()) {
        std::snprintf(cap_buf, sizeof(cap_buf), "Cap 500");
    } else if (fps_cap > 0) {
        if (BbFrameRate::IsBackgroundThrottled()) {
            std::snprintf(cap_buf, sizeof(cap_buf), "Cap %d (BG)", fps_cap);
        } else {
            std::snprintf(cap_buf, sizeof(cap_buf), "Cap %d", fps_cap);
        }
    } else {
        std::snprintf(cap_buf, sizeof(cap_buf), "Uncap");
    }

    // Row 1: FPS / Frame Time / Jitter / Cap
    const ImVec4 row1_col(0.95f, 0.92f, 0.78f, 1.0f);
    if (h.fg_active) {
        const int disp_mult = std::max(2, h.fg_mult);
        if (h.has_avg) {
            ImGui::TextColored(row1_col,
                               "%.0f FPS (%.0fx%d, Avg %.0f) | %.2f ms | Jit %.2f | %s",
                               now_fps, h.base_fps, disp_mult, h.avg_fps, now_ms, h.jitter_ms,
                               cap_buf);
        } else {
            ImGui::TextColored(row1_col, "%.0f FPS (%.0fx%d) | %.2f ms | Jit %.2f | %s",
                               now_fps, h.base_fps, disp_mult, now_ms, h.jitter_ms, cap_buf);
        }
    } else if (h.has_avg) {
        ImGui::TextColored(row1_col, "%.0f FPS (Avg %.0f) | %.2f ms (%.2f) | Jit %.2f | %s",
                           now_fps, h.avg_fps, now_ms, h.avg_frame_ms, h.jitter_ms, cap_buf);
    } else {
        ImGui::TextColored(row1_col, "%.0f FPS | %.2f ms | Jit %.2f | %s", now_fps, now_ms,
                           h.jitter_ms, cap_buf);
    }

    // Row 2: Resolution | AA / Upscaler | FG | Low Latency
    {
        char pipe_buf[128];
        int ppos = 0;
        const auto append_pipe = [&](const char* fmt, ...) {
            if (ppos < 0 || std::size_t(ppos) >= sizeof(pipe_buf)) {
                return;
            }
            va_list ap;
            va_start(ap, fmt);
            const int n = std::vsnprintf(pipe_buf + ppos, sizeof(pipe_buf) - std::size_t(ppos), fmt, ap);
            va_end(ap);
            if (n > 0) {
                ppos = std::min(ppos + n, int(sizeof(pipe_buf) - 1));
            }
        };
        if (rw == int(out.width) && rh == int(out.height)) {
            append_pipe("%dx%d", int(out.width), int(out.height));
        } else {
            append_pipe("%dx%d->%dp", rw, rh, int(out.height));
        }
        if (BbSettings::ResolutionNeedsRestart()) {
            append_pipe("*");
        }
        append_pipe(" | %s", upscaler_str);
        if (h.fg_active) {
            append_pipe(" | %s %dx", h.fg_backend == 2 ? "DLSS" : "FSR3",
                        std::max(2, h.fg_mult));
        } else if (const int fg_eff = BbSettings::EffectiveFrameGen();
                   fg_eff != BbSettings::FrameGenOff) {
            append_pipe(" | %s(idle)", BbSettings::IsDlssFrameGen(fg_eff) ? "DLSS" : "FSR3");
        }
        const int ll_b = s.low_latency_backend.load(std::memory_order_relaxed);
        const int ll_m = Vulkan::LowLatency::EffectiveMode(
            ll_b, s.low_latency.load(std::memory_order_relaxed));
        const std::uint32_t pc_us = BbStats::reflex_pc_latency_us.load(std::memory_order_relaxed);
        if (ll_b == BbSettings::LowLatencyBackendNvReflex) {
            const char* m_str = ll_m == BbSettings::LowLatencyBoost ? "+B"
                                : (ll_m == BbSettings::LowLatencyOn ? "" : " Off");
            if (ll_m != BbSettings::LowLatencyOff && pc_us > 0) {
                append_pipe(" | Reflex%s %.1fms", m_str, double(pc_us) / 1000.0);
            } else {
                append_pipe(" | Reflex%s", m_str[0] ? m_str : " On");
            }
        } else if (ll_b == BbSettings::LowLatencyBackendAmdAntiLag) {
            append_pipe(" | AntiLag2 %s", ll_m != BbSettings::LowLatencyOff ? "On" : "Off");
        }
        ImGui::TextColored(ImVec4(0.76f, 0.84f, 0.92f, 1.0f), "%s", pipe_buf);
    }

    // Row 3: Live CPU | GPU usage, temps, power & clocks (independently thermal-colored)
    const float real_frame_ms =
        (h.fg_active && h.base_fps > 0.5f) ? (1000.0f / h.base_fps) : now_ms;
    const float gpu_busy_pct =
        real_frame_ms > 0.05f ? std::clamp(100.0f * h.hw_gpu_busy_ms / real_frame_ms, 0.0f, 100.0f)
                              : 0.0f;
    {
        char cpu_buf[64];
        int cpos = 0;
        if (h.proc_cpu_pct >= 0 && h.sys_cpu_pct >= 0) {
            cpos = std::snprintf(cpu_buf, sizeof(cpu_buf), "CPU %d%%/%d%%", h.proc_cpu_pct,
                                 h.sys_cpu_pct);
        } else if (h.sys_cpu_pct >= 0) {
            cpos = std::snprintf(cpu_buf, sizeof(cpu_buf), "CPU %d%%", h.sys_cpu_pct);
        } else {
            cpos = std::snprintf(cpu_buf, sizeof(cpu_buf), "CPU --");
        }
        if (cpos > 0 && std::size_t(cpos) < sizeof(cpu_buf) && h.cpu_temp_c > 0) {
            cpos += std::snprintf(cpu_buf + cpos, sizeof(cpu_buf) - std::size_t(cpos), " %dC",
                                  h.cpu_temp_c);
        }
        if (cpos > 0 && std::size_t(cpos) < sizeof(cpu_buf) && h.cpu_clock_mhz > 0) {
            std::snprintf(cpu_buf + cpos, sizeof(cpu_buf) - std::size_t(cpos), " %.2fGHz",
                          double(h.cpu_clock_mhz) / 1000.0);
        }
        const ImVec4 cpu_col = (h.cpu_temp_c >= 85 || h.sys_cpu_pct >= 85)
                                   ? ImVec4(1.0f, 0.65f, 0.42f, 1.0f)
                             : (h.cpu_temp_c >= 74 || h.sys_cpu_pct >= 60)
                                   ? ImVec4(0.95f, 0.90f, 0.65f, 1.0f)
                                   : ImVec4(0.66f, 0.88f, 0.96f, 1.0f);

        char gpu_buf[64];
        ImVec4 gpu_col(0.62f, 0.92f, 0.75f, 1.0f);
        if (h.has_gpu_sensors) {
            std::snprintf(gpu_buf, sizeof(gpu_buf), "GPU %.0f%%(%d%%) %dC %.0fW %dMHz",
                          gpu_busy_pct, h.gpu_drv_util_pct, h.gpu_temp_c, h.gpu_power_w,
                          h.gpu_clock_mhz);
            gpu_col = (h.gpu_power_w >= 220.0f || h.gpu_temp_c >= 80)
                          ? ImVec4(1.0f, 0.68f, 0.42f, 1.0f)
                    : (h.gpu_power_w >= 140.0f || h.gpu_temp_c >= 70)
                          ? ImVec4(0.95f, 0.90f, 0.65f, 1.0f)
                          : ImVec4(0.62f, 0.92f, 0.75f, 1.0f);
        } else {
            std::snprintf(gpu_buf, sizeof(gpu_buf), "GPU %.0f%% Busy", gpu_busy_pct);
        }

        ImGui::TextColored(cpu_col, "%s", cpu_buf);
        ImGui::SameLine(0.0f, 0.0f);
        ImGui::TextDisabled(" | ");
        ImGui::SameLine(0.0f, 0.0f);
        ImGui::TextColored(gpu_col, "%s", gpu_buf);
    }

    // Row 4: Memory (VRAM | RAM) & Draw/Submit Counts
    {
        char mem_draw_buf[128];
        int mpos = 0;
        const auto append_mem = [&](const char* fmt, ...) {
            if (mpos < 0 || std::size_t(mpos) >= sizeof(mem_draw_buf)) {
                return;
            }
            if (mpos > 0) {
                const int sep = std::snprintf(mem_draw_buf + mpos,
                                              sizeof(mem_draw_buf) - std::size_t(mpos), " | ");
                if (sep > 0) {
                    mpos = std::min(mpos + sep, int(sizeof(mem_draw_buf) - 1));
                }
            }
            va_list ap;
            va_start(ap, fmt);
            const int n =
                std::vsnprintf(mem_draw_buf + mpos, sizeof(mem_draw_buf) - std::size_t(mpos), fmt, ap);
            va_end(ap);
            if (n > 0) {
                mpos = std::min(mpos + n, int(sizeof(mem_draw_buf) - 1));
            }
        };
        if (h.vram_proc_gb > 0.01f || h.vram_used_gb > 0.01f) {
            if (h.vram_proc_gb > 0.01f && h.vram_used_gb > h.vram_proc_gb + 0.05f) {
                append_mem("VRAM %.2f/%.1fG", h.vram_proc_gb, h.vram_used_gb);
            } else {
                append_mem("VRAM %.2fG",
                           h.vram_proc_gb > 0.01f ? h.vram_proc_gb : h.vram_used_gb);
            }
        }
        if (h.has_sys_ram && h.ram_proc_gb > 0.01f) {
            append_mem("RAM %.1f/%.1fG", h.ram_proc_gb, h.ram_sys_used_gb);
        }
        append_mem("Draws %.0f(%.0f) | Sub %.1f", h.draws_pf, h.avg_draws_pf, h.submits_pf);
        ImGui::TextDisabled("%s", mem_draw_buf);
    }

    // Row 5: Compact RHI Health Line (always in X-Ray F9, or in F8 on faults/EoP)
    const bool show_rhi_health = xray || h.faults_ps >= 1.0f || h.eop_pf >= 5.0f;
    if (show_rhi_health) {
        const ImVec4 health_col = (h.faults_ps < 10.0f && h.eop_pf < 5.0f)
                                      ? ImVec4(0.55f, 0.88f, 0.62f, 1.0f)
                                      : ImVec4(1.0f, 0.72f, 0.38f, 1.0f);
        if (bb_native_stream::Enabled()) {
            ImGui::TextColored(
                health_col,
                "RHI: Flt %.0f/s | Disp %.0f | B-Busy %.0f%% | Nat %.0f%% | Strm %.0f%% | Dsc %.0f%%",
                h.faults_ps, h.dispatches_pf, h.b_busy_pct,
                std::min(h.native_buf_pct, h.native_tex_pct), h.native_stream_pct,
                h.desc_saved_pct);
        } else {
            ImGui::TextColored(
                health_col,
                "RHI: Flt %.0f/s | Disp %.0f | B-Busy %.0f%% | Nat %.0f%% | Dsc %.0f%%",
                h.faults_ps, h.dispatches_pf, h.b_busy_pct,
                std::min(h.native_buf_pct, h.native_tex_pct), h.desc_saved_pct);
        }
    }

    ImGui::Separator();
    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(4.0f * base_scale, 1.0f * base_scale));
    if (ImGui::BeginTable("##hud_breakdown", 5,
                          ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoPadOuterX)) {
        const float col0_min_w = ImGui::CalcTextSize("  10b. RCAS Sharpen, Overlay & Flip").x;
        ImGui::TableSetupColumn("##c0", ImGuiTableColumnFlags_WidthFixed, col0_min_w);
        ImGui::TableSetupColumn("##c1", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("##c2", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("##c3", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("##c4", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableNextRow();
        ImGui::TableSetColumnIndex(0);
        ImGui::TextDisabled("CPU & GPU Breakdown");
        ImGui::TableSetColumnIndex(1);
        ImGui::TextDisabled("   Now");
        ImGui::TableSetColumnIndex(2);
        ImGui::TextDisabled("Avg 15s");
        ImGui::TableSetColumnIndex(3);
        ImGui::TextDisabled(" Share");
        ImGui::TableSetColumnIndex(4);
        ImGui::TextDisabled(" Avg %%");

        const auto row_cpu = [&](const char* label_en, float ms, float avg_ms,
                                 bool highlight = false, bool is_sleep = false) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const ImVec4 col = is_sleep      ? ImVec4(0.55f, 0.62f, 0.68f, 1.0f)
                             : highlight     ? ImVec4(1.0f, 0.82f, 0.35f, 1.0f)
                             : ms >= 1.50f   ? ImVec4(1.0f, 0.60f, 0.45f, 1.0f)
                             : ms >= 0.75f   ? ImVec4(0.95f, 0.92f, 0.75f, 1.0f)
                                             : ImVec4(0.75f, 0.78f, 0.82f, 1.0f);
            ImGui::TextColored(col, "%s", label_en);
            ImGui::TableSetColumnIndex(1);
            ImGui::TextColored(col, "%5.2f ms", ms);
            ImGui::TableSetColumnIndex(2);
            if (h.has_avg) {
                ImGui::TextDisabled("%5.2f", avg_ms);
            } else {
                ImGui::TextDisabled("  -- ");
            }
            ImGui::TableSetColumnIndex(3);
            const float f_pct = now_ms > 0.05f ? std::clamp(100.0f * ms / now_ms, 0.0f, 100.0f) : 0.0f;
            ImGui::TextDisabled("%4.0f%%", f_pct);
            ImGui::TableSetColumnIndex(4);
            if (h.has_avg) {
                const float avg_pct = h.avg_frame_ms > 0.05f
                                          ? std::clamp(100.0f * avg_ms / h.avg_frame_ms, 0.0f, 100.0f)
                                          : 0.0f;
                ImGui::TextDisabled("%5.0f%%", avg_pct);
            } else {
                ImGui::TextDisabled("   -- ");
            }
        };

        const auto row_cpu_sub = [&](const char* label_en, float ms, float avg_ms) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const ImVec4 col = ms < 0.005f ? ImVec4(0.45f, 0.49f, 0.53f, 1.0f)
                             : ms >= 0.45f ? ImVec4(0.95f, 0.85f, 0.55f, 1.0f)
                                           : ImVec4(0.62f, 0.72f, 0.80f, 1.0f);
            ImGui::TextColored(col, "%s", label_en);
            ImGui::TableSetColumnIndex(1);
            ImGui::TextColored(col, "%5.2f ms", ms);
            ImGui::TableSetColumnIndex(2);
            if (h.has_avg) {
                ImGui::TextDisabled("%5.2f", avg_ms);
            } else {
                ImGui::TextDisabled("  -- ");
            }
            ImGui::TableSetColumnIndex(3);
            const float f_pct = now_ms > 0.05f ? std::clamp(100.0f * ms / now_ms, 0.0f, 100.0f) : 0.0f;
            ImGui::TextDisabled("%4.0f%%", f_pct);
            ImGui::TableSetColumnIndex(4);
            if (h.has_avg) {
                const float avg_pct = h.avg_frame_ms > 0.05f
                                          ? std::clamp(100.0f * avg_ms / h.avg_frame_ms, 0.0f, 100.0f)
                                          : 0.0f;
                ImGui::TextDisabled("%5.0f%%", avg_pct);
            } else {
                ImGui::TextDisabled("   -- ");
            }
        };

        const auto row_gpu = [&](const char* label_en, float ms, float avg_ms,
                                 bool highlight = false) {
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const ImVec4 col = highlight     ? ImVec4(1.0f, 0.82f, 0.35f, 1.0f)
                             : ms >= 0.80f   ? ImVec4(1.0f, 0.60f, 0.45f, 1.0f)
                             : ms >= 0.35f   ? ImVec4(0.95f, 0.92f, 0.75f, 1.0f)
                                             : ImVec4(0.75f, 0.82f, 0.86f, 1.0f);
            ImGui::TextColored(col, "%s", label_en);
            ImGui::TableSetColumnIndex(1);
            ImGui::TextColored(col, "%5.2f ms", ms);
            ImGui::TableSetColumnIndex(2);
            if (h.has_avg) {
                ImGui::TextDisabled("%5.2f", avg_ms);
            } else {
                ImGui::TextDisabled("  -- ");
            }
            ImGui::TableSetColumnIndex(3);
            const float gpu_share =
                h.hw_gpu_busy_ms > 0.01f
                    ? std::clamp(100.0f * ms / h.hw_gpu_busy_ms, 0.0f, 100.0f)
                    : 0.0f;
            ImGui::TextColored(col, "%4.0f%%", gpu_share);
            ImGui::TableSetColumnIndex(4);
            if (h.has_avg) {
                const float avg_gpu_share =
                    h.avg_hw_gpu_busy_ms > 0.01f
                        ? std::clamp(100.0f * avg_ms / h.avg_hw_gpu_busy_ms, 0.0f, 100.0f)
                        : 0.0f;
                ImGui::TextDisabled("%5.0f%%", avg_gpu_share);
            } else {
                ImGui::TextDisabled("   -- ");
            }
        };

        const auto row_gpu_sub = [&](const char* label_en, BbStats::HudGpuSubCat sc) {
            const float ms = h.hw_gpu_subcat_ms[sc];
            const float avg_ms = h.avg_hw_gpu_subcat_ms[sc];
            const bool active_sub_5us = ms >= 0.0005f || avg_ms >= 0.0005f;
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const ImVec4 col = !active_sub_5us
                                   ? ImVec4(0.45f, 0.49f, 0.53f, 1.0f)
                             : ms >= 0.25f ? ImVec4(0.95f, 0.85f, 0.55f, 1.0f)
                                           : ImVec4(0.62f, 0.74f, 0.82f, 1.0f);
            ImGui::TextColored(col, "%s", label_en);
            ImGui::TableSetColumnIndex(1);
            if (ms >= 0.0005f && ms < 0.005f) {
                ImGui::TextColored(col, "<0.01 ms");
            } else {
                ImGui::TextColored(col, "%5.2f ms", ms);
            }
            ImGui::TableSetColumnIndex(2);
            if (h.has_avg) {
                if (avg_ms >= 0.0005f && avg_ms < 0.005f) {
                    ImGui::TextDisabled("<0.01");
                } else {
                    ImGui::TextDisabled("%5.2f", avg_ms);
                }
            } else {
                ImGui::TextDisabled("  -- ");
            }
            ImGui::TableSetColumnIndex(3);
            const float gpu_share =
                h.hw_gpu_busy_ms > 0.01f
                    ? std::clamp(100.0f * ms / h.hw_gpu_busy_ms, 0.0f, 100.0f)
                    : 0.0f;
            ImGui::TextDisabled("%4.0f%%", gpu_share);
            ImGui::TableSetColumnIndex(4);
            if (h.has_avg) {
                const float avg_gpu_share =
                    h.avg_hw_gpu_busy_ms > 0.01f
                        ? std::clamp(100.0f * avg_ms / h.avg_hw_gpu_busy_ms, 0.0f, 100.0f)
                        : 0.0f;
                ImGui::TextDisabled("%5.0f%%", avg_gpu_share);
            } else {
                ImGui::TextDisabled("   -- ");
            }
        };

        // CPU section (active work cleanly separated from FPS cap sleep / Gnm sync + X-Ray sub-rows)
        row_cpu("CPU 1. Game Engine (Work)",
                h.game_cpu_work_ms, h.avg_game_cpu_work_ms, h.bottleneck_kind == 1);
        if (xray && h.c1_xray_valid) {
            row_cpu_sub("  1a. Scene Prep (AdhocDraw)", h.c1_adhoc_ms, h.avg_c1_adhoc_ms);
            row_cpu_sub("  1b. World & AI (MoveMapStep)", h.c1_movemap_ms, h.avg_c1_movemap_ms);
            row_cpu_sub("  1c. Graphics & Loc (Gfx+Loc)", h.c1_gfx_loc_ms, h.avg_c1_gfx_loc_ms);
            row_cpu_sub("  1d. Physics & Cloth (Havok)", h.c1_havok_ms, h.avg_c1_havok_ms);
            row_cpu_sub("  1e. UI, Draw & Misc Tasks", h.c1_misc_ms, h.avg_c1_misc_ms);
        }
        const bool cap_sleeping =
            h.fps_cap_active > 0 && (h.fps_cap_sleep_ms >= 0.05f || h.avg_fps_cap_sleep_ms >= 0.05f);
        const bool thread_syncing =
            !cap_sleeping && (h.main_sync_wait_ms >= 0.25f || h.avg_main_sync_wait_ms >= 0.25f);
        const char* sync_row_label = cap_sleeping               ? "  FPS Cap Sleep + GnmSync"
                                   : (h.bottleneck_kind == 6)   ? "  Gnm Sync (External VSync)"
                                   : thread_syncing             ? "  Engine Thread Sync (Wait)"
                                                                : "  Gnm Frame Sync (GPU Wait)";
        const float sync_row_now = cap_sleeping
                                       ? (h.fps_cap_sleep_ms + h.gnm_wait_ms)
                                       : (h.gnm_wait_ms + (thread_syncing ? h.main_sync_wait_ms : 0.0f));
        const float sync_row_avg = cap_sleeping
                                       ? (h.avg_fps_cap_sleep_ms + h.avg_gnm_wait_ms)
                                       : (h.avg_gnm_wait_ms + (thread_syncing ? h.avg_main_sync_wait_ms : 0.0f));
        row_cpu(sync_row_label, sync_row_now, sync_row_avg, h.bottleneck_kind == 4, true);
        const bool ns_hud = bb_native_stream::Enabled();
        const bool stage_b_active = (h.b_total_ms >= 0.02f || h.avg_b_total_ms >= 0.02f);
        row_cpu(stage_b_active
                    ? (ns_hud ? "CPU 2. Native Stream (Cull & Pack)"
                              : "CPU 2. Stage A (DirectVk RHI)")
                    : (ns_hud ? "CPU 2. Native Vulkan (Unified)"
                              : "CPU 2. DirectVk RHI (Unified)"),
                h.a_total_ms, h.avg_a_total_ms, h.bottleneck_kind == 2);
        if (xray) {
            if (h.a_pipelined_breakdown) {
                row_cpu_sub(ns_hud ? "  2a. DirectVk CmdStream" : "  2a. PM4 Decode & Regs",
                            h.a_decode_pso_ms, h.avg_a_decode_pso_ms);
                row_cpu_sub(ns_hud ? "  2b. DirectPso Select" : "  2b. FastPSO Select",
                            h.a_buf_ring_ms, h.avg_a_buf_ring_ms);
                row_cpu_sub(ns_hud ? "  2c. NativeStream Pack" : "  2c. PostDraw & Pack",
                            h.a_tex_desc_ms, h.avg_a_tex_desc_ms);
                row_cpu_sub(ns_hud ? "  2d. ConstantRing" : "  2d. Ring Consts",
                            h.a_state_draw_ms, h.avg_a_state_draw_ms);
                row_cpu_sub(ns_hud ? "  2e. Cull, Batch & Sync" : "  2e. Draw Misc & Sync",
                            h.a_submit_sync_ms, h.avg_a_submit_sync_ms);
            } else {
                row_cpu_sub("  2a. Cmd Stream, Cull & FastPSO", h.a_decode_pso_ms, h.avg_a_decode_pso_ms);
                row_cpu_sub("  2b. Buffers, Vtx/Idx & Ring", h.a_buf_ring_ms, h.avg_a_buf_ring_ms);
                if (!stage_b_active || h.a_tex_desc_ms >= 0.015f || h.avg_a_tex_desc_ms >= 0.015f) {
                    row_cpu_sub("  2c. Textures & PushDesc", h.a_tex_desc_ms, h.avg_a_tex_desc_ms);
                }
                if (!stage_b_active || h.a_state_draw_ms >= 0.015f || h.avg_a_state_draw_ms >= 0.015f) {
                    row_cpu_sub("  2d. RenderPass, State & Draws", h.a_state_draw_ms, h.avg_a_state_draw_ms);
                }
                row_cpu_sub("  2e. Tasks, Copies & Sync", h.a_submit_sync_ms, h.avg_a_submit_sync_ms);
            }
        }
        if (stage_b_active) {
            row_cpu(ns_hud ? "CPU 3. Vulkan Record (Native)" : "CPU 3. Stage B (Vulkan Record)",
                    h.b_total_ms, h.avg_b_total_ms, h.bottleneck_kind == 3);
            if (xray) {
                row_cpu_sub("  3a. Buffers, Vtx/Idx & VRAM", h.b_buffers_ms, h.avg_b_buffers_ms);
                row_cpu_sub("  3b. Textures & PushDesc", h.b_tex_desc_ms, h.avg_b_tex_desc_ms);
                row_cpu_sub("  3c. RenderPass, State & Draws", h.b_state_pass_ms, h.avg_b_state_pass_ms);
                row_cpu_sub("  3d. Async Tasks & Copies", h.b_tasks_ms, h.avg_b_tasks_ms);
                row_cpu_sub(ns_hud ? "  3e. Stream & UI Bridge" : "  3e. Pipe Packet & Regs",
                            h.b_packet_misc_ms, h.avg_b_packet_misc_ms);
            }
        }

        // Full 10-pass + 21-subpass Hardware GPU Render Pass Breakdown
        static constexpr std::array<const char*, BbStats::GpuCat_Count> kPassLabels = {{
            "GPU 1. Shadow Maps (CSM/VSM)",
            "GPU 2. G-Buffer (3D & Foliage)",
            "GPU 3. SSAO (Ambient Occlusion)",
            "GPU 4. Deferred PBR & Sky/Fog",
            "GPU 5. SSR Reflections & Mips",
            "GPU 6. Forward Alpha (Hair/VFX)",
            "GPU 7. Compute & Copies (HLE)",
            "GPU 8. Native Post-FX (Vulkan)",
            "GPU 9. Anti-Aliasing / Upscaler",
            "GPU 10. Scaleform UI & Present",
        }};
        const bool native_pfx_now = BbSettings::NativePostFxActive();
        for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
            const char* pass_label =
                (c == BbStats::GpuCat_PostFxYebis && !native_pfx_now)
                    ? "GPU 8. Yebis 2 Post-FX (Legacy)"
                    : kPassLabels[c];
            row_gpu(pass_label, h.hw_gpu_cat_ms[c],
                    h.avg_hw_gpu_cat_ms[c],
                    c == h.top_gpu_cat && h.hw_gpu_cat_ms[c] >= 0.25f);
            if (!xray) {
                continue;
            }
            switch (c) {
            case BbStats::GpuCat_Shadows:
                row_gpu_sub("  1a. 4096x4096 CSM & Spot Depth", BbStats::GpuSub_Shadow_CascadeAtlas);
                row_gpu_sub("  1b. VSM Blur & Screen-Space PCF", BbStats::GpuSub_Shadow_VsmAndPcf);
                break;
            case BbStats::GpuCat_GBuffer:
                row_gpu_sub("  2a. World & Character (6-MRT)", BbStats::GpuSub_GBuf_WorldAndChr);
                row_gpu_sub("  2b. Foliage & Cutout (2-Sided)", BbStats::GpuSub_GBuf_FoliageAndCloth);
                break;
            case BbStats::GpuCat_Ssao:
                row_gpu_sub("  3a. SSAO Raw Gen & Reproject", BbStats::GpuSub_Ssao_GenReproj);
                row_gpu_sub("  3b. SSAO Bilateral Upscale/Blur", BbStats::GpuSub_Ssao_BilateralBlur);
                break;
            case BbStats::GpuCat_DeferredLight:
                row_gpu_sub("  4a. Sun/IBL & Local Point Lights", BbStats::GpuSub_Def_DirectLocalPbr);
                row_gpu_sub("  4b. Sky Dome, Fog & Light Shafts", BbStats::GpuSub_Def_SkyFogShafts);
                if (s.ssgi_enabled.load(std::memory_order_relaxed) ||
                    h.hw_gpu_subcat_ms[BbStats::GpuSub_Def_Ssgi] >= 0.005f) {
                    row_gpu_sub("  4c. Half-Res SSGI Bounce", BbStats::GpuSub_Def_Ssgi);
                }
                break;
            case BbStats::GpuCat_Ssr:
                row_gpu_sub("  5a. Half-Res SSR Raymarching", BbStats::GpuSub_Ssr_Raymarch);
                row_gpu_sub("  5b. Hi-Z Depth & Glossy Mips", BbStats::GpuSub_Ssr_HiZAndMips);
                break;
            case BbStats::GpuCat_ForwardAlpha:
                row_gpu_sub("  6a. Hair, Blood, Cloth & Water", BbStats::GpuSub_Fwd_HairClothAlpha);
                row_gpu_sub("  6b. Soft Particles & Flipbook VFX", BbStats::GpuSub_Fwd_SoftParticles);
                break;
            case BbStats::GpuCat_ComputeCopies:
                row_gpu_sub("  7a. GPU Particle Sim & Compute", BbStats::GpuSub_Comp_ParticlesCs);
                row_gpu_sub("  7b. Buffer/Image Copies & HLE", BbStats::GpuSub_Comp_CopiesAndHle);
                break;
            case BbStats::GpuCat_PostFxYebis:
                row_gpu_sub("  8a. Depth of Field (Bokeh/CoC)", BbStats::GpuSub_Post_DoF);
                row_gpu_sub("  8b. Motion Blur (Vel & Blur)", BbStats::GpuSub_Post_MotionBlur);
                row_gpu_sub("  8c. Bloom, Emissive Glow & Glare", BbStats::GpuSub_Post_BloomGlare);
                row_gpu_sub("  8d. HDR->LDR Tonemap & 3D LUT", BbStats::GpuSub_Post_TonemapLut);
                break;
            case BbStats::GpuCat_AntiAliasing:
                break;
            case BbStats::GpuCat_UiPresent:
                row_gpu_sub("  10a. Scaleform Game HUD & Menus", BbStats::GpuSub_Ui_ScaleformHud);
                row_gpu_sub("  10b. RCAS Sharpen, Overlay & Flip", BbStats::GpuSub_Ui_RcasPresent);
                break;
            default:
                break;
            }
        }

        // Total Hardware GPU Busy + Mid-Frame Bubble + Inter-Frame Wait
        row_cpu("HW GPU Total Busy (All Passes)",
                h.hw_gpu_busy_ms, h.avg_hw_gpu_busy_ms, h.bottleneck_kind == 0);
        row_cpu("  HW GPU Mid-Frame Bubble",
                h.hw_gpu_gap_ms, h.avg_hw_gpu_gap_ms, false, true);
        row_cpu("  HW GPU Inter-Frame Wait",
                h.hw_gpu_inter_gap_ms, h.avg_hw_gpu_inter_gap_ms, false, true);

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();
    ImGui::Separator();
    const ImVec4 limit_col = (h.bottleneck_kind == 5 || h.bottleneck_kind == 6)
                                 ? ImVec4(0.55f, 0.90f, 0.68f, 1.0f)
                                 : ImVec4(1.0f, 0.78f, 0.28f, 1.0f);
    ImGui::TextColored(
        limit_col,
        "LIMIT: %s (%.2f ms | Avg %.2f)",
        h.bottleneck_en, h.bottleneck_ms,
        h.avg_bottleneck_ms);
    ImGui::SetWindowFontScale(1.0f);
    ImGui::End();
}

// Converts an SDR sRGB color + alpha to the active swapchain color space (sRGB or HDR10 PQ).
ImU32 SwapchainCol32(u8 r, u8 g, u8 b, float alpha) {
    const float af = std::clamp(alpha, 0.0f, 1.0f);
    const auto& cfg = BbSettings::Get();
    if (!cfg.hdr_swapchain_active.load(std::memory_order_relaxed)) {
        return IM_COL32(r, g, b, static_cast<int>(af * 255.0f + 0.5f));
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

} // namespace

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
        if (walk_pass && (kc == SDLK_W || kc == SDLK_A || kc == SDLK_S || kc == SDLK_D ||
                          kc == SDLK_LALT)) {
            // Keep WASD + Left Alt out of ImGui while menu walk-through is active so
            // ImGuiConfigFlags_NavEnableKeyboard (NavWindowingToggleLayer) never steals focus on Alt release.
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
    const bool coop = initialized && BbCoopHud::UpdateVisible();
    const bool lamp_fade = BbLampBonfire::GetFadeAlpha() > 0.001f;
    return initialized && (menu_open || prompt_active || banner_active || lamp_fade ||
                           ToastActiveNow() || ShaderCompilePillActiveNow() ||
                           BbSettings::Get().show_fps || coop);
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
        return (log_sec && log_sec[0] != '\0') ||
               (hud_file && hud_file[0] != '\0' && hud_file[0] != '0');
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
        AsyncTelemetryWorker::Get().WakeForSensors();
    }
    if (hud_telemetry) {
        UpdateHudBreakdown(g_hud);
        TickAbTelemetrySnapshot(g_hud);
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
        const float pw = std::clamp(cfg.hdr_paper_white.load(std::memory_order_relaxed), 80.0f, 500.0f);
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
    if (menu_open || prompt_active || banner_active) {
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
            const char* label =
                BbSettings::MenuText("Compiling shaders...", "Компиляция шейдеров...");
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

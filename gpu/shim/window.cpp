// bbport: SDL3 window for the Vulkan swapchain (X11 or Wayland).
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi1_6.h>
#endif
#include "bbgpu.h"
#include <SDL3/SDL.h>
#include "common/assert.h"
#include "common/logging/log.h"
#include "sdl_window.h"
#include "bbport_cheats.h"
#include "bbport_cursor.h"
#include "bbport_frame_rate.h"
#include "bbport_game_menu.h"
#include "bbport_guest_hooks.h"
#include "bbport_overlay.h"
#include "bbport_remo_seam.h"
#include "bbport_settings.h"
#include "bbport_toggles.h"
#include "bbport_ui_sfx.h"


extern "C" int runtime_pad_prompt_device(void);

namespace {
std::array<std::atomic<BbGpuEventFilter>, 4> event_filters{};
std::atomic<Frontend::WindowSDL*> g_active_window{nullptr};
std::atomic<bool> g_menu_cursor_active{false};
std::mutex g_queued_ime_mutex;
std::string g_queued_ime_text;

bool IsGamepadInputActive() {
    const int ctrl = BbSettings::Get().control_type.load(std::memory_order_relaxed);
    if (BbSettings::IsGamepadControlType(ctrl)) {
        return true;
    }
    if (ctrl == BbSettings::ControlAuto) {
        const int dev = runtime_pad_prompt_device();
        return dev == 0 || dev == 1;
    }
    return false;
}

bool FilteredByModule(const SDL_Event* event, SDL_Window* window) {
    for (const auto& slot : event_filters) {
        const BbGpuEventFilter filter = slot.load(std::memory_order_acquire);
        if (filter && filter(event, window)) {
            return true;
        }
    }
    return false;
}
} // namespace

extern "C" int bbgpu_menu_cursor_active(void) {
    return g_menu_cursor_active.load(std::memory_order_relaxed) ? 1 : 0;
}

extern "C" void bbgpu_add_event_filter(BbGpuEventFilter filter) {
    for (auto& slot : event_filters) {
        BbGpuEventFilter expected = nullptr;
        if (slot.compare_exchange_strong(expected, filter)) {
            return;
        }
    }
}

namespace {
std::array<std::atomic<BbGpuPointerQuery>, 4> pointer_queries{};
std::array<std::atomic<BbGpuPadFilter>, 4> pad_filters{};

template <typename T>
void AddTo(std::array<std::atomic<T>, 4>& slots, T value) {
    for (auto& slot : slots) {
        T expected = nullptr;
        if (slot.compare_exchange_strong(expected, value)) {
            return;
        }
    }
}
} // namespace

extern "C" void bbgpu_add_pointer_query(BbGpuPointerQuery query) {
    AddTo(pointer_queries, query);
}

extern "C" int bbgpu_pointer_wanted(void) {
    for (const auto& slot : pointer_queries) {
        const BbGpuPointerQuery query = slot.load(std::memory_order_acquire);
        if (query && query()) {
            return 1;
        }
    }
    return 0;
}

extern "C" void bbgpu_add_pad_filter(BbGpuPadFilter filter) {
    AddTo(pad_filters, filter);
}

extern "C" void bbgpu_filter_pad(uint32_t* buttons, uint8_t* sticks) {
    // Fallback video skip if the host pad sample did not already stop an active video.
    if (buttons && bbgpu_video_active()) {
        static bool was_down = false;
        const bool* k = SDL_WasInit(SDL_INIT_VIDEO) ? SDL_GetKeyboardState(nullptr) : nullptr;
        const bool down = (k && (k[SDL_SCANCODE_RETURN] || k[SDL_SCANCODE_KP_ENTER] ||
                                 k[SDL_SCANCODE_ESCAPE])) ||
                          ((*buttons & 0x8u) != 0);
        if (down && !was_down && bbgpu_video_skip()) {
            *buttons = (*buttons & ~(0x2000u | 0x4000u)) | 0x8u;
        }
        was_down = down;
    }
    for (const auto& slot : pad_filters) {
        if (const BbGpuPadFilter filter = slot.load(std::memory_order_acquire)) {
            filter(buttons, sticks);
        }
    }
    BbCheats::FilterPadInput(buttons, sticks);

    // Optional headless autonomous benchmark autoload (`BB_AUTOBENCH_AUTOLOAD=1`):
    // pulses Cross on title / main menu to enter Continue, then permanently disarms as soon
    // as an in-world position is active so the character stands completely still.
    static const bool autobench_autoload = [] {
        const char* env = std::getenv("BB_AUTOBENCH_AUTOLOAD");
        return env && env[0] == '1';
    }();
    if (autobench_autoload && buttons) {
        static std::atomic<bool> autoload_disarmed{false};
        if (!autoload_disarmed.load(std::memory_order_relaxed)) {
            if (!BbGuestHooks::CurrentLocationTelemetrySuffix().empty()) {
                autoload_disarmed.store(true, std::memory_order_relaxed);
            } else {
                const std::uint64_t ms = BbFrameRate::NowMonotonicNs() / 1'000'000ull;
                if (((ms / 150ull) % 6ull) == 0ull) {
                    *buttons |= 0x4000u; // Cross
                }
            }
        }
    }
}

namespace BbOverlay::Detail {
void RequestCleanWindowQuit() noexcept {
    SDL_Event ev{};
    ev.type = SDL_EVENT_QUIT;
    SDL_PushEvent(&ev);
}
} // namespace BbOverlay::Detail

namespace Frontend {

namespace {

// Issue #69: the monitor the window (and fullscreen) goes to. BB_DISPLAY: its number in SDL's
// order (1, 2, ...; bb-gpu-capabilities --displays lists them) or a part of its name; without it
// SDL's primary display. The monitors are logged so a report says which one was taken.
SDL_DisplayID ChooseDisplay() {
    const SDL_DisplayID primary = SDL_GetPrimaryDisplay();
    const char* wanted = std::getenv("BB_DISPLAY");
    int count = 0;
    SDL_DisplayID* ids = SDL_GetDisplays(&count);
    SDL_DisplayID chosen = 0;
    if (wanted && *wanted) {
        char* end = nullptr;
        const long number = std::strtol(wanted, &end, 10);
        if (end && *end == '\0') {
            if (number >= 1 && number <= count) {
                chosen = ids[number - 1];
            }
        } else {
            for (int i = 0; i < count && !chosen; ++i) {
                const char* name = SDL_GetDisplayName(ids[i]);
                if (name && strcasestr(name, wanted)) {
                    chosen = ids[i];
                }
            }
        }
    }
    const SDL_DisplayID display = chosen ? chosen : primary;
    for (int i = 0; i < count; ++i) {
        const char* name = SDL_GetDisplayName(ids[i]);
        const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(ids[i]);
        const int hz = (mode && mode->refresh_rate > 1.0f) ? int(std::lround(mode->refresh_rate)) : 0;
        if (hz > 0) {
            std::printf("Display %d: %s %dx%d @ %d Hz%s%s\n", i + 1, name ? name : "?", mode ? mode->w : 0,
                        mode ? mode->h : 0, hz, ids[i] == primary ? " (primary)" : "",
                        ids[i] == display ? " <- the game's (BB_DISPLAY)" : "");
        } else {
            std::printf("Display %d: %s %dx%d%s%s\n", i + 1, name ? name : "?", mode ? mode->w : 0,
                        mode ? mode->h : 0, ids[i] == primary ? " (primary)" : "",
                        ids[i] == display ? " <- the game's (BB_DISPLAY)" : "");
        }
    }
    if (wanted && *wanted && !chosen) {
        std::printf("Display: BB_DISPLAY=%s matches none, the primary one is used\n", wanted);
    }
    SDL_free(ids);
    return display;
}

// The monitor the window is on, in pixels and Hz: Auto aspect ratio and FPS Limit follow it.
void TellMonitorDisplay(SDL_DisplayID display) {
    if (const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(display)) {
        const float density = mode->pixel_density > 0.0f ? mode->pixel_density : 1.0f;
        const int hz = (mode->refresh_rate >= 29.5f && mode->refresh_rate <= 1000.5f)
                           ? int(std::lround(mode->refresh_rate))
                           : 0;
        BbSettings::SetMonitor(int(mode->w * density + 0.5f), int(mode->h * density + 0.5f), hz);
    }
}

void TellMonitor(SDL_Window* window) {
    TellMonitorDisplay(SDL_GetDisplayForWindow(window));
}

} // namespace

WindowSDL::WindowSDL(s32 width_, s32 height_, const char* title) : width{width_}, height{height_} {
    // Wayland taskbar icon association: matches ~/.local/share/applications/bloodborne-vulkan.desktop.
    SDL_SetHint(SDL_HINT_APP_ID, "bloodborne-vulkan");
    // Enable HIDAPI Steam Controller & Steam Virtual Gamepad detection by default (Issue #65).
    // SDL_SetHint uses normal priority, so user environment variables still take precedence.
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI_STEAM, "1");
    SDL_SetHint("SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD", "1");
    // Gamepads are sampled by runtime_pad.c; their events are pumped here with the window's.
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        UNREACHABLE_MSG("Failed to initialize SDL video: {}", SDL_GetError());
    }
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING, title);
    const SDL_DisplayID display = ChooseDisplay();
    TellMonitorDisplay(display);
    const int init_mode = BbSettings::Get().window_mode.load(std::memory_order_relaxed);
    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS,
                init_mode == BbSettings::WindowModeFullscreen ? "1" : "0");
    const BbSettings::OutputSize init_out = BbSettings::CurrentOutput();
    const s32 init_w = init_out.width > 0 ? init_out.width : width_;
    const s32 init_h = init_out.height > 0 ? init_out.height : height_;
    float init_density = 1.0f;
    if (const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(display);
        mode && mode->pixel_density > 1.0f) {
        init_density = mode->pixel_density;
    }
    const s32 init_logical_w = std::max<s32>(320, s32(std::lround(double(init_w) / init_density)));
    const s32 init_logical_h = std::max<s32>(200, s32(std::lround(double(init_h) / init_density)));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(display));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER, SDL_WINDOWPOS_CENTERED_DISPLAY(display));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, init_logical_w);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, init_logical_h);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_RESIZABLE_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_BORDERLESS_BOOLEAN,
                           init_mode == BbSettings::WindowModeBorderless);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_VULKAN_BOOLEAN, true);
    SDL_SetBooleanProperty(props, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN,
                           init_mode != BbSettings::WindowModeWindowed);
    base_title = title;
    window = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
    ASSERT_MSG(window, "Failed to create window: {}", SDL_GetError());
    applied_window_mode = init_mode;
    applied_output_w = init_w;
    applied_output_h = init_h;
    g_active_window.store(this, std::memory_order_release);
    // The cursor over the game: the port's own (BB_CURSOR=0: the system's).
    if (SDL_Cursor* cursor = BbCursor::Create()) {
        SDL_SetCursor(cursor);
    }

    const char* driver = SDL_GetCurrentVideoDriver();
    const SDL_PropertiesID wp = SDL_GetWindowProperties(window);
    if (driver && !std::strcmp(driver, "windows")) {
        window_info.type = WindowSystemType::Windows;
        window_info.display_connection = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WIN32_INSTANCE_POINTER, nullptr);
        window_info.render_surface = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
    } else if (driver && !std::strcmp(driver, "x11")) {
        window_info.type = WindowSystemType::X11;
        window_info.display_connection = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_X11_DISPLAY_POINTER, nullptr);
        window_info.render_surface = reinterpret_cast<void*>(SDL_GetNumberProperty(wp, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0));
    } else if (driver && !std::strcmp(driver, "wayland")) {
        window_info.type = WindowSystemType::Wayland;
        window_info.display_connection = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, nullptr);
        window_info.render_surface = SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, nullptr);
    } else {
        UNREACHABLE_MSG("Unsupported SDL video driver {}", driver ? driver : "(none)");
    }
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    width = w;
    height = h;
    LOG_INFO(Frontend, "Window {}x{} on {}", w, h, driver);
    TellMonitor(window);
    ReadHdrLevels();
}

void WindowSDL::ReadHdrLevels() {
    if (!window) {
        return;
    }
    const SDL_PropertiesID wp = SDL_GetWindowProperties(window);
    bool hdr_on = SDL_GetBooleanProperty(wp, SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, false);
    const float sdr_white =
        SDL_GetFloatProperty(wp, SDL_PROP_WINDOW_SDR_WHITE_LEVEL_FLOAT, 0.0f) * 80.0f;
    const float headroom = SDL_GetFloatProperty(wp, SDL_PROP_WINDOW_HDR_HEADROOM_FLOAT, 0.0f);
    float peak = (sdr_white > 0.0f && headroom > 1.01f) ? (sdr_white * headroom) : 0.0f;
#ifdef _WIN32
    // Fallback / calibration query via dxgi.dll IDXGIOutput6::GetDesc1 (captures Windows 11 HDR
    // Calibration app MaxLuminance when SDL3 does not advertise headroom directly).
    if (peak < 300.0f) {
        HWND hwnd = static_cast<HWND>(
            SDL_GetPointerProperty(wp, SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
        HMONITOR target_mon = hwnd ? MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) : nullptr;
        if (HMODULE dxgi_mod = LoadLibraryW(L"dxgi.dll")) {
            using CreateFactoryFn = HRESULT(WINAPI*)(REFIID, void**);
            auto create_factory = reinterpret_cast<CreateFactoryFn>(
                GetProcAddress(dxgi_mod, "CreateDXGIFactory1"));
            IDXGIFactory1* factory = nullptr;
            if (create_factory &&
                SUCCEEDED(create_factory(__uuidof(IDXGIFactory1),
                                         reinterpret_cast<void**>(&factory))) &&
                factory) {
                for (UINT ai = 0; peak < 300.0f; ++ai) {
                    IDXGIAdapter1* adapter = nullptr;
                    if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND || !adapter) {
                        break;
                    }
                    for (UINT oi = 0; peak < 300.0f; ++oi) {
                        IDXGIOutput* output = nullptr;
                        if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND || !output) {
                            break;
                        }
                        IDXGIOutput6* output6 = nullptr;
                        if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6),
                                                             reinterpret_cast<void**>(&output6))) &&
                            output6) {
                            DXGI_OUTPUT_DESC1 desc1{};
                            if (SUCCEEDED(output6->GetDesc1(&desc1)) &&
                                (!target_mon || desc1.Monitor == target_mon)) {
                                if (desc1.ColorSpace ==
                                    DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
                                    hdr_on = true;
                                }
                                if (desc1.MaxLuminance >= 300.0f && desc1.MaxLuminance <= 4000.0f) {
                                    peak = desc1.MaxLuminance;
                                }
                            }
                            output6->Release();
                        }
                        output->Release();
                    }
                    adapter->Release();
                }
                factory->Release();
            }
            FreeLibrary(dxgi_mod);
        }
    }
#endif
    auto& s = BbSettings::Get();
    s.display_hdr_enabled.store(hdr_on, std::memory_order_relaxed);
    s.display_sdr_white_nits.store(sdr_white, std::memory_order_relaxed);
    s.display_hdr_peak_nits.store(peak, std::memory_order_relaxed);
    if (!s.hdr_peak_chosen.load(std::memory_order_relaxed)) {
        const float auto_peak =
            (peak >= 300.0f && peak <= 4000.0f) ? (std::round(peak / 10.0f) * 10.0f) : 1000.0f;
        s.hdr_peak_nits.store(std::clamp(auto_peak, 300.0f, 4000.0f), std::memory_order_relaxed);
    }
    if (sdr_white >= 80.0f && sdr_white <= 500.0f) {
        const float rounded_white = std::clamp(std::round(sdr_white / 10.0f) * 10.0f, 80.0f, 500.0f);
        if (!s.hdr_paper_white_chosen.load(std::memory_order_relaxed)) {
            s.hdr_paper_white.store(rounded_white, std::memory_order_relaxed);
        }
        if (!s.hdr_ui_nits_chosen.load(std::memory_order_relaxed)) {
            s.hdr_ui_nits.store(rounded_white, std::memory_order_relaxed);
        }
    }
    if (hdr_on && peak > 0.0f) {
        std::printf("Display: OS HDR active (SDR white %.0f nits, peak %.0f nits)\n",
                    double(sdr_white), double(peak));
    }
}

void WindowSDL::RefreshHdrLevels() {
    auto& s = BbSettings::Get();
    const float cached_peak = s.display_hdr_peak_nits.load(std::memory_order_relaxed);
    if (!s.hdr_peak_chosen.load(std::memory_order_relaxed)) {
        const float auto_peak = (cached_peak >= 300.0f && cached_peak <= 4000.0f)
                                    ? (std::round(cached_peak / 10.0f) * 10.0f)
                                    : 1000.0f;
        s.hdr_peak_nits.store(std::clamp(auto_peak, 300.0f, 4000.0f), std::memory_order_relaxed);
    }
}

WindowSDL::~WindowSDL() {
    WindowSDL* expected = this;
    g_active_window.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    SDL_DestroyWindow(window);
}

void WindowSDL::BeginTextInput(const std::string& initial, const std::string& prompt) {
    std::string prefill;
    {
        std::scoped_lock qlock{g_queued_ime_mutex};
        if (!g_queued_ime_text.empty()) {
            prefill = std::move(g_queued_ime_text);
            g_queued_ime_text.clear();
        }
    }
    std::scoped_lock lock{text_mutex};
    text = !prefill.empty() ? prefill : initial;
    text_prompt = prompt;
    text_state = 0;
    text_stop_requested.store(false, std::memory_order_relaxed);
    text_requested = true;
}

int WindowSDL::PollTextInput(std::string& out) {
    std::scoped_lock lock{text_mutex};
    out = text;
    return text_state;
}

bool WindowSDL::SubmitOrQueueTextInput(const std::string& value) {
    if (WindowSDL* win = g_active_window.load(std::memory_order_acquire)) {
        std::scoped_lock lock{win->text_mutex};
        if (win->text_active || win->text_requested.load(std::memory_order_relaxed)) {
            win->text = value;
            win->text_state = 1; // confirmed
            win->text_active = false;
            win->text_requested.store(false, std::memory_order_relaxed);
            win->text_stop_requested.store(true, std::memory_order_release);
            BbOverlay::SetTextPrompt(false, "", "");
            return true;
        }
    }
    std::scoped_lock qlock{g_queued_ime_mutex};
    g_queued_ime_text = value;
    return false;
}

bool WindowSDL::ConfirmTextInput() {
    if (WindowSDL* win = g_active_window.load(std::memory_order_acquire)) {
        bool closed = false;
        {
            std::scoped_lock lock{win->text_mutex};
            if (win->text_active || win->text_requested.load(std::memory_order_relaxed)) {
                win->text_state = 1; // confirmed
                win->text_active = false;
                win->text_requested.store(false, std::memory_order_relaxed);
                win->text_stop_requested.store(true, std::memory_order_release);
                closed = true;
            }
        }
        if (closed) {
            BbOverlay::SetTextPrompt(false, "", "");
            return true;
        }
    }
    return false;
}

bool WindowSDL::CancelTextInput() {
    if (WindowSDL* win = g_active_window.load(std::memory_order_acquire)) {
        bool closed = false;
        {
            std::scoped_lock lock{win->text_mutex};
            if (win->text_active || win->text_requested.load(std::memory_order_relaxed)) {
                win->text_state = 2; // cancelled
                win->text_active = false;
                win->text_requested.store(false, std::memory_order_relaxed);
                win->text_stop_requested.store(true, std::memory_order_release);
                closed = true;
            }
        }
        if (closed) {
            BbOverlay::SetTextPrompt(false, "", "");
            return true;
        }
    }
    return false;
}

std::string WindowSDL::QueuedTextInput() {
    std::scoped_lock qlock{g_queued_ime_mutex};
    return g_queued_ime_text;
}

void WindowSDL::ClearQueuedTextInput() {
    std::scoped_lock qlock{g_queued_ime_mutex};
    g_queued_ime_text.clear();
}

void WindowSDL::TakeMouse(double& dx, double& dy, int& up, int& down) {
    u32 ev_cnt = 0;
    {
        std::scoped_lock lock{mouse_mutex};
        dx = mouse_dx;
        dy = mouse_dy;
        up = wheel_up;
        down = wheel_down;
        ev_cnt = mouse_pending_events;
        mouse_dx = mouse_dy = 0;
        wheel_up = wheel_down = 0;
        mouse_pending_events = 0;
    }
    const u64 now_ms = SDL_GetTicks();
    static std::atomic<u64> last_nonzero_poll_ms{0};
    if (dx != 0.0 || dy != 0.0 || ev_cnt > 0) {
        last_nonzero_poll_ms.store(now_ms, std::memory_order_relaxed);
        BbStats::mouse_active_polls.fetch_add(1, std::memory_order_relaxed);
        std::uint32_t cur_min = BbStats::mouse_ev_per_poll_min.load(std::memory_order_relaxed);
        while (ev_cnt < cur_min && !BbStats::mouse_ev_per_poll_min.compare_exchange_weak(
                                       cur_min, ev_cnt, std::memory_order_relaxed)) {
        }
        std::uint32_t cur_max = BbStats::mouse_ev_per_poll_max.load(std::memory_order_relaxed);
        while (ev_cnt > cur_max && !BbStats::mouse_ev_per_poll_max.compare_exchange_weak(
                                       cur_max, ev_cnt, std::memory_order_relaxed)) {
        }
    } else if (mouse_captured.load(std::memory_order_relaxed)) {
        const u64 prev_ms = last_nonzero_poll_ms.load(std::memory_order_relaxed);
        if (prev_ms != 0 && now_ms >= prev_ms && (now_ms - prev_ms) <= 45) {
            BbStats::mouse_zero_polls_moving.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

void WindowSDL::WaitEvents(s32 timeout_ms) {
    static const bool legacy_delay = [] {
        const char* env = std::getenv("BB_WINDOW_POLL_DELAY");
        return env && env[0] == '1' && env[1] == '\0';
    }();
    if (legacy_delay) {
        SDL_Delay(2);
        return;
    }
    SDL_WaitEventTimeout(nullptr, timeout_ms);
}

// Mouse look: relative mode while the window holds the mouse (runtime_pad.c turns its motion into
// the right stick). Motion from before is dropped, so taking the mouse does not turn the camera.
void WindowSDL::CaptureMouse(bool capture) {
    if (capture == mouse_captured.load(std::memory_order_relaxed)) {
        return;
    }
    if (!SDL_SetWindowRelativeMouseMode(window, capture) && capture) {
        std::printf("Mouse look: relative mouse mode failed: %s\n", SDL_GetError());
        return;
    }
    {
        std::scoped_lock lock{mouse_mutex};
        mouse_dx = mouse_dy = 0;
        wheel_up = wheel_down = 0;
        mouse_pending_events = 0;
    }
    mouse_captured.store(capture, std::memory_order_relaxed);
    if (capture) {
        capture_settle_ms = SDL_GetTicks() + 100;
    }
    static bool told;
    if (capture && !told) {
        told = true;
        std::printf("Mouse look: on (F1 releases the mouse, a click takes it again)\n");
    }
}

void WindowSDL::UpdateTextTitle() {
    const std::string title = text_active ? base_title + " \u2014 " + text_prompt + ": " + text + "_  (Enter = OK, Esc = cancel)"
                                          : base_title;
    SDL_SetWindowTitle(window, title.c_str());
    BbOverlay::SetTextPrompt(text_active, text_prompt, text);
}

// Mouse: the window holds the pointer (confined, and relative for looking) whenever it has focus, in
// the game's menus and its pointer menus too (the mouse must not leave the window mid-game). F1 lets
// it go (to use another window), a click or F1 again takes it back.
static bool mouse_user_released = false;
static bool mouse_grabbed = false;

bool WindowSDL::PollEvents() {
    BbStats::mouse_window_wakeups.fetch_add(1, std::memory_order_relaxed);
    const u64 poll_ticks = SDL_GetTicks();
    const bool overlay_active = BbOverlay::CapturesInput();
    bool do_housekeeping = (poll_ticks - last_housekeeping_ms >= 4) ||
                           text_requested.load(std::memory_order_relaxed) ||
                           text_stop_requested.load(std::memory_order_relaxed) ||
                           capture_requested.load(std::memory_order_relaxed) ||
                           overlay_active || text_active;
    if (text_stop_requested.exchange(false, std::memory_order_acq_rel)) {
        std::scoped_lock lock{text_mutex};
        SDL_StopTextInput(window);
        UpdateTextTitle();
    }
    if (text_requested.load(std::memory_order_relaxed)) {
        std::scoped_lock lock{text_mutex};
        if (text_requested.exchange(false, std::memory_order_relaxed)) { // SDL text input must be toggled from the window thread
            text_active = true;
            SDL_StartTextInput(window);
            UpdateTextTitle();
        }
    }
    if (do_housekeeping && !text_active) {
        BbOverlay::UpdateTextInput(window);
    }
    // A game module's menu wants the mouse as a pointer (bbgpu_add_pointer_query).
    bool pointer = do_housekeeping ? (bbgpu_pointer_wanted() != 0) : pointer_shown;
    bool refreshed_pointer = do_housekeeping;
    SDL_Event event;
    while (SDL_PollEvent(&event)) {
        if (event.type != SDL_EVENT_MOUSE_MOTION) {
            do_housekeeping = true;
            if (!refreshed_pointer) {
                pointer = bbgpu_pointer_wanted() != 0;
                refreshed_pointer = true;
            }
        }
        const int cursor_mode =
            std::clamp(BbSettings::Get().menu_mouse_cursor.load(std::memory_order_relaxed),
                       0, BbSettings::MenuCursorCount - 1);
        const bool overlay_or_text_now = BbOverlay::CapturesInput() || text_active;
        const bool captured_now = mouse_captured.load(std::memory_order_relaxed);
        if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
            (event.type == SDL_EVENT_GAMEPAD_AXIS_MOTION &&
             std::abs(int(event.gaxis.value)) > 8000)) {
            auto_cursor_awake = false;
            auto_wake_accum = 0.0f;
        } else if (event.type == SDL_EVENT_MOUSE_MOTION) {
            if (!captured_now && !overlay_or_text_now) {
                if (cursor_mode == BbSettings::MenuCursorAuto && !auto_cursor_awake) {
                    auto_wake_accum += std::hypot(event.motion.xrel, event.motion.yrel);
                    if (auto_wake_accum >= 5.0f) {
                        auto_cursor_awake = true;
                        auto_wake_accum = 0.0f;
                        last_mouse_motion_ms = SDL_GetTicks();
                    }
                } else if (cursor_mode != BbSettings::MenuCursorOff) {
                    last_mouse_motion_ms = SDL_GetTicks();
                }
            } else {
                last_mouse_motion_ms = SDL_GetTicks();
            }
        } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN ||
                   event.type == SDL_EVENT_MOUSE_BUTTON_UP ||
                   event.type == SDL_EVENT_MOUSE_WHEEL) {
            if (!captured_now && !overlay_or_text_now &&
                cursor_mode == BbSettings::MenuCursorAuto) {
                auto_cursor_awake = true;
                auto_wake_accum = 0.0f;
            }
            if (cursor_mode != BbSettings::MenuCursorOff || overlay_or_text_now) {
                last_mouse_motion_ms = SDL_GetTicks();
            }
        }
        if (pointer && !overlay_or_text_now && !captured_now) {
            const bool active_now =
                cursor_mode == BbSettings::MenuCursorOn ||
                (cursor_mode == BbSettings::MenuCursorAuto && auto_cursor_awake);
            g_menu_cursor_active.store(active_now, std::memory_order_relaxed);
        } else {
            g_menu_cursor_active.store(false, std::memory_order_relaxed);
        }
        if (FilteredByModule(&event, window)) {
            continue;
        }
        if (event.type == SDL_EVENT_MOUSE_MOTION) {
            const u64 ev_ticks = last_mouse_motion_ms;
            // Just taken: the pointer's jump into relative mode is not a turn of the camera.
            if (mouse_captured.load(std::memory_order_relaxed) && ev_ticks >= capture_settle_ms) {
                {
                    std::scoped_lock lock{mouse_mutex};
                    mouse_dx += event.motion.xrel;
                    mouse_dy += event.motion.yrel;
                    ++mouse_pending_events;
                }
                BbStats::mouse_raw_events.fetch_add(1, std::memory_order_relaxed);
            }
        }
        // Let the Insert / L3+R3 overlay handle events first so the player can open the Chalice
        // Glyphs browser even while the game's IME text dialog is active.
        if (BbOverlay::HandleEvent(event)) {
            continue;
        }
        if (text_active && !BbOverlay::MenuOpen() &&
            (event.type == SDL_EVENT_TEXT_INPUT || event.type == SDL_EVENT_KEY_DOWN ||
             event.type == SDL_EVENT_KEY_UP || event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ||
             event.type == SDL_EVENT_MOUSE_BUTTON_DOWN || event.type == SDL_EVENT_MOUSE_BUTTON_UP)) {
            std::scoped_lock lock{text_mutex};
            const bool is_glyph_prompt =
                text_prompt.find("Glyph") != std::string::npos ||
                text_prompt.find("glyph") != std::string::npos ||
                text_prompt.find("\xD0\xB3\xD0\xBB\xD0\xB8\xD1\x84") != std::string::npos || // глиф
                text_prompt.find("\xD0\x93\xD0\xBB\xD0\xB8\xD1\x84") != std::string::npos;   // Глиф
            if (event.type == SDL_EVENT_TEXT_INPUT) {
                for (const char* p = event.text.text; *p; ++p) {
                    if (is_glyph_prompt && (*p == ' ' || *p == '\t')) continue;
                    text.push_back(*p);
                }
            } else if (event.type == SDL_EVENT_KEY_DOWN) {
                if ((event.key.mod & SDL_KMOD_CTRL) != 0 && event.key.key == SDLK_V) {
                    if (char* clip = SDL_GetClipboardText()) {
                        for (const char* p = clip; *p; ++p) {
                            if (*p == '\r' || *p == '\n' || *p == '\t') continue;
                            if (is_glyph_prompt && *p == ' ') continue;
                            text.push_back(*p);
                        }
                        SDL_free(clip);
                    }
                } else if (event.key.key == SDLK_BACKSPACE && !text.empty()) {
                    size_t cut = text.size() - 1; // drop one UTF-8 code point
                    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
                    text.erase(cut);
                } else if (event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER ||
                           event.key.key == SDLK_ESCAPE) {
                    const bool is_esc = event.key.key == SDLK_ESCAPE;
                    text_state = is_esc ? 2 : 1;
                    text_active = false;
                    SDL_StopTextInput(window);
                    BbUiSfx::Play(is_esc ? BbUiSfx::Sound::Cancel : BbUiSfx::Sound::Confirm);
                }
            } else if (event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
                const u8 btn = event.gbutton.button;
                if (btn == SDL_GAMEPAD_BUTTON_SOUTH || btn == SDL_GAMEPAD_BUTTON_START) {
                    text_state = 1; // Confirm
                    text_active = false;
                    SDL_StopTextInput(window);
                    BbUiSfx::Play(BbUiSfx::Sound::Confirm);
                } else if (btn == SDL_GAMEPAD_BUTTON_EAST) {
                    text_state = 2; // Cancel
                    text_active = false;
                    SDL_StopTextInput(window);
                    BbUiSfx::Play(BbUiSfx::Sound::Cancel);
                } else if (btn == SDL_GAMEPAD_BUTTON_WEST && !text.empty()) {
                    size_t cut = text.size() - 1;
                    while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80) --cut;
                    text.erase(cut);
                }
            } else if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN &&
                       event.button.button == SDL_BUTTON_RIGHT) {
                text_state = 2; // RMB cancels modal text prompt cleanly
                text_active = false;
                SDL_StopTextInput(window);
                BbUiSfx::Play(BbUiSfx::Sound::Cancel);
            }
            UpdateTextTitle();
            continue;
        }
        // Mouse look: a click in the game takes the mouse (that click is not passed on as a
        // button: runtime_pad.c reads the buttons only while it is held); F1 and leaving the
        // window let it go.
        if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && mouse_user_released) {
            mouse_user_released = false; // the click takes the window back (it is not a game button)
            continue;
        }
        if (event.type == SDL_EVENT_MOUSE_BUTTON_DOWN && !mouse_captured.load(std::memory_order_relaxed) &&
            mouse_look.load(std::memory_order_relaxed) && !BbOverlay::CapturesInput() && !pointer &&
            bbgpu_video_active() == 0) {
            CaptureMouse(true);
            continue;
        }
        // Alt+Enter: toggle between Fullscreen and Windowed.
        if (event.type == SDL_EVENT_KEY_DOWN && !event.key.repeat &&
            (event.key.key == SDLK_RETURN || event.key.key == SDLK_KP_ENTER) &&
            (event.key.mod & SDL_KMOD_ALT) != 0) {
            auto& v = BbSettings::Get();
            const int cur = v.window_mode.load(std::memory_order_relaxed);
            v.window_mode = (cur == BbSettings::WindowModeWindowed)
                                ? BbSettings::WindowModeFullscreen
                                : BbSettings::WindowModeWindowed;
            BbSettings::Save();
            continue;
        }
        // 30 FPS toggle (default F3, rebindable in Key Bindings; cutscene-safe cap).
        if (!BbGameMenu::CapturesInput() && !BbGameMenu::InCaptureCooldown() &&
            BbOverlay::MatchesHotkey(BbSettings::KeyFpsLimit30, event)) {
            const int next_limit = BbFrameRate::Limit() == 30 ? 0 : 30;
            BbFrameRate::SetLimit(next_limit);
            char msg[128];
            if (next_limit == 30) {
                std::snprintf(msg, sizeof(msg), "%s",
                              BbSettings::MenuText("FPS Limit: 30 FPS (Cutscene Safe)",
                                                   "Лимит FPS: 30 FPS (катсцены)"));
            } else {
                const int cfg_fps = BbSettings::Get().fps_limit.load(std::memory_order_relaxed);
                if (cfg_fps > 0) {
                    std::snprintf(msg, sizeof(msg),
                                  BbSettings::MenuText("FPS Limit: %d FPS", "Лимит FPS: %d FPS"),
                                  cfg_fps);
                } else {
                    std::snprintf(msg, sizeof(msg), "%s",
                                  BbSettings::MenuText("FPS Limit: Uncapped", "Лимит FPS: Без лимита"));
                }
            }
            BbOverlay::ShowToast(msg);
            continue;
        }
        // Release / recapture mouse cursor (default F1, rebindable in Key Bindings).
        if (!BbGameMenu::CapturesInput() && !BbGameMenu::InCaptureCooldown() &&
            BbOverlay::MatchesHotkey(BbSettings::KeyReleaseMouse, event) &&
            (mouse_captured.load(std::memory_order_relaxed) || mouse_grabbed || mouse_user_released)) {
            mouse_user_released = !mouse_user_released;
            if (mouse_user_released) {
                CaptureMouse(false);
                BbOverlay::ShowToast(
                    BbSettings::MenuText("Mouse Cursor Released (click to return)",
                                         "Курсор освобождён (клик — вернуть)"),
                    1.6f);
            } else {
                BbOverlay::ShowToast(
                    BbSettings::MenuText("Mouse Cursor Captured", "Курсор захвачен"), 1.3f);
            }
            continue;
        }
        if (event.type == SDL_EVENT_MOUSE_WHEEL && mouse_captured.load(std::memory_order_relaxed)) {
            const float notches = event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -event.wheel.y : event.wheel.y;
            std::scoped_lock lock{mouse_mutex};
            (notches > 0 ? wheel_up : wheel_down) += notches != 0 ? 1 : 0;
        }
        if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST || event.type == SDL_EVENT_WINDOW_MINIMIZED) {
            BbFrameRate::SetWindowFocused(false);
        }
        if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST) {
            CaptureMouse(false);
            if (mouse_grabbed) {
                mouse_grabbed = false;
                SDL_SetWindowMouseGrab(window, false);
            }
            if (applied_window_mode == BbSettings::WindowModeFullscreen &&
                (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) == 0) {
                SDL_MinimizeWindow(window);
            }
        }
        if (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED || event.type == SDL_EVENT_WINDOW_RESTORED) {
            const SDL_WindowFlags wflags = SDL_GetWindowFlags(window);
            const bool active_fg =
                (event.type == SDL_EVENT_WINDOW_FOCUS_GAINED || (wflags & SDL_WINDOW_INPUT_FOCUS) != 0) &&
                (wflags & SDL_WINDOW_MINIMIZED) == 0;
            BbFrameRate::SetWindowFocused(active_fg);
            if (applied_window_mode != BbSettings::WindowModeWindowed &&
                (wflags & SDL_WINDOW_FULLSCREEN) == 0) {
                SDL_SetWindowFullscreenMode(window, nullptr);
                SDL_SetWindowFullscreen(window, true);
            }
        }
        switch (event.type) {
        case SDL_EVENT_WINDOW_HDR_STATE_CHANGED:
            ReadHdrLevels();
            break;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
        case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        case SDL_EVENT_WINDOW_RESIZED: {
            int w = 0, h = 0;
            SDL_GetWindowSizeInPixels(window, &w, &h);
            width = w;
            height = h;
            break;
        }
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
            TellMonitor(window);
            ReadHdrLevels();
            break;
        case SDL_EVENT_QUIT:
        case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
            // In the log: a session that ends here was closed, not lost to a crash.
            if (is_open) {
                BbGameMenu::FlushPendingSaves();
                std::printf("Window: closed (%s): the game ends\n",
                            event.type == SDL_EVENT_QUIT ? "quit" : "close button");
            }
            is_open = false;
            break;
        default:
            break;
        }
    }
    if (!do_housekeeping) {
        return is_open;
    }
    last_housekeeping_ms = SDL_GetTicks();
    {
        const int wanted_mode = BbSettings::Get().window_mode.load(std::memory_order_relaxed);
        const BbSettings::OutputSize wanted_out = BbSettings::CurrentOutput();
        if (wanted_mode != applied_window_mode ||
            (wanted_mode == BbSettings::WindowModeWindowed &&
             (wanted_out.width != applied_output_w || wanted_out.height != applied_output_h))) {
            ApplyWindowMode(wanted_mode, wanted_out.width, wanted_out.height);
        }
    }
    const bool captures = BbOverlay::CapturesInput();
    // A request from the game's side (runtime_pad.c: the spray can taken): as a click would.
    if (capture_requested.exchange(false, std::memory_order_relaxed) && !captures &&
        !text_active) {
        CaptureMouse(true);
    }
    // The overlay/co-op modal, the name dialog and mouse_look=0 want the system cursor.
    static bool released_for_overlay = false;
    if (mouse_captured.load(std::memory_order_relaxed) &&
        (captures || text_active || !mouse_look.load(std::memory_order_relaxed))) {
        CaptureMouse(false);
        if (captures) {
            released_for_overlay = true;
            int ww = 0, wh = 0;
            SDL_GetWindowSize(window, &ww, &wh);
            SDL_WarpMouseInWindow(window, float(ww) * 0.5f, float(wh) * 0.5f);
            last_mouse_motion_ms = SDL_GetTicks();
        }
    } else if (!captures && released_for_overlay) {
        if ((SDL_GetMouseState(nullptr, nullptr) & (SDL_BUTTON_LMASK | SDL_BUTTON_RMASK)) == 0) {
            released_for_overlay = false;
            if (mouse_look.load(std::memory_order_relaxed) && !pointer && !text_active &&
                !mouse_user_released && (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS)) {
                CaptureMouse(true);
            }
        }
    }
    // The game's pointer menus: the mouse goes, and comes back when they close (after LMB/RMB
    // from the closing click is released so the click tail never fires R1/L1 in-world).
    const int cursor_mode =
        std::clamp(BbSettings::Get().menu_mouse_cursor.load(std::memory_order_relaxed),
                   0, BbSettings::MenuCursorCount - 1);
    const bool entering_pointer = pointer && !pointer_shown;
    const bool leaving_text = was_text_active && !text_active;
    was_text_active = text_active;
    if (entering_pointer || (leaving_text && pointer)) {
        if (cursor_mode == BbSettings::MenuCursorOff ||
            (cursor_mode == BbSettings::MenuCursorAuto && IsGamepadInputActive())) {
            auto_cursor_awake = false;
            auto_wake_accum = 0.0f;
        } else {
            auto_cursor_awake = true;
            auto_wake_accum = 0.0f;
        }
    }
    if (!captures && released_for_overlay && pointer &&
        (cursor_mode == BbSettings::MenuCursorOff ||
         (cursor_mode == BbSettings::MenuCursorAuto && IsGamepadInputActive()))) {
        auto_cursor_awake = false;
        auto_wake_accum = 0.0f;
    }
    const bool video_now = bbgpu_video_active() != 0;
    if (pointer && mouse_captured.load(std::memory_order_relaxed)) {
        CaptureMouse(false);
        released_for_pointer = true;
        const bool show_on_enter =
            cursor_mode == BbSettings::MenuCursorOn ||
            (cursor_mode == BbSettings::MenuCursorAuto && auto_cursor_awake);
        if (show_on_enter) {
            // Always center using the actual current window dimensions (never a stale cached size).
            int ww = 0, wh = 0;
            SDL_GetWindowSize(window, &ww, &wh);
            if (ww > 0 && wh > 0) {
                SDL_WarpMouseInWindow(window, float(ww) * 0.5f, float(wh) * 0.5f);
            }
            last_mouse_motion_ms = SDL_GetTicks();
        }
    } else if (!pointer && released_for_pointer) {
        if ((SDL_GetMouseState(nullptr, nullptr) & (SDL_BUTTON_LMASK | SDL_BUTTON_RMASK)) == 0) {
            released_for_pointer = false;
            if (mouse_look.load(std::memory_order_relaxed) && !captures && !text_active &&
                !mouse_user_released && !video_now &&
                (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS)) {
                CaptureMouse(true);
            }
        }
    }
    {
        const SDL_WindowFlags wflags = SDL_GetWindowFlags(window);
        const bool focused = (wflags & SDL_WINDOW_INPUT_FOCUS) != 0;
        BbFrameRate::SetWindowFocused(focused && (wflags & SDL_WINDOW_MINIMIZED) == 0);
        const bool hold = focused && !mouse_user_released;
        if (hold != mouse_grabbed) {
            mouse_grabbed = hold;
            SDL_SetWindowMouseGrab(window, hold);
        }
        // Taken for looking without a click once the window has focus (retried slowly: a
        // compositor may refuse it). Skip relative-mouse capture while a pre-rendered movie plays
        // so the cursor simply hides via SDL_HideCursor() without jumping on movie exit.
        static u64 last_try_ms = 0;
        if (hold && !mouse_captured.load(std::memory_order_relaxed) &&
            mouse_look.load(std::memory_order_relaxed) && !captures && !text_active &&
            !pointer && !released_for_pointer && !video_now &&
            SDL_GetTicks() - last_try_ms > 500) {
            last_try_ms = SDL_GetTicks();
            CaptureMouse(true);
        }
    }
    pointer_shown = pointer;
    UpdateCursor();
    return is_open;
}

void WindowSDL::ApplyWindowMode(int mode, s32 target_w, s32 target_h) {
    if (!window) {
        return;
    }
    SDL_DisplayID display = SDL_GetDisplayForWindow(window);
    if (!display) {
        display = SDL_GetPrimaryDisplay();
    }
    const s32 win_w = target_w > 0 ? target_w : 1920;
    const s32 win_h = target_h > 0 ? target_h : 1080;

    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS,
                mode == BbSettings::WindowModeFullscreen ? "1" : "0");

    if (mode == BbSettings::WindowModeFullscreen || mode == BbSettings::WindowModeBorderless) {
        // Both Fullscreen and Borderless Windowed ("Desktop-friendly Fullscreen") use SDL's
        // fullscreen desktop surface so Wayland/X11/Windows cover the entire monitor without
        // panels or titlebars; Fullscreen minimizes on Alt+Tab (focus loss), whereas Borderless
        // Windowed stays un-minimized in the background so other windows appear right over it.
        SDL_SetWindowFullscreenMode(window, nullptr);
        SDL_SetWindowFullscreen(window, true);
        SDL_SyncWindow(window);
    } else {
        if ((SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0) {
            SDL_SetWindowFullscreen(window, false);
            SDL_SyncWindow(window);
        }
        SDL_RestoreWindow(window);
        SDL_SetWindowBordered(window, true);
        SDL_SetWindowResizable(window, true);
        const float density = SDL_GetWindowPixelDensity(window);
        const float scale = density > 1.0f ? density : 1.0f;
        const s32 logical_w = std::max<s32>(320, s32(std::lround(double(win_w) / scale)));
        const s32 logical_h = std::max<s32>(200, s32(std::lround(double(win_h) / scale)));
        SDL_SetWindowSize(window, logical_w, logical_h);
        SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED_DISPLAY(display),
                              SDL_WINDOWPOS_CENTERED_DISPLAY(display));
        SDL_SyncWindow(window);
    }
    int w = 0, h = 0;
    SDL_GetWindowSizeInPixels(window, &w, &h);
    if (w > 0 && h > 0) {
        width = w;
        height = h;
    }
    applied_window_mode = mode;
    applied_output_w = win_w;
    applied_output_h = win_h;
    std::printf("Window: mode=%s (%dx%d -> %dx%d px)\n",
                BbSettings::WindowModeName(mode), int(win_w), int(win_h), w, h);
}

// Issue #3 / #16: the OS cursor over the game. Always shown in the Insert overlay / text prompt;
// inside game menus obeys `menu_mouse_cursor` (Auto: hidden on gamepad until >5 px mouse motion,
// On: always shown, Off: always hidden); in gameplay hidden in fullscreen or after 3 s idle.
void WindowSDL::UpdateCursor() {
    const bool fullscreen = (SDL_GetWindowFlags(window) & SDL_WINDOW_FULLSCREEN) != 0 ||
                            applied_window_mode == BbSettings::WindowModeBorderless;
    const bool overlay_or_text = BbOverlay::CapturesInput() || text_active;
    const bool captured = mouse_captured.load(std::memory_order_relaxed);
    const int cursor_mode =
        std::clamp(BbSettings::Get().menu_mouse_cursor.load(std::memory_order_relaxed),
                   0, BbSettings::MenuCursorCount - 1);
    const bool menu_cursor_vis =
        pointer_shown && (cursor_mode == BbSettings::MenuCursorOn ||
                          (cursor_mode == BbSettings::MenuCursorAuto && auto_cursor_awake));
    g_menu_cursor_active.store(menu_cursor_vis && !overlay_or_text && !captured,
                               std::memory_order_relaxed);
    const bool movie_or_cutscene =
        !pointer_shown && !mouse_user_released &&
        (bbgpu_video_active() != 0 || BbRemoSeam::IsRemoCutsceneActive());
    const u64 idle = SDL_GetTicks() - last_mouse_motion_ms;
    const bool hide = !overlay_or_text &&
                      (captured ||
                       (pointer_shown ? !menu_cursor_vis
                                      : (fullscreen || movie_or_cutscene || idle > 3000)));
    if (hide != cursor_hidden) {
        cursor_hidden = hide;
        hide ? SDL_HideCursor() : SDL_ShowCursor();
    }
}

} // namespace Frontend

// bbport: the game window. Created by the VideoOut driver on first open; the
// event pump runs on the port's window thread (see window.cpp).
#pragma once
#include <atomic>
#include <mutex>
#include <string>
#include "common/types.h"

struct SDL_Window;

namespace Frontend {

enum class WindowSystemType : u8 { Headless, Windows, X11, Wayland, Metal };

struct WindowSystemInfo {
    void* display_connection = nullptr;
    void* render_surface = nullptr;
    float render_surface_scale = 1.0f;
    WindowSystemType type = WindowSystemType::Headless;
};

class WindowSDL {
public:
    WindowSDL(s32 width, s32 height, const char* title);
    ~WindowSDL();
    s32 GetWidth() const { return width.load(std::memory_order_relaxed); }
    s32 GetHeight() const { return height.load(std::memory_order_relaxed); }
    SDL_Window* GetSDLWindow() const { return window; }
    WindowSystemInfo GetWindowInfo() const { return window_info; }
    bool IsOpen() const { return is_open.load(std::memory_order_relaxed); }
    /// Processes pending window events. Returns false once the user closed the window.
    bool PollEvents();
    /// Blocks until the next OS input/window event arrives (or up to timeout_ms for housekeeping),
    /// giving sub-100 us 1000+ Hz mouse delivery without SDL_Delay(2) quantum aliasing.
    void WaitEvents(s32 timeout_ms = 4);
    /// Keyboard text entry for the system IME dialog; typed text shows in the title bar.
    void BeginTextInput(const std::string& initial, const std::string& prompt);
    /// 0 while typing, 1 confirmed (Enter), 2 cancelled (Escape); text is UTF-8.
    int PollTextInput(std::string& text);
    /// From the overlay (any thread): if the IME dialog is currently open, fills and confirms it
    /// immediately (returns true); otherwise queues a one-shot pre-fill for the next BeginTextInput
    /// (returns false).
    static bool SubmitOrQueueTextInput(const std::string& value);
    static bool ConfirmTextInput();
    static bool CancelTextInput();
    static std::string QueuedTextInput();
    static void ClearQueuedTextInput();
    /// Mouse look (bbgpu_mouse_take): motion and wheel notches since the last call, reset.
    void TakeMouse(double& dx, double& dy, int& wheel_up, int& wheel_down);
    /// The window holds the mouse (relative mode) for looking around.
    bool MouseCaptured() const { return mouse_captured.load(std::memory_order_relaxed); }
    /// mouse_look=0: a click does not take the mouse.
    static void EnableMouseLook(bool enabled) { mouse_look.store(enabled, std::memory_order_relaxed); }
    /// From any thread: the window thread takes the mouse at its next poll (unless a menu or a
    /// text prompt wants the cursor).
    void RequestMouseCapture() { capture_requested.store(true, std::memory_order_relaxed); }
    /// Re-queries OS / DXGI display HDR capabilities and applies auto peak/paper-white if not
    /// overridden by the user (safe to call from any thread).
    static void RefreshHdrLevels();

private:
    std::atomic<s32> width, height;
    std::atomic<bool> is_open{true};
    std::mutex text_mutex;
    std::atomic<bool> text_requested{false};
    std::atomic<bool> text_stop_requested{false};
    bool text_active{};
    int text_state{};
    std::string text, text_prompt, base_title;
    void UpdateTextTitle();
    void UpdateCursor();
    void ReadHdrLevels();
    void ApplyWindowMode(int mode, s32 target_w, s32 target_h);
    int applied_window_mode{-1};
    s32 applied_output_w{0};
    s32 applied_output_h{0};
    u64 last_mouse_motion_ms{}; ///< SDL_GetTicks of the last mouse motion (UpdateCursor)
    u64 last_housekeeping_ms{}; ///< SDL_GetTicks of the last non-motion window/cursor poll
    bool cursor_hidden{};
    u64 capture_settle_ms{}; ///< mouse motion before this (SDL_GetTicks) is not looking around
    bool pointer_shown{};        ///< a game module's pointer menu is open (bbgpu_pointer_wanted)
    bool released_for_pointer{}; ///< the mouse was let go for it: taken back after
    bool auto_cursor_awake{true}; ///< in MenuCursorAuto: woken by >5px mouse move, slept by gamepad
    float auto_wake_accum{0.0f};  ///< accumulated mouse travel (px) while auto-cursor sleeps
    bool was_text_active{false};  ///< previous poll's text_active (for post-IME cursor hide)
    void CaptureMouse(bool capture);
    std::mutex mouse_mutex;
    double mouse_dx{}, mouse_dy{};
    int wheel_up{}, wheel_down{};
    u32 mouse_pending_events{};
    std::atomic<bool> mouse_captured{false};
    std::atomic<bool> capture_requested{false};
    static inline std::atomic<bool> mouse_look{true};
    SDL_Window* window{};
    WindowSystemInfo window_info{};
};

} // namespace Frontend

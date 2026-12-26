// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: in-game settings menu (Dear ImGui), drawn by the presenter into the swapchain image
// after the game frame, at display resolution. Insert (keyboard) or L3+R3 (gamepad) opens it;
// while it is open the game gets no pad/keyboard input. Settings live in bbport_settings.h.

#pragma once

#include <string>
#include "common/types.h"
#include "vulkan/vk_common.h"

union SDL_Event;
struct SDL_Window;

namespace Vulkan {
class Instance;
}

namespace BbOverlay {

/// Present thread, once: the ImGui context and its Vulkan backend.
void Init(const Vulkan::Instance& instance, vk::Format format, u32 image_count);
/// Present thread: recreates ImGui's dynamic-rendering pipeline after SDR <-> HDR10 switch.
void SetSwapchainFormat(vk::Format format);

/// Window thread, for every SDL event: true when the menu consumed it.
bool HandleEvent(const SDL_Event& event);
/// Matches an SDL key/mouse-down event against a rebindable BbSettings::KeyAction binding.
bool MatchesHotkey(int action, const SDL_Event& event);
/// Turns SDL text input on while the menu edits a value (window thread, once per poll).
void UpdateTextInput(SDL_Window* window);

/// Whether anything is drawn this frame (menu open or FPS counter on).
bool Visible();
/// A line of text over the game until called with null (bbgpu_overlay_banner).
void SetBanner(const char* text);
/// Brief timed OSD toast notification near the top of the screen (e.g. F4 camera / F3 FPS hotkeys).
void ShowToast(const char* text, float duration_sec = 2.2f);

/// Present thread: records the monotonic timestamp (ns) right after vkQueuePresentKHR completes
/// so FPS, Jit, and Pacing percentiles measure actual paced present cadence (not pre-sleep RecordPresent).
void NotePresent(u64 present_ns);

/// Present thread: draws into `view` (layout ColorAttachmentOptimal).
void Render(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent,
            vk::Rect2D game = {});

/// Boot-splash thread (before eboot.bin boots): draws ONLY the Lies-of-P-style shader
/// precompilation progress bar over the Bloodborne boot logo (`fade_alpha` in [0, 1]).
void RenderBootBake(vk::CommandBuffer cmdbuf, vk::ImageView view, vk::Extent2D extent,
                    float fade_alpha = 1.0f);

/// The menu or the text dialog is open: the game's input is held neutral.
bool CapturesInput();

/// True while CapturesInput() is true OR during the brief post-close key/click release shield
/// (prevents Enter/Esc/LMB/RMB used to close F2/M/Insert from leaking into Title/Pause menus).
bool InputSuppressed();

/// Returns 0 when the game receives full input, 1 when overlay fully suppresses input, or 2 when
/// overlay suppresses clicks/actions while permitting WASD + Left Alt walk-through (including
/// across the 220 ms post-close cooldown after closing Insert so walking never jerks to a stop).
int InputCaptureMode();

/// The settings menu is open: the window shows the system cursor over it.
bool MenuOpen();

/// True when the Insert overlay is open with no text box focused, no modal prompt/co-op UI, and
/// no keybind capture active — allowing WASD movement passthrough while keeping clicks/actions blocked.
bool AllowsMenuWalk();

/// Window thread: the game's text dialog (ImeDialog) state, drawn as a box over the frame.
void SetTextPrompt(bool active, const std::string& prompt, const std::string& text);

} // namespace BbOverlay

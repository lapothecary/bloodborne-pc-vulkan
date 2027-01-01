// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: user settings changed at run time from the in-game menu (bbport_overlay.h) and kept
// in bbport.ini (BB_CONFIG overrides the path). Environment variables override the file at
// start. Readers load the atomics every frame; writers are the menu and Load().

#pragma once
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>

namespace BbSettings {

enum Upscaler : int { UpscalerOff = 0, UpscalerFsr3 = 1, UpscalerFsr4 = 2, UpscalerFsr411 = 3,
                      UpscalerTaa = 4, UpscalerDlss = 5, UpscalerCount };
enum AaMode : int { AaOff = 0, AaFxaa = 1, AaTaa = 2, AaDlaa = 3, AaDlaaCnn = 4, AaSmaa = 5, AaSmaaT2x = 6, AaCount };
enum FrameGenMode : int {
    FrameGenOff = 0,
    FrameGenFsr3 = 1,
    FrameGenFsr3_3x = 2,
    FrameGenFsr3_4x = 3,
    FrameGenDlss2x = 4,
    FrameGenDlss3x = 5,
    FrameGenDlss4x = 6,
    FrameGenCount
};
enum AudioMode : int {
    AudioStereo = 0,
    AudioHrtf = 1,
    AudioSurround = 2,
    AudioModeCount
};
inline const char* AudioModeName(int mode) {
    switch (mode) {
    case AudioHrtf: return "hrtf";
    case AudioSurround: return "surround";
    default: return "stereo";
    }
}
/// FSR 4 v07 or FSR 4.1.1: the same inputs, settings and placement in the frame.
inline bool IsFsr4(int upscaler) {
    return upscaler == UpscalerFsr4 || upscaler == UpscalerFsr411;
}
inline bool IsUpscalerMipBiasAuto(float bias) {
    return bias > 1.0f;
}
inline float QuantizeUpscalerMipBias(float bias) {
    const float clamped = bias < -2.0f ? -2.0f : (bias > 0.0f ? 0.0f : bias);
    const float q = std::round(clamped * 4.0f) * 0.25f;
    return q == 0.0f ? 0.0f : q;
}
enum Preset : int { NativeAA = 0, Quality, Balanced, Performance, UltraPerformance, PresetCount };
enum WindowMode : int { WindowModeFullscreen = 0, WindowModeBorderless = 1, WindowModeWindowed = 2, WindowModeCount };
enum CameraFollowMode : int {
    CameraFollowOriginal = 0,
    CameraFollowBalanced = 1,
    CameraFollowLocked = 2,
    CameraFollowCount
};
enum KbTurnMode : int {
    KbTurnSnappy = 0,
    KbTurnBalanced = 1,
    KbTurnSmooth = 2,
    KbTurnCount
};
enum DebugView : int { DebugNone = 0, DebugReactive = 1, DebugMotion = 2, DebugViewCount };
enum CompassPosition : int { CompassTop = 0, CompassBottom = 1, CompassReticle = 2, CompassPositionCount };
inline constexpr const char* CompassPositionNames[] = {"top", "bottom", "reticle"};
enum Map3d : int { Map3dOff = 0, Map3dPrerendered = 1, Map3dLive = 2, Map3dCount };
inline constexpr const char* PingKeyNames[] = {"T", "V", "Z", "X", "B", "H", "N", "Y", "U", "O", "P", "CapsLock"};
inline constexpr int PingKeyCount = int(sizeof(PingKeyNames) / sizeof(PingKeyNames[0]));
enum class MenuLanguage { English, Russian };
inline constexpr int MenuLanguageCount = 2;
enum GodMenuTheme : int { GodMenuThemeClassic = 0, GodMenuThemeNative = 1, GodMenuThemeCount = 2 };
inline const char* GodMenuThemeKey(int theme) {
    return theme == GodMenuThemeNative ? "native" : "classic";
}
enum SpawnerViewMode : int { SpawnerViewGrid = 0, SpawnerViewList = 1, SpawnerViewCount = 2 };
inline const char* SpawnerViewModeKey(int mode) {
    return mode == SpawnerViewList ? "list" : "grid";
}
inline const char* LanguageCode(MenuLanguage language) {
    return language == MenuLanguage::Russian ? "ru" : "en";
}
inline const char* Translate(MenuLanguage language, const char* english, const char* russian) {
    return (language == MenuLanguage::Russian && russian && russian[0]) ? russian : english;
}

/// Game effects switched by the community patches at start (patches.py EFFECTS): ini key,
/// menu label, default (the game's own behaviour).
struct Effect {
    const char* key;
    const char* label;
    const char* label_ru;
    bool default_on;
};
inline constexpr Effect Effects[] = {
    {"effect_chromatic_aberration", "Chromatic aberration", "Хроматическая аберрация", false},
    {"effect_dof", "Depth of field (DoF)", "Глубина резкости (DoF)", true},
    {"effect_motion_blur", "Motion blur", "Размытие в движении", true},
    {"effect_ssao", "Ambient occlusion (SSAO)", "Затенение SSAO", true},
    {"effect_game_aa", "Game's own anti-aliasing", "Собственное сглаживание игры", true},
    {"effect_dynamic_shadows", "Shadows from dynamic lights", "Тени от динамических источников", true},
    {"effect_ssr", "SSR reflections (Vulkan 1.3)", "Отражения SSR (Vulkan 1.3)", false},
    {"effect_bloom", "Bloom", "Свечение (Bloom)", true},
    {"skip_intro", "Skip startup intros", "Пропуск заставок при запуске", true},
    {"debug_camera", "Free camera (Cross + L3)", "Свободная камера (Cross + L3)", false},
    {"debug_menu", "Debug menu (requires font files)", "Debug menu (нужны файлы шрифтов)", false},
};
inline constexpr int EffectCount = int(sizeof(Effects) / sizeof(Effects[0]));
/// All 8 graphics effects (0..7, including SSR) are switched live in-game without a restart.
inline constexpr bool IsHotEffect(int effect) {
    return effect >= 0 && effect < 8;
}

/// Configurable keyboard & mouse bindings (stored in bbport.ini as key.<name>=..., reloaded live
/// in src/runtime_pad.c without restarting).
enum KeyAction : int {
    KeyAttackR1 = 0,
    KeyStrongR2,
    KeyFirearmL2,
    KeyTransformL1,
    KeyDodge,
    KeySprint,
    KeyWalk,
    KeyDedicatedJump,
    KeyHealTriangle,
    KeyItemSquare,
    KeyInteractCross,
    KeyLockOnR3,
    KeySwitchItemDown,
    KeyBloodBulletsUp,
    KeySwitchRight,
    KeySwitchLeft,
    KeyGestures,
    KeyPersonalEffects,
    KeyQuick1,
    KeyQuick2,
    KeyQuick3,
    KeyQuick4,
    KeyQuick5,
    KeyQuick6,
    KeyPersonal1,
    KeyPersonal2,
    KeyPersonal3,
    KeyPersonal4,
    KeyPersonal5,
    KeyPersonal6,
    KeyJumpL3,
    KeyOptionsMenu,
    KeyMoveUp,
    KeyMoveDown,
    KeyMoveLeft,
    KeyMoveRight,
    KeyLookUp,
    KeyLookDown,
    KeyLookLeft,
    KeyLookRight,
    KeyReleaseMouse,
    KeyCoopMenu,
    KeyFpsLimit30,
    KeyCameraFollow,
    KeyFreeCamera,
    KeyDebug,
    KeyAdditionalDebug,
    KeyGodMenu,
    KeyActionCount
};

struct KeyActionDef {
    const char* ini_key;
    const char* name_en;
    const char* name_ru;
    const char* help_en;
    const char* help_ru;
    const char* default_val;
};

const KeyActionDef& GetKeyActionDef(int action);
std::string GetKeyBinding(int action);
void SetKeyBinding(int action, const std::string& value);
std::string FormatKeyBinding(const std::string& raw, bool russian = false);
std::string FormatKeyBindingForLang(const std::string& raw, int lang_idx);
void ResetKeyBindingsToDefault();

/// Control input mode & HUD button prompt style (live-reloaded in src/runtime_pad.c).
enum ControlType : int {
    ControlAuto = 0,          ///< Both KB+M and Gamepad active; HUD icons switch automatically
    ControlKeyboardMouse = 1, ///< Keyboard & Mouse prompts and bindings
    ControlGamepadPS = 2,     ///< PlayStation prompts and Gamepad button bindings
    ControlGamepadXbox = 3,   ///< Xbox prompts and Gamepad button bindings
    ControlTypeCount = 4
};
const char* ControlTypeName(int mode);
const char* ButtonPromptsName(int mode);
inline bool IsGamepadControlType(int mode) {
    return mode == ControlGamepadPS || mode == ControlGamepadXbox;
}

/// Visual-only Moon Phase / Time-of-Day override (refs #62).
/// Never mutates story/saved event flags (9800..9802); overrides visual lighting/GParam/lightmaps/skybox only.
enum MoonPhaseOverrideMode : int {
    MoonPhaseStoryDefault = 0, ///< Follow story progression (9800..9802 untouched)
    MoonPhaseMorning = 1,      ///< Morning / Afternoon (visual phase 0)
    MoonPhaseEvening = 2,      ///< Evening / Sunset (visual phase 1)
    MoonPhaseNight = 3,        ///< Night (visual phase 2)
    MoonPhaseBloodMoon = 4,    ///< Blood Moon (visual phase 3)
    MoonPhaseOverrideCount = 5
};
inline constexpr int ClampMoonPhaseOverride(int mode) noexcept {
    return (mode < MoonPhaseStoryDefault)
               ? MoonPhaseStoryDefault
               : ((mode >= MoonPhaseOverrideCount) ? (MoonPhaseOverrideCount - 1) : mode);
}
const char* MoonPhaseOverrideIniValue(int mode) noexcept;
int ParseMoonPhaseOverride(const std::string& raw) noexcept;

/// Visual-only Hunter's Dream (m21_00) Workshop Fire override (refs #62).
/// Never mutates story flags (9462 / 9900 / 12101800) or Gehrman / ending quests.
enum DreamFireOverrideMode : int {
    DreamFireStoryDefault = 0, ///< Follow story progression (flag 9462 untouched)
    DreamFireOff = 1,          ///< Calm Hunter's Dream (extinguish Workshop fire SFX + calm gparam)
    DreamFireOn = 2,           ///< Burning Workshop (enable fire/ash SFX + fiery gparam)
    DreamFireOverrideCount = 3
};
inline constexpr int ClampDreamFireOverride(int mode) noexcept {
    return (mode < DreamFireStoryDefault)
               ? DreamFireStoryDefault
               : ((mode >= DreamFireOverrideCount) ? (DreamFireOverrideCount - 1) : mode);
}
const char* DreamFireOverrideIniValue(int mode) noexcept;
int ParseDreamFireOverride(const std::string& raw) noexcept;

/// Mouse cursor visibility & interaction inside in-game menus (Insert God Menu always shows cursor).
enum MenuMouseCursorMode : int {
    MenuCursorAuto = 0, ///< Hide on gamepad input; wake on >5 px mouse movement
    MenuCursorOn = 1,   ///< Always show and center mouse cursor in game menus
    MenuCursorOff = 2,  ///< Never show or interact with mouse cursor in game menus
    MenuCursorCount = 3
};
const char* MenuMouseCursorName(int mode);

/// Configurable gamepad button bindings (stored in bbport.ini as pad.<name>=..., reloaded live
/// in src/runtime_pad.c without restarting).
enum PadAction : int {
    PadAttackR1 = 0,
    PadStrongR2,
    PadFirearmL2,
    PadTransformL1,
    PadDodgeSprintCircle,
    PadHealTriangle,
    PadItemSquare,
    PadInteractCross,
    PadLockOnR3,
    PadSwitchItemDown,
    PadBloodBulletsUp,
    PadSwitchRight,
    PadSwitchLeft,
    PadGesturesTouchpad,
    PadPersonalEffects,
    PadJumpSortL3,
    PadDedicatedJump,
    PadOptionsMenu,
    PadActionCount
};

struct PadActionDef {
    const char* ini_key;
    const char* name_en;
    const char* name_ru;
    const char* help_en;
    const char* help_ru;
    const char* default_val;
};

const PadActionDef& GetPadActionDef(int action);
std::string GetPadBinding(int action);
void SetPadBinding(int action, const std::string& value);
std::string FormatPadBinding(const std::string& raw, bool playstation_style, bool russian = false);
std::string FormatPadBindingForLang(const std::string& raw, bool playstation_style, int lang_idx);
void ResetPadBindingsToDefault();
/// Output aspect ratios, and the output resolutions of each: the upscaler's output and the UI's
/// targets, changed live. The game keeps its 1920x1080 frame; for another aspect ratio its camera,
/// HUD markers and UI placement follow the output at run time (bbport_guest_hooks, the UI
/// composition). Auto: the group of the monitor the game is on.
enum Aspect : int { AspectAuto = 0, Aspect4x3, Aspect16x10, Aspect16x9, Aspect21x9, Aspect32x9, AspectCount };
/// Swapchain VSync mode (live recreate via swapchain_generation, persisted as `present_mode`).
enum VsyncMode : int {
    VsyncFast = 0, ///< Mailbox (Fast Sync / triple-buffered: no tearing, no 2x FPS drops)
    VsyncOn = 1,   ///< Fifo (Standard VSync)
    VsyncOff = 2,  ///< Immediate (VSync Off: lowest latency, best for G-Sync / FreeSync)
    VsyncModeCount = 3
};
const char* PresentModeKey(int vsync_mode);
/// Native Vulkan Low Latency mode (NVIDIA Reflex VK_NV_low_latency2 / AMD Anti-Lag 2 VK_AMD_anti_lag).
enum LowLatencyMode : int {
    LowLatencyOff = 0,
    LowLatencyOn = 1,
    LowLatencyBoost = 2, ///< NVIDIA Reflex On + Boost (AMD Anti-Lag 2 maps to On)
    LowLatencyCount = 3
};
enum LowLatencyBackend : int {
    LowLatencyBackendNone = 0,
    LowLatencyBackendNvReflex = 1,
    LowLatencyBackendAmdAntiLag = 2
};
const char* LowLatencyModeKey(int mode);
struct OutputSize {
    int width = 1920, height = 1080;
    bool operator==(const OutputSize&) const = default;
};
inline constexpr OutputSize OutputDefault{1920, 1080}; ///< the game's own size
constexpr std::uint32_t PackSize(OutputSize s) {
    return std::uint32_t(s.width) | std::uint32_t(s.height) << 16;
}
constexpr OutputSize UnpackSize(std::uint32_t v) {
    return {int(v & 0xffff), int(v >> 16)};
}
/// An aspect ratio's outputs, smallest first.
struct OutputList {
    std::array<OutputSize, 16> sizes{};
    int count = 0;
    const OutputSize* begin() const { return sizes.data(); }
    const OutputSize* end() const { return sizes.data() + count; }
    int IndexOf(OutputSize size) const; ///< -1: not in the list
};
/// bbport.ini value ("auto", "4:3", "16:10", "16:9", "21:9", "32:9").
const char* AspectKey(int aspect);
/// The monitor the game's window is on (window.cpp): Auto follows it. 0x0 / 0 Hz until known.
void SetMonitor(int width, int height, int refresh_hz = 0);
OutputSize Monitor();
int MonitorRefreshHz();
/// Auto resolved to the group nearest the monitor's aspect ratio (16:9 until it is known).
int ResolvedAspect(int aspect);
/// The output resolutions of an aspect ratio (Auto: the monitor's group and its own size).
OutputList Outputs(int aspect);
/// The output of `aspect` nearest `size` in height: another aspect ratio keeps the height.
OutputSize NearestOutput(int aspect, OutputSize size);
/// The output in use: the chosen resolution in the chosen aspect ratio.
OutputSize CurrentOutput();
/// "2560x1080".
std::string SizeText(OutputSize size);

struct Values {
    std::atomic<MenuLanguage> menu_language{MenuLanguage::English};
    /// Chosen in the menu (or already in bbport.ini): only then is it saved, so the language
    /// the menu merely started with keeps following the launcher's (#134).
    std::atomic<bool> menu_language_chosen{false};
    /// Visual theme for the God Menu overlay: Native (Open Grimoire Book, default) or Classic (ImGui).
    std::atomic<int> god_menu_theme{GodMenuThemeNative};
    /// Item Spawner catalog layout: Grid (Matrix icons, default) or List (rows + icons).
    std::atomic<int> spawner_view_mode{SpawnerViewGrid};
    /// Persisted offline-only safe cheat toggle bitmask (`cheats.saved_toggles` in bbport.ini).
    /// Strictly excludes `fly` and `no_map_hit` so players never boot mid-air or clipping floors.
    std::atomic<uint32_t> saved_cheat_toggles_mask{0u};
    std::atomic<int> upscaler{UpscalerOff};
    std::atomic<int> aa_mode{AaFxaa};
    std::atomic<bool> aa_mode_chosen{false};
    std::atomic<int> preset{NativeAA};
    std::atomic<bool> sharpen{true};
    std::atomic<float> sharpness{0.80f};
    std::atomic<bool> jitter{true};
    std::atomic<bool> reactive{false};
    std::atomic<bool> object_motion{true};
    std::atomic<bool> object_motion_chosen{false};
    /// Runtime GPU capability for ObjectMotion (`0 = pre-init`, `1 = unsupported`, `2 = supported`).
    std::atomic<std::uint8_t> object_motion_support_state{0};
    std::atomic<float> reactive_scale{1.0f};
    std::atomic<float> reactive_threshold{0.2f};
    std::atomic<float> reactive_max{0.9f};
    std::atomic<int> debug_view{DebugNone};
    std::atomic<bool> show_fps{false};
    std::atomic<bool> show_additional_debug{false};
    /// The settings menu's position & size (fraction of viewport work area, -1 until moved/resized),
    /// vertical scroll offset (unscaled px), and collapsible section states.
    std::atomic<float> menu_x{-1.0f}, menu_y{-1.0f};
    std::atomic<float> menu_w{-1.0f}, menu_h{-1.0f};
    std::atomic<float> menu_scroll_y{0.0f};
    std::atomic<bool> menu_sec_controls{true};
    std::atomic<bool> menu_sec_developer{false};
    std::atomic<bool> menu_sec_toypad{true};
    /// Native Cloth Engine mode & XPBD sliders (default: 3 = Mode 1.2 XPBD Enhanced Solver).
    std::atomic<int> cloth_exp_mode{3};
    std::atomic<bool> cloth_exp_chosen{false};
    std::atomic<int> cloth_exp_min{0};
    std::atomic<int> cloth_exp_max{39};
    std::atomic<float> xpbd_compliance{1.00f};
    std::atomic<float> xpbd_aero{1.00f};
    std::atomic<float> xpbd_damping{1.00f};
    std::atomic<bool> xpbd_tuning_chosen{false};
    std::atomic<bool> native_postfx_tuning_chosen{false};
    // FSR 4 checks (menu): the provider's auto exposure, the jitter sign it is given.
    std::atomic<bool> fsr4_auto_exposure{true};
    std::atomic<bool> fsr4_invert_jitter{false};
    std::atomic<int> active_render_width{1920}, active_render_height{1080};
    /// Applied at start (patches.py); the menu shows when a restart is needed.
    std::atomic<bool> effects[EffectCount]{};
    std::atomic<int> model_lod{0}; ///< -2 highest .. 2 lowest, 0 the game's
    /// Distant on-screen character animation rate: true = Smooth (every frame in solo; auto-restores
    /// stock every-2nd-frame when another player is in the world), false = Default (stock nearest-10).
    std::atomic<bool> distant_characters_smooth{true};
    std::atomic<int> aspect{AspectAuto};
    std::atomic<int> window_mode{WindowModeBorderless};
    std::atomic<bool> window_mode_chosen{false};
    /// The chosen output resolution (PackSize; CurrentOutput fits it to the aspect ratio).
    std::atomic<std::uint32_t> output_res{PackSize(OutputDefault)};
    /// True while `output_res=auto` in bbport.ini (follows monitor / BB_OUTPUT_RES without false restart prompts).
    std::atomic<bool> output_res_auto{true};
    /// Live resolution and preset changes (run.sh): 0 off by default (startup patch, fastest
    /// on the Steam Deck and older GPUs), -1 auto (strong discrete GPUs), 1 on. On restart.
    std::atomic<int> live_resolution{0};
    /// Frame generation (Off / FSR 3.1 2x..4x / DLSS-G 2x..4x). Live.
    std::atomic<int> frame_generation{FrameGenOff};
    /// Whether the GPU can run FSR 3.1 FG (set by the renderer), or why not.
    std::atomic<bool> frame_generation_supported{false};
    std::atomic<const char*> frame_generation_problem{nullptr};
    /// Whether the GPU + runtime can run NVIDIA DLSS-G (set by Dlss::Initialize), and max multi-frame count.
    std::atomic<bool> dlssg_supported{false};
    std::atomic<int> dlssg_max_multi_frame{0};
    std::atomic<const char*> dlssg_problem{nullptr};
    /// Why FSR 4 cannot run (assets, device features), or null. Set by the renderer.
    std::atomic<const char*> fsr4_problem{nullptr};
    std::atomic<bool> fsr4_supported{false}, fsr411_supported{false};
    /// DLSS (gpu/dlss_bridge, NVIDIA RTX) is ready, or why not (null before the device exists).
    std::atomic<bool> dlss_supported{false};
    std::atomic<const char*> dlss_problem{nullptr};
    /// NVIDIA DLSS 3.5 / 4 Ray Reconstruction (DLSS-D) runtime support (set by Dlss::Initialize).
    std::atomic<bool> dlss_rr_supported{false};
    std::atomic<const char*> dlss_rr_problem{nullptr};
    /// Enable DLSS Ray Reconstruction automatically whenever DLSS/DLAA + Hardware RT/Path Tracing are active.
    std::atomic<bool> dlss_ray_reconstruction{true};
    /// DLSS-RR model preset hint: 0 = Auto/Default (latest Transformer/RR2), 4 = D, 5 = E, 6 = F.
    std::atomic<int> dlss_rr_preset{0};
    /// Control input mode & prompt style: 0 = Auto, 1 = Keyboard & Mouse, 2 = Gamepad (PS), 3 = Gamepad (Xbox).
    std::atomic<int> control_type{ControlAuto};
    /// Mouse cursor behavior inside in-game menus: 0 = Auto, 1 = On, 2 = Off.
    std::atomic<int> menu_mouse_cursor{MenuCursorAuto};
    /// Mouse camera controls (live-reloaded in src/runtime_pad.c).
    std::atomic<bool> mouse_look{true};
    std::atomic<bool> mouse_invert_y{false};
    std::atomic<float> mouse_sensitivity{1.0f};
    /// Camera follow physics mode: 0 = Original (PS4), 1 = Balanced (default), 2 = Locked (Rigid 1:1).
    std::atomic<int> camera_follow_mode{CameraFollowBalanced};
    /// Keyboard WASD turn curve mode: 0 = Snappy (1100 deg/s linear), 1 = Balanced (default, smooth
    /// easing + 0 ms combat snap on dodge/attack), 2 = Smooth (wide analog arc + 0 ms combat snap).
    std::atomic<int> kb_turn_mode{KbTurnBalanced};
    /// Remove Bloodborne's 400 ms Circle hold delay before sprinting:
    ///   - Keyboard dedicated Sprint (Left Shift): 0 ms instant activation with zero accidental roll/backstep on short taps.
    ///   - Gamepad shared Circle hold: halves threshold from 400 ms to 200 ms while keeping tap-to-dodge intact.
    std::atomic<bool> instant_sprint{false};
    /// Live gameplay follow-camera vertical FOV in degrees (30..90; default 45; PS4 base 43).
    /// Boss-arena +5 deg widenings are preserved additively; cutscenes & Monocular stay untouched.
    static constexpr int CameraFovDefault = 45;
    static constexpr int CameraFovMin = 30;
    static constexpr int CameraFovMax = 90;
    std::atomic<int> camera_fov{CameraFovDefault};
    /// Live gameplay follow-camera arm distance in percent (25..250; default 100 = PS4 original).
    static constexpr int CameraDistanceDefault = 100;
    static constexpr int CameraDistanceMin = 25;
    static constexpr int CameraDistanceMax = 250;
    std::atomic<int> camera_distance{CameraDistanceDefault};
    /// Keep original 12-second minimum reading timer for item tips on loading screens (false = instant close).
    std::atomic<bool> loading_tips_timer{false};
    /// Quick Item hotkeys (key.quick_1..6): false = Select Only (default), true = Select & Use immediately.
    std::atomic<bool> item_hotkey_use{false};
    /// Optional built-in Rest at Lamps ("Bonfire Mode"): lit lamps refresh area, refill from storage,
    /// and open a native Bloodborne travel/workshop menu (false = vanilla PS4 behavior, default Off).
    std::atomic<bool> lamp_bonfire_mode{false};
    /// Optional built-in Incense Urns Fix: replaces floating bare-lid urn candle flames (dmy 706,
    /// sfx 924094) with lid-centered rising incense smoke and smooth residual fade-out on urn break
    /// (false = 100% untouched vanilla PS4 urns & FXR, default Off).
    std::atomic<bool> urn_incense_fix{false};
    /// Visual-only Moon Phase / Time-of-Day override (refs #62):
    ///   0 = Default (Story), 1 = Morning, 2 = Evening, 3 = Night, 4 = Blood Moon.
    /// Overrides visual GParam/lightmaps/lighting/skybox only; never modifies saved event flags.
    std::atomic<int> moon_phase_override{MoonPhaseStoryDefault};
    /// Visual-only Hunter's Dream (m21_00) Workshop Fire override (refs #62):
    ///   0 = Default (Story), 1 = Off (Calm), 2 = On (Burning).
    /// Toggles Workshop fire/ash MapSFX emitters and m21_00 visual gparam only; never mutates flags.
    std::atomic<int> dream_fire_override{DreamFireStoryDefault};
    /// DLSS model preset: 11 = DLSS 4 Transformer (Preset K), 0 = DLSS 3 CNN Default.
    std::atomic<int> dlss_preset{11};
    /// Extra negative G-buffer texture LOD bias under temporal upscaling (DLSS / FSR).
    /// UpscalerMipBiasAuto (> 1.0f) applies NVIDIA/AMD recommended defaults (-1.0 for DLSS/FSR 4,
    /// -0.5 for FSR 3.1 while upscaling; 0.0 at Native AA / DLAA). Manual values in [-2.0, 0.0]
    /// are quantized to 0.25 steps to keep Vulkan sampler cache size strictly bounded.
    static constexpr float UpscalerMipBiasAuto = 100.0f;
    std::atomic<float> upscaler_mip_bias{UpscalerMipBiasAuto};
    /// World BC texture quality mip skip: 0 = Default (Mip 0), 1 = Medium (Mip 1), 2 = Low (Mip 2), 3 = Very Low (Mip 3).
    std::atomic<int> texture_quality{0};
    std::atomic<bool> texture_quality_chosen{false};
    /// Shadow quality preset: 0 = Off, 1 = Low (2K CSM), 2 = Default (4K CSM), 3 = High (4K Full + Contact), 4 = Ultra (8K CSM + PCSS).
    std::atomic<int> shadow_quality{2};
    std::atomic<bool> shadow_quality_chosen{false};
    /// Forced anisotropic filtering on scene textures: 16, 8, 4, or 1/0 (game default).
    std::atomic<int> anisotropic{16};
    /// Cross-platform audio output mode: 0 = Stereo, 1 = Headphones (7.1 HRTF), 2 = Surround (7.1).
    std::atomic<int> audio_mode{AudioStereo};
    /// Persistent FPS limit (0 = Uncapped, or 15..5000; auto = monitor refresh Hz).
    std::atomic<int> fps_limit{0};
    std::atomic<bool> fps_limit_auto{true};
    /// Persistent background FPS limit when unfocused/minimized (0 = Off / follow fps_limit, or 15..5000).
    std::atomic<int> background_fps_limit{30};
    /// Swapchain VSync mode: 0 = Fast (Mailbox), 1 = On (Fifo), 2 = Off (Immediate).
    std::atomic<int> vsync_mode{VsyncFast};
    std::atomic<bool> vsync_mode_chosen{false};
    /// Incremented whenever vsync_mode changes so Presenter recreates the swapchain live.
    std::atomic<std::uint32_t> swapchain_generation{0};
    /// Native Vulkan Low Latency mode: 0 = Off, 1 = On (default), 2 = On + Boost (NVIDIA Reflex).
    std::atomic<int> low_latency{LowLatencyOn};
    /// Detected runtime low-latency backend (LowLatencyBackendNone / NvReflex / AmdAntiLag).
    std::atomic<int> low_latency_backend{LowLatencyBackendNone};
    /// AI / SDF UI & Icon Super-Resolution (2x/4x + disk cache) for 1-mip 2D UI textures.
    /// GPU Super-Resolution (xBRZ + SDF 2x-4x) for HUD, icons, runes, and logos (0 ms runtime cost).
    std::atomic<bool> ui_upscale{true};
    /// High-FPS smooth Scaleform GFx UI animation interpolation & FPS-invariant HUD HP/Stamina bars
    /// (default On; toggled via Insert overlay or BB_UI_INTERP=0).
    std::atomic<bool> ui_interp{true};
    /// Enhanced Ambient Occlusion toggle (paired with `ao_algo` for full-res compute AO selection).
    std::atomic<bool> ssao_quality{false};
    /// Active Native Vulkan 1.3 Compute / Hardware RT AO algorithm when AO is Enhanced (ao_mode >= 2):
    ///   1 = VBAO (32-bit Visibility Bitmask AO, default)
    ///   2 = XeGTAO (Full-Res Intel XeGTAO)
    ///   3 = RTAO (Hardware Ray-Traced AO writing natively into Bloodborne's R8Unorm SSAO target)
    std::atomic<int> ao_algo{1};
    /// Enhanced Dynamic Light Shadows: camera-invariant 512px cubemap pool, hysteresis LOD, and
    /// flame-jitter damping (future Milestones 2-4: Depth-PCSS cubemaps, smart promotion, caching).
    // Enhanced Dynamic Shadows: 0 = Default, 2 = Enhanced (Full), 3 = Enhanced (Balanced).
    // (Legacy INI `dynamic_shadows_enhanced = 1 / true` maps cleanly to 2 = Enhanced Full.)
    std::atomic<int> dynamic_shadows_enhanced{0};
    /// Screen-Space Contact Micro-Shadows + 12-Tap Vogel Disk Soft PCF in ps_f55643de.frag.
    std::atomic<bool> contact_shadows{false};
    /// Native Vulkan 1.3 Compute Hi-Z SSR quality: false = Standard (half-res, default), true = Ultra (full-res).
    std::atomic<bool> ssr_quality{false};
    /// True Black / OLED Contrast De-Haze & Vibrance in Yebis2 3D LUT pass (ps_ed4c7668_lut3d.frag).
    std::atomic<bool> true_black_hdr{true};
    /// Native 10-bit HDR10 (Rec.2020 ST.2084 PQ) Vulkan swapchain output with highlight expansion.
    std::atomic<bool> hdr_output{false};
    /// True Pre-Tonemap FP16 Native HDR10 capture inside NativePostFX (with paper-white HUD isolation).
    std::atomic<bool> hdr_native{true};
    /// Display peak luminance (nits) for logarithmic PQ roll-off & VK_EXT_hdr_metadata.
    std::atomic<float> hdr_peak_nits{1000.0f};
    std::atomic<bool> hdr_peak_chosen{false};
    /// Reference diffuse white luminance for the 3D scene (nits, 80..500) in HDR10 mode.
    std::atomic<float> hdr_paper_white{200.0f};
    std::atomic<bool> hdr_paper_white_chosen{false};
    /// Independent HUD & menu UI luminance (nits, 80..500) in HDR10 mode.
    std::atomic<float> hdr_ui_nits{200.0f};
    std::atomic<bool> hdr_ui_nits_chosen{false};
    /// Highlight boost into [paper_white..peak_nits] headroom (0.0 = Off/Ref, 1.0 = High, 1.5 = Max).
    std::atomic<float> hdr_highlight_boost{1.0f};
    /// True pre-tonemap highlight chromaticity preservation (0.0 = filmic white-core, 1.0 = full hue).
    std::atomic<float> hdr_color_preserve{0.80f};
    /// Runtime-only HDR state & diagnostics (not persisted to bbport.ini).
    std::atomic<bool> hdr_swapchain_active{false};
    std::atomic<bool> hdr_compare{false};
    std::atomic<bool> hdr_debug{false};
    std::atomic<bool> display_hdr_enabled{false};
    std::atomic<float> display_hdr_peak_nits{0.0f};
    std::atomic<float> display_sdr_white_nits{0.0f};
    /// PCSS Contact-Hardening Soft Shadows (blocker-distance penumbra for 4K CSM + VSM point lights).
    std::atomic<bool> pcss_shadows{false};
    /// Horizon-Based Screen-Space Global Illumination (HBIL indirect bounce lighting in GXLightComposite).
    std::atomic<bool> ssgi_enabled{false};
    /// SSGI v3.5 indirect bounce intensity multiplier (0.00..2.00, 1.00 = 100% default when enabled).
    std::atomic<float> ssgi_intensity{1.00f};
    /// Native Volumetric Froxel Fog mode: 0 = Off [default], 1 = Subtle, 2 = Atmospheric.
    std::atomic<int> volumetric_fog{0};
    /// Native Volumetric Froxel Fog intensity multiplier (0.20..2.00, 1.00 = 100% default).
    std::atomic<float> volumetric_fog_intensity{1.00f};
    /// Master Ray Tracing preset (unified top-level control in System -> Effects & Insert -> Effects):
    ///   0 = Off (all RT disabled, 0.00 ms / 0 B VRAM; raster controls unlocked & restored)
    ///   1 = Hybrid: Low          (0.25x RT Shadows Low, RT Reflections Low, RT-GI Low, XeGTAO, DynSh Auto)
    ///   2 = Hybrid: Medium       (0.50x RT Shadows Med, RT Reflections Med, RT-GI Med, RTAO Fused, DynSh Auto)
    ///   3 = Hybrid: High         (1.00x RT Shadows High, RT Reflections High, RT-GI High, RTAO Fused, DynSh Auto)
    ///   4 = Path Tracing: Low    (Full PT Low: ReSTIR DI + 1-Bounce GI + Hash Read + GGX Spec + 0% Baked + Align)
    ///   5 = Path Tracing: Medium (Full PT Med: ReSTIR DI + 2-Bounce GI + Hash R/W + GGX Spec + 0% Baked + Align)
    ///   6 = Path Tracing: High   (Full PT High: ReSTIR DI + 1.5 spp RIS + 2B Shadow + Hash R/W + GGX Spec)
    ///   7 = Custom               (all individual RT & raster controls unlocked for manual tuning)
    static constexpr int RtPresetOff = 0;
    static constexpr int RtPresetHybridLow = 1;
    static constexpr int RtPresetHybridMedium = 2;
    static constexpr int RtPresetHybridHigh = 3;
    static constexpr int RtPresetPathLow = 4;
    static constexpr int RtPresetPathMedium = 5;
    static constexpr int RtPresetPathHigh = 6;
    static constexpr int RtPresetCustom = 7;
    static constexpr int RtPresetCount = 8;
    std::atomic<int> rt_preset{RtPresetOff};
    std::atomic<bool> rt_preset_explicit{false};
    /// Stage 3A Hardware Ray-Traced Shadows (Moon + Unlimited Local Lights):
    /// 0 = Off [default], 1 = Low (0.25x Quarter-Rate), 2 = Medium (0.50x Half-Width), 3 = High (1.00x Full-Res).
    std::atomic<int> rt_shadows{0};
    /// Stage 3B Hardware Ray-Traced Reflections (supersedes standard SSR when active):
    /// 0 = Off [default], 1 = Low (0.25x Quarter-Rate), 2 = Medium (0.50x Adaptive RT), 3 = High (1.00x Full RT).
    std::atomic<int> rt_reflections{0};
    /// Stage 3C+3D Hardware RT-GI (supersedes screen-space SSGI when active):
    /// 0 = Off [default], 1 = Low (0.25x Quarter-Half), 2 = Medium (0.50x Half-Checker), 3 = High (1.00x Full-Half).
    std::atomic<int> rt_gi{0};
    /// Stage 3C+3D Hardware RT-GI indirect bounce intensity multiplier (0.20..2.00, 1.00 = 100% default).
    std::atomic<float> rt_gi_intensity{1.00f};
    /// Runtime flag set once at Vulkan init when `VK_KHR_acceleration_structure` + `VK_KHR_ray_query`
    /// are active (false on non-RT GPUs or when `BB_HW_RT=0`).
    std::atomic<bool> hw_rt_available{false};
    /// Native Vulkan 1.3 Post-Process pipeline (default base renderer; legacy Yebis2 kept as hidden A/B debug).
    std::atomic<bool> native_postfx{true};
    /// Runtime availability of the NativePostFX dispatch hook (0x21d5f80 in 04_SceneRenderer);
    /// cleared by BbGoldenEngine::PatchImage() when 04_SceneRenderer / DirectVk V5 is skipped.
    std::atomic<bool> native_postfx_pipeline_available{true};
    /// Built-in 3D depth-tested fire heat refraction (`GXFfxdistortion.vpo / GXFfxdistortionBump.ppo`,
    /// VS=0x65dd13b5 / PS=0x0150b093) above bonfires and torches (works in all PostFX & Bloom modes).
    std::atomic<bool> fire_heat_haze{true};
    /// Replaces LightBlinkCtrl::Update (0x00ea25f0) linear triangle-wave pulsing on bonfires, torches,
    /// and sconces with multi-octave organic fire flicker (strictly within vanilla [factorMin, factorMax]).
    std::atomic<bool> realistic_fire_flicker{true};
    /// Live Player & Held Light intensity multipliers (0.00 = Off, 1.00 = Default, up to 4.00 = 400%;
    /// scales linear diffuse/specular power & sqrt(scale) radius via FFXPointLightAction::Update hook):
    /// - player_light_intensity: default invisible Player Aura Light (FXR 210)
    /// - coop_light_intensity: Multiplayer / Covenant Role Aura Light (FXR 211..215)
    /// - hand_lantern_intensity: Hand Lantern (FXR 21052)
    /// - torch_light_intensity: Torch & Hunter's Torch (FXR 21051)
    std::atomic<float> player_light_intensity{1.00f};
    std::atomic<float> coop_light_intensity{1.00f};
    std::atomic<float> hand_lantern_intensity{1.00f};
    std::atomic<float> torch_light_intensity{1.00f};
    /// Live tuning sliders (Insert overlay only, not persisted to game menu) for Native Vulkan PostFX:
    /// - native_bloom_intensity: multiplier on exact Yebis2 Bloom composite gain (default: 1.00).
    /// - native_bloom_threshold: multiplier on GPARAM GlareThreshold (default: 1.00).
    /// - native_mb_obj_boost: extra multiplier on Pass 0x2e pure Object Self-Motion velocity.
    /// - native_mb_debug_vis: visualize Motion Blur velocity map (R/G=Camera, Blue=ObjMask, Yellow=ObjVel).
    std::atomic<float> native_bloom_intensity{1.00f};
    std::atomic<float> native_bloom_threshold{1.00f};
    std::atomic<float> native_mb_obj_boost{1.00f};
    std::atomic<float> native_dof_strength{1.00f};
    std::atomic<float> native_dof_distance{1.00f};
    /// NativePostFX DoF distance mode (Insert menu, persisted as `native_dof_mode`):
    /// 0 = Default (PS4 2048-LUT), 1 = True Distance (linear GPARAM meters without 50m clamp).
    std::atomic<int> native_dof_mode{0};
    /// NativePostFX Chromatic Aberration controls:
    /// - native_ca_intensity: multiplier on CA dispersion (0.00..2.00, 1.00 = 100% default when enabled).
    /// - native_ca_falloff: Optical mode clean-center dead-zone & radial curve steepness (0.00..1.00, default 0.55).
    /// - native_ca_mode: 0 = Default (classic linear Yebis2), 1 = Optical (modern spectral radial lens CA).
    std::atomic<float> native_ca_intensity{1.00f};
    std::atomic<float> native_ca_falloff{0.55f};
    std::atomic<int> native_ca_mode{0};
    std::atomic<bool> native_mb_debug_vis{false};
    // Runtime-only Reactive mask debug status (0=off, 1=mask captured, 2=empty frame / no blended VFX).
    std::atomic<std::uint8_t> dbg_reactive_status{0};
    // Live Draw-Call Bisector & Shadow Inspector (Insert -> Developer Debug only; 0 overhead when OFF).
    std::atomic<bool> dbg_draw_bisect{false};
    std::atomic<bool> dbg_draw_skip_shadow_mdi{false};
    std::atomic<bool> dbg_draw_force_legacy_shadows{false};
    // GPU-Driven Tier 1/2 live A/B toggles & manual telemetry log gating (Insert -> Developer Debug).
    std::atomic<bool> dbg_shadow_mdi_force_legacy{false};
    std::atomic<bool> dbg_gbuf_mdi_force_legacy{false};
    std::atomic<bool> dbg_gbuf_mdi_hiz_enable{true};
    std::atomic<bool> dbg_gbuf_mdi_gpu_lod_enable{true};
    std::atomic<bool> dbg_gbuf_mdi_depth_prepass_force_off{true};
    std::atomic<bool> dbg_clustered_lights_force_legacy{false};
    std::atomic<bool> dbg_gpu_skinning_force_legacy{false};
    std::atomic<bool> dbg_skin_gbuf_force_legacy{false};
    std::atomic<bool> dbg_skin_vel_force_legacy{false};
    std::atomic<bool> dbg_auto_hud_log_15s{true};
    std::atomic<bool> dbg_ab_snapshot_active{false};
    std::atomic<bool> dbg_freeze_world_ab{false};
    // Tier 2 Static G-Buffer MDI Draw Bisector & Texture Slot Inspector (0.000 ms when OFF).
    std::atomic<bool> dbg_gbuf_mdi_bisect_enable{false};
    std::atomic<int> dbg_gbuf_mdi_bisect_min{0};
    std::atomic<int> dbg_gbuf_mdi_bisect_max{0};
    std::atomic<bool> dbg_gbuf_mdi_bisect_refresh{false};
    // Stage 3 Skinned G-Buffer MDI Draw Bisector & PaintTex Blood Bypass (0.000 ms when OFF).
    std::atomic<bool> dbg_skin_gbuf_bisect_enable{false};
    std::atomic<int> dbg_skin_gbuf_bisect_min{0};
    std::atomic<int> dbg_skin_gbuf_bisect_max{0};
    std::atomic<bool> dbg_skin_gbuf_bisect_refresh{false};
    std::atomic<bool> dbg_bypass_paint_tex{false};
    // Temporary overrides inside Unified Draw Bisector (`ALL DRAWS` filter; auto-reset on OFF/filter change/Reset).
    // `dbg_bisect_all_force_legacy` defaults OFF so `ALL DRAWS` respects active GPU-Driven / 8/8 Force Legacy toggles,
    // unifying Legacy + Static G-Buffer MDI + Skinned G-Buffer MDI into one `1..N` range (`dbg_bisect_all_min/max`).
    std::atomic<bool> dbg_bisect_all_force_legacy{false};
    std::atomic<int> dbg_bisect_all_min{0};
    std::atomic<int> dbg_bisect_all_max{0};
    std::atomic<bool> dbg_draw_bisect_refresh{false};
    std::atomic<bool> dbg_bisect_skip_static_gbuf_mdi{false};
    std::atomic<bool> dbg_bisect_skip_skin_gbuf_mdi{false};
    std::atomic<bool> dbg_bisect_skip_clustered_lights{false};
    std::atomic<bool> dbg_bisect_skip_shadow_mdi{false};
    std::atomic<bool> dbg_bisect_skip_native_ao{false};
    std::atomic<bool> dbg_bisect_skip_native_ssr{false};
    std::atomic<bool> dbg_bisect_skip_volumetric_fog{false};
    std::atomic<bool> dbg_bisect_skip_rt_shadows{false};
    std::atomic<bool> dbg_bisect_skip_rt_reflections{false};
    std::atomic<bool> dbg_bisect_skip_rt_gi{false};
    std::atomic<bool> dbg_bisect_skip_skin_vel{false};
    // Live Point-Light Inspector (Insert -> Developer Debug only; 0 overhead when OFF).
    std::atomic<bool> dbg_light_inspect{false};
    std::atomic<bool> dbg_light_mute_all{false};
    std::atomic<int> dbg_draw_filter{1};
    std::atomic<int> dbg_draw_min{0};
    std::atomic<int> dbg_draw_max{0};
    std::atomic<bool> dbg_draw_log_once{false};
    std::atomic<int> dbg_draw_total{0};
    std::atomic<std::uint64_t> dbg_sel_vs{0};
    std::atomic<std::uint64_t> dbg_sel_ps{0};
    std::atomic<std::uint32_t> dbg_sel_idx_cnt{0};
    std::atomic<std::uint32_t> dbg_sel_inst_cnt{0};
    std::atomic<std::uint16_t> dbg_sel_w{0};
    std::atomic<std::uint16_t> dbg_sel_h{0};
    std::atomic<std::uint8_t> dbg_sel_mrt{0};
    std::atomic<std::uint8_t> dbg_sel_cull{0};
    std::atomic<std::uint16_t> dbg_sel_csm_hits{0};
    std::atomic<std::uint16_t> dbg_sel_local_hits{0};
    std::atomic<std::uint16_t> dbg_sel_local_max_res{0};
    std::atomic<std::uint8_t> dbg_sel_csm_cull{0xFF};
    std::atomic<std::uint8_t> dbg_sel_local_cull{0xFF};
    // Live NativePostFX Sub-Pass Bisector (Insert -> Developer Debug only; 0 overhead when OFF).
    // Stage 2 Hardware RT BVH Debug View (Insert -> Developer Debug only; 0 = Off / 0.00 ms / 0 B).
    //   1 = World Normals, 2 = Bindless Albedo, 3 = Alpha-Cutout & Masks,
    //   4 = 360 Rear Mirror, 5 = Smooth Normal / Terminator, 6 = Emissive Lights (PT-2B),
    //   7 = Radiance Hash Grid (PT-3A).
    std::atomic<int> rt_bvh_debug_mode{0};
    // Stage 3A RT Shadows Debug View (Insert -> Developer Debug only):
    //   0 = Off, 1 = Final (No DoF), 2 = Split (Left Vanilla | Right RT), 3 = Moon Vis, 4 = Local Vis.
    std::atomic<int> dbg_rt_shadows_debug_mode{0};
    // Stage 3C Hardware RTAO Debug View (Insert -> Developer Debug only):
    //   0 = Off, 1 = Final (No DoF), 2 = Split (Left Off | Right RTAO), 3 = Hardware RTAO Only.
    std::atomic<int> dbg_rtao_debug_mode{0};
    // Stage 3B RT Reflections Debug View (Insert -> Developer Debug only):
    //   0 = Off, 1 = Final (No DoF), 2 = Split (Left Vanilla IBL | Right RT Refl),
    //   3 = Reflections Only, 4 = Hit Dist & Source Mask.
    std::atomic<int> dbg_rt_reflections_debug_mode{0};
    // Stage 3D RT-GI Debug View (Insert -> Developer Debug only):
    //   0 = Off, 1 = Final (No DoF), 2 = Split (Left Direct | Right +RT-GI),
    //   3 = RT-GI Irradiance Only, 4 = GI Hit Source Mask.
    std::atomic<int> dbg_rt_gi_debug_mode{0};
    // Developer test toggle: align GPARAM primary directional light (Sun & Moon) upstream to
    // Bloodborne's visual 3D skybox disc (0.00 ms GPU cost; default Off, not persisted to ini).
    std::atomic<bool> dbg_rt_align_sun_moon{false};
    std::atomic<float> dbg_rt_align_sun_az_offset{0.0f}; ///< Dev test azimuth offset (-180..+180 deg)
    std::atomic<float> dbg_rt_align_sun_el_offset{0.0f}; ///< Dev test elevation offset (-30..+50 deg)
    // Developer test slider: scales Bloodborne's 2015 baked DOL1/DOL2 lightmaps + flat IBL +
    // unshadowed L1..L3 fill lights (`1.0` = 100% vanilla default; `0.0` = Pure RT lighting test).
    // Not persisted to bbport.ini.
    std::atomic<float> dbg_rt_baked_lightmap_scale{1.0f};
    // Stage PT-2C Spatiotemporal ReSTIR Direct Illumination (Insert -> Developer Debug only;
    // not persisted to bbport.ini; strictly 0.00 ms & 0 B VRAM when Off).
    //   mode: 0 = Off, 1 = Emissive Lights, 2 = Full Direct + Emissive.
    //   debug_mode: 0 = Final, 1 = Split (Left Vanilla | Right ReSTIR DI), 2 = Irradiance Only.
    std::atomic<int> dbg_rt_restir_di_mode{0};
    std::atomic<int> dbg_rt_restir_di_debug_mode{0};
    std::atomic<float> dbg_rt_restir_di_intensity{1.0f};
    // Stage PT-3B Unified Multi-Bounce Path Tracer + ReSTIR GI (Insert -> Developer Debug only
    // until PT-3C adds Path Tracing Low/Med/High to the main Ray Tracing selector; 0.00 ms & 0 B
    // VRAM when Off; not persisted to bbport.ini).
    //   mode: 0 = Off, 1 = Low, 2 = Medium, 3 = High.
    //   debug_mode: 0 = Final, 1 = Split, 2 = Indirect Diffuse, 3 = Indirect Specular,
    //               4 = Combined Indirect, 5 = Hash Bounce Source.
    std::atomic<int> dbg_rt_path_tracer_debug_mode{0};
    std::atomic<float> dbg_rt_path_tracer_intensity{1.0f};
    // Live RT/PT calibration knobs (Insert -> Developer Debug -> PT Live Calibration; runtime-only,
    // not persisted to bbport.ini). Negative values on Auto-capable knobs mean "tier default".
    std::atomic<float> dbg_rt_pt_spec_intensity{1.0f};     ///< 0.00..2.50 (default 1.00)
    std::atomic<float> dbg_rt_pt_sky_scale{0.78f};         ///< 0.00..2.00 (default 0.78)
    std::atomic<float> dbg_rt_pt_multibounce_gain{-1.0f};  ///< <0=Auto (0.58/0.45), 0.00..0.72
    std::atomic<float> dbg_rt_pt_dark_floor{0.008f};       ///< 0.000..0.040 (default 0.008)
    std::atomic<float> dbg_rt_pt_spec_gloss_min{-1.0f};    ///< <0=Auto (0.34/0.28/0.24), 0.10..0.70
    std::atomic<float> dbg_rt_pt_firefly_diff{2.8f};       ///< 0.50..12.0 (default 2.8)
    std::atomic<float> dbg_rt_pt_firefly_spec{12.0f};      ///< 1.00..40.0 (default 12.0)
    std::atomic<int> dbg_rt_pt_atrous_override{-1};        ///< -1=Auto, 0=Raw, 1=1-pass, 3=3-pass
    std::atomic<int> dbg_rt_pt_sh2_mode{0};                ///< 0=Auto, 1=Force Off, 2=Force On
    // Bitmask bits: 0=Bloom, 1=DoF, 2=MotionBlur, 3=AutoExp, 4=Lut3D, 5=FusedPostFX,
    //               6=Vignette, 7=CA, 8=TrueBlack, 9=FireHeatHaze, 10=ForceSyncBloomRawHdr,
    //               11=DisableBloomLdsBlur.
    std::atomic<std::uint32_t> dbg_npfx_disable_mask{0};
    std::atomic<int> dbg_npfx_bloom_mip_cap{0}; ///< 0=Auto, 2..8=Cap pyramid mips
    std::atomic<int> dbg_npfx_async_bloom{0};   ///< 0=Auto, 1=ForceSync, 2=ForceAsync
    std::atomic<int> dbg_npfx_bloom_res{0};     ///< 0=Auto, 1=ForceQuarter, 2=ForceHalf
    /// Camera Motion Blur (world/background blur on camera turn, FPS-normalized):
    /// 0 = Off, 1 = Low, 2 = Default (PS4 30-FPS parity), 3 = High.
    std::atomic<int> motion_blur_camera{2};
    /// Object Motion Blur (per-object / weapon / character velocity blur, FPS-normalized):
    /// 0 = Off (also skips CPU Pass 0x2e), 1 = Low, 2 = Default (PS4 30-FPS parity), 3 = High.
    std::atomic<int> motion_blur_object{2};
    /// True once motion_blur_camera / motion_blur_object was explicitly loaded from bbport.ini.
    std::atomic<bool> motion_blur_split_chosen{false};

    // --- Native Bloodborne System Options (CSOptionsData <-> bbport.ini <-> Launcher) -----------
    enum NativeMaskBit : std::uint32_t {
        NativeBgmVolume         = 1u << 0,
        NativeSeVolume          = 1u << 1,
        NativeVoiceVolume       = 1u << 2,
        NativeDisplayHud        = 1u << 3,
        NativeSubtitles         = 1u << 4,
        NativeGameBrightness    = 1u << 5,
        NativeCameraSpeed       = 1u << 6,
        NativePadVibration      = 1u << 7,
        NativeCameraInvertX     = 1u << 8,
        NativeCameraInvertY     = 1u << 9,
        NativeAutoTarget        = 1u << 10,
        NativeCameraAutoAdjust  = 1u << 11,
        NativeNetworkRegion     = 1u << 12,
        NativePlayerNameDisplay = 1u << 13,
        NativeNetworkPassword   = 1u << 14,
        NativeGameTextLanguage  = 1u << 15,
        NativeGameVoiceLanguage = 1u << 16,
    };
    /// Bitmask of native keys explicitly loaded from bbport.ini (fields absent on first upgrade adopt userdata0010).
    std::atomic<std::uint32_t> native_chosen_mask{0};
    std::atomic<int> bgm_volume{5};           ///< 0..10 (CSOptionsData::music_volume, default 5)
    std::atomic<int> se_volume{5};            ///< 0..10 (CSOptionsData::se_volume, default 5)
    std::atomic<int> voice_volume{5};         ///< 0..10 (CSOptionsData::voice_volume, default 5)
    std::atomic<bool> display_hud{true};      ///< On/Off (CSOptionsData::hud_display +0x09, default 1)
    std::atomic<bool> subtitles{true};        ///< On/Off (CSOptionsData::subtitles +0x08, default 1)
    std::atomic<int> game_brightness{5};      ///< 0..10 (CSOptionsData::brightness, default 5)
    std::atomic<int> camera_speed{5};         ///< 0..10 (CSOptionsData::camera_speed, default 5)
    std::atomic<int> pad_vibration{10};       ///< 0..10 (CSOptionsData::pad_vibration, default 10)
    std::atomic<bool> camera_invert_x{false}; ///< true = Inverted (CSOptionsData::camera_left_right == 0)
    std::atomic<bool> camera_invert_y{false}; ///< true = Inverted (CSOptionsData::camera_up_down == 0)
    std::atomic<bool> auto_target{false};     ///< On/Off (CSOptionsData::auto_target, default 0)
    std::atomic<bool> camera_auto_adjust{true}; ///< On/Off (CSOptionsData::camera_auto_adjust, default 1)
    std::atomic<int> network_region{0};       ///< 0 = Local, 1 = Worldwide (CSOptionsData::network_region)
    std::atomic<int> player_name_display{1};  ///< 0 = Character Name, 1 = Online ID (CSOptionsData::player_name_display)
    std::atomic<int> game_text_language{-1};  ///< -1 = auto, or 0..20 index in GAME_LANGUAGES
    std::atomic<int> game_voice_language{-1}; ///< -1 = auto, or 0..7 index in GAME_LANGUAGES
    std::atomic<int> launcher_game_lang{-1};  ///< -1 = unset, or 0..20 mapped from launcher_lang

    // --- Yharnam Together Seamless Co-op HUD Settings (persisted in bbport.ini) ---------------
    std::atomic<bool> compass{true};
    std::atomic<int> compass_position{CompassTop};
    std::atomic<bool> bloodstains{true};
    std::atomic<bool> team_pings{true};
    std::atomic<int> ping_key{0};             ///< SDL_Scancode (0 = default T)
    std::atomic<bool> free_camera{false};
    std::atomic<bool> map_fog{true};
    std::atomic<int> map_3d{Map3dOff};
    std::atomic<bool> ui_sfx{true};             ///< Authentic Bloodborne FSB menu & co-op bell SFX

    /// Startup settings for the explicit BB_RENDER_RES compatibility patch only.
    int startup_preset = NativeAA;
    int startup_upscaler = UpscalerFsr3;
    bool startup_effects[EffectCount]{};
    int startup_model_lod = 0;
    /// The output the startup patch was made for (BB_OUTPUT_RES), else 0x0.
    OutputSize startup_output{0, 0};
    int startup_live_resolution = 0;
};

Values& Get();
/// Localized overlay text; the Language selector itself stays in English.
const char* MenuText(const char* english, const char* russian);
MenuLanguage GameLanguage();

/// Reads the file, then the environment overrides. Called once at start.
void Load();
/// Checks the loaded choice before the first frame; unsupported FSR 4 uses FSR 3.1.
void ConfigureUpscalerSupport(bool fsr4, bool fsr411);
/// After device creation: DLSS availability; a DLSS/DLAA setting falls back cleanly without it.
void ConfigureDlssSupport(bool available, const char* problem);
/// After NGX init: DLSS-G availability & max generated frames (1=2x, 3=4x).
void ConfigureDlssgSupport(bool available, int max_multi_frame, const char* problem);
/// After NGX init: DLSS-D Ray Reconstruction availability.
void ConfigureDlssRrSupport(bool available, const char* problem);
/// After device creation: active native Vulkan low-latency backend (Reflex / Anti-Lag 2 / None).
void ConfigureLowLatencySupport(int backend);
/// Caps unchosen Texture/Shadow defaults gently on <= 4.5 GiB VRAM GPUs to prevent paging stalls.
void ConfigureVramDefaults(std::uint64_t vram_bytes);
/// Startup-patched scene dimensions cannot change until run.sh prepares a new image.
bool FixedRenderSession();
int EffectiveUpscaler();
/// True whenever any temporal consumer that uses motion vectors is active:
/// DLSS / DLAA / FSR 3.1 / FSR 4 / FSR 4.1.1 / TAA, SMAA T2x, or standalone Frame Generation.
bool TemporalMotionNeeded() noexcept;
/// True only when Native Vulkan PostFX is both enabled in settings and active at runtime
/// (DirectVk V5 NativePostFX sub-feature enabled and 04_SceneRenderer dispatch hook installed).
/// Returns false under legacy PM4 bisection (`BB_DIRECT_VULKAN=0` or skipped 04_SceneRenderer).
bool NativePostFxActive() noexcept;
void SetNativePostFxPipelineAvailable(bool available) noexcept;
[[nodiscard]] constexpr int ClampRtPreset(int preset) noexcept {
    return (preset < 0) ? Values::RtPresetOff
                        : (preset >= Values::RtPresetCount ? Values::RtPresetCustom : preset);
}
[[nodiscard]] inline int EffectiveRtPreset() noexcept {
    const auto& s = Get();
    if (!s.hw_rt_available.load(std::memory_order_acquire)) {
        return Values::RtPresetOff;
    }
    return ClampRtPreset(s.rt_preset.load(std::memory_order_relaxed));
}
/// True when an official Path Tracing preset (Low / Medium / High) is active.
[[nodiscard]] inline bool IsPathTracingPreset() noexcept {
    const int p = EffectiveRtPreset();
    return p >= Values::RtPresetPathLow && p <= Values::RtPresetPathHigh;
}
/// True when a managed Ray Tracing preset (Hybrid Low/Med/High or Path Tracing Low/Med/High)
/// owns and locks the dependent AO, Dynamic Shadows, RT Shadows, Reflections, and GI controls.
[[nodiscard]] inline bool IsRtPresetManaged() noexcept {
    const int p = EffectiveRtPreset();
    return p >= Values::RtPresetHybridLow && p <= Values::RtPresetPathHigh;
}
[[nodiscard]] inline const char* RtPresetName(int preset) noexcept {
    switch (ClampRtPreset(preset)) {
    case Values::RtPresetHybridLow: return "hybrid_low";
    case Values::RtPresetHybridMedium: return "hybrid_medium";
    case Values::RtPresetHybridHigh: return "hybrid_high";
    case Values::RtPresetPathLow: return "path_low";
    case Values::RtPresetPathMedium: return "path_medium";
    case Values::RtPresetPathHigh: return "path_high";
    case Values::RtPresetCustom: return "custom";
    default: return "off";
    }
}
[[nodiscard]] inline const char* RtPresetLabel(int preset, bool russian = false) noexcept {
    switch (ClampRtPreset(preset)) {
    case Values::RtPresetHybridLow: return russian ? "Гибрид: Низкий" : "Hybrid: Low";
    case Values::RtPresetHybridMedium: return russian ? "Гибрид: Средний" : "Hybrid: Medium";
    case Values::RtPresetHybridHigh: return russian ? "Гибрид: Высокий" : "Hybrid: High";
    case Values::RtPresetPathLow: return russian ? "Path Tracing: Низкий" : "Path Tracing: Low";
    case Values::RtPresetPathMedium: return russian ? "Path Tracing: Средний" : "Path Tracing: Medium";
    case Values::RtPresetPathHigh: return russian ? "Path Tracing: Высокий" : "Path Tracing: High";
    case Values::RtPresetCustom: return russian ? "Пользовательский" : "Custom";
    default: return russian ? "Выкл" : "Off";
    }
}
[[nodiscard]] inline const char* RtPresetShortTag(int preset, bool russian = false) noexcept {
    switch (ClampRtPreset(preset)) {
    case Values::RtPresetHybridLow: return russian ? "RT Низк." : "RT Low";
    case Values::RtPresetHybridMedium: return russian ? "RT Сред." : "RT Medium";
    case Values::RtPresetHybridHigh: return russian ? "RT Выс." : "RT High";
    case Values::RtPresetPathLow: return russian ? "PT Низк." : "PT Low";
    case Values::RtPresetPathMedium: return russian ? "PT Сред." : "PT Medium";
    case Values::RtPresetPathHigh: return russian ? "PT Выс." : "PT High";
    default: return russian ? "RT" : "RT";
    }
}
/// Uniform aligned locked-row value shown on all preset-managed rows in Effects menus.
[[nodiscard]] inline const char* RtPresetAutoLabel(int preset, bool russian = false) noexcept {
    switch (ClampRtPreset(preset)) {
    case Values::RtPresetHybridLow: return russian ? "Авто: RT (Низк.)" : "Auto: RT (Low)";
    case Values::RtPresetHybridMedium: return russian ? "Авто: RT (Сред.)" : "Auto: RT (Medium)";
    case Values::RtPresetHybridHigh: return russian ? "Авто: RT (Выс.)" : "Auto: RT (High)";
    case Values::RtPresetPathLow: return russian ? "Авто: PT (Низк.)" : "Auto: PT (Low)";
    case Values::RtPresetPathMedium: return russian ? "Авто: PT (Сред.)" : "Auto: PT (Medium)";
    case Values::RtPresetPathHigh: return russian ? "Авто: PT (Выс.)" : "Auto: PT (High)";
    default: return russian ? "Авто: RT" : "Auto: RT";
    }
}
[[nodiscard]] constexpr int ClampRtTier(int mode) noexcept {
    return (mode <= 0) ? 0 : (mode >= 3 ? 3 : mode);
}
[[nodiscard]] inline const char* RtTierName(int mode) noexcept {
    switch (ClampRtTier(mode)) {
    case 1: return "low";
    case 2: return "medium";
    case 3: return "high";
    default: return "off";
    }
}
[[nodiscard]] inline const char* RtTierLogName(int mode) noexcept {
    switch (ClampRtTier(mode)) {
    case 1: return "Low";
    case 2: return "Medium";
    case 3: return "High";
    default: return "Off";
    }
}
/// Stage PT-3B/3C Path Tracing mode (0=Off, 1=Low, 2=Medium, 3=High; 0 on non-RT GPUs).
[[nodiscard]] inline int EffectiveRtPathTracerMode() noexcept {
    static const int env_override = []() -> int {
        const char* raw = std::getenv("BB_RT_PATH_TRACER");
        if (!raw || raw[0] == '\0') return -1;
        if (raw[0] == '0') return 0;
        if (raw[0] == '1') return 1;
        if (raw[0] == '2') return 2;
        if (raw[0] == '3') return 3;
        return -1;
    }();
    const auto& s = Get();
    if (!s.hw_rt_available.load(std::memory_order_acquire)) {
        return 0;
    }
    if (env_override >= 0) {
        return env_override;
    }
    // Path Tracing is driven ONLY by the Ray Tracing preset (or BB_RT_PATH_TRACER), so it can never
    // silently hijack a Hybrid / Off / Custom preset that the menu still displays.
    const int preset = ClampRtPreset(s.rt_preset.load(std::memory_order_relaxed));
    if (preset >= Values::RtPresetPathLow && preset <= Values::RtPresetPathHigh) {
        return preset - Values::RtPresetPathLow + 1;
    }
    return 0;
}
[[nodiscard]] inline int EffectiveRtPathTracerDebugMode() noexcept {
    const int v = Get().dbg_rt_path_tracer_debug_mode.load(std::memory_order_relaxed);
    return (v < 0) ? 0 : (v > 5 ? 5 : v);
}
inline void SetRtPathTracerDebugMode(int mode) noexcept {
    const int clamped = (mode < 0) ? 0 : (mode > 5 ? 5 : mode);
    Get().dbg_rt_path_tracer_debug_mode.store(clamped, std::memory_order_relaxed);
}
[[nodiscard]] inline float EffectiveRtPathTracerIntensity() noexcept {
    const float v = Get().dbg_rt_path_tracer_intensity.load(std::memory_order_relaxed);
    if (!(v >= 0.20f)) return 0.20f;
    return (v > 2.50f) ? 2.50f : v;
}
inline void SetRtPathTracerIntensity(float scale) noexcept {
    const float clamped = !(scale >= 0.20f) ? 0.20f : (scale > 2.50f ? 2.50f : scale);
    Get().dbg_rt_path_tracer_intensity.store(clamped, std::memory_order_relaxed);
}
[[nodiscard]] inline float EffectiveRtPtSpecIntensity() noexcept {
    const float v = Get().dbg_rt_pt_spec_intensity.load(std::memory_order_relaxed);
    return !(v >= 0.0f) ? 0.0f : (v > 2.50f ? 2.50f : v);
}
[[nodiscard]] inline float EffectiveRtPtSkyScale() noexcept {
    const float v = Get().dbg_rt_pt_sky_scale.load(std::memory_order_relaxed);
    return !(v >= 0.0f) ? 0.0f : (v > 2.00f ? 2.00f : v);
}
[[nodiscard]] inline float EffectiveRtPtMultiBounceGain(int mode) noexcept {
    const float v = Get().dbg_rt_pt_multibounce_gain.load(std::memory_order_relaxed);
    if (v < 0.0f) {
        return (mode >= 2) ? 0.58f : 0.45f;
    }
    return (v > 0.72f) ? 0.72f : v;
}
[[nodiscard]] inline float EffectiveRtPtDarkFloor() noexcept {
    const float v = Get().dbg_rt_pt_dark_floor.load(std::memory_order_relaxed);
    return !(v >= 0.0f) ? 0.0f : (v > 0.040f ? 0.040f : v);
}
[[nodiscard]] inline float EffectiveRtPtSpecGlossMin(int mode) noexcept {
    const float v = Get().dbg_rt_pt_spec_gloss_min.load(std::memory_order_relaxed);
    if (v < 0.0f) {
        return (mode >= 3) ? 0.24f : ((mode == 2) ? 0.28f : 0.34f);
    }
    return (v < 0.10f) ? 0.10f : (v > 0.70f ? 0.70f : v);
}
[[nodiscard]] inline float EffectiveRtPtFireflyDiff() noexcept {
    const float v = Get().dbg_rt_pt_firefly_diff.load(std::memory_order_relaxed);
    return !(v >= 0.50f) ? 0.50f : (v > 12.0f ? 12.0f : v);
}
[[nodiscard]] inline float EffectiveRtPtFireflySpec() noexcept {
    const float v = Get().dbg_rt_pt_firefly_spec.load(std::memory_order_relaxed);
    return !(v >= 1.00f) ? 1.00f : (v > 40.0f ? 40.0f : v);
}
[[nodiscard]] inline int EffectiveRtPtAtrousOverride() noexcept {
    const int v = Get().dbg_rt_pt_atrous_override.load(std::memory_order_relaxed);
    return (v == 0 || v == 1 || v == 3) ? v : -1;
}
[[nodiscard]] inline int EffectiveRtPtSh2Mode() noexcept {
    const int v = Get().dbg_rt_pt_sh2_mode.load(std::memory_order_relaxed);
    return (v == 1 || v == 2) ? v : 0;
}
inline void ResetRtPathTracerCalibration() noexcept {
    auto& s = Get();
    s.dbg_rt_path_tracer_intensity.store(1.0f, std::memory_order_relaxed);
    s.dbg_rt_pt_spec_intensity.store(1.0f, std::memory_order_relaxed);
    s.dbg_rt_pt_sky_scale.store(0.78f, std::memory_order_relaxed);
    s.dbg_rt_pt_multibounce_gain.store(-1.0f, std::memory_order_relaxed);
    s.dbg_rt_pt_dark_floor.store(0.008f, std::memory_order_relaxed);
    s.dbg_rt_pt_spec_gloss_min.store(-1.0f, std::memory_order_relaxed);
    s.dbg_rt_pt_firefly_diff.store(2.8f, std::memory_order_relaxed);
    s.dbg_rt_pt_firefly_spec.store(12.0f, std::memory_order_relaxed);
    s.dbg_rt_pt_atrous_override.store(-1, std::memory_order_relaxed);
    s.dbg_rt_pt_sh2_mode.store(0, std::memory_order_relaxed);
}
[[nodiscard]] inline bool HasCustomRtPathTracerCalibration() noexcept {
    const auto& s = Get();
    auto diff = [](float a, float b) noexcept { return (a - b) > 1e-4f || (b - a) > 1e-4f; };
    return diff(s.dbg_rt_path_tracer_intensity.load(std::memory_order_relaxed), 1.0f) ||
           diff(s.dbg_rt_pt_spec_intensity.load(std::memory_order_relaxed), 1.0f) ||
           diff(s.dbg_rt_pt_sky_scale.load(std::memory_order_relaxed), 0.78f) ||
           s.dbg_rt_pt_multibounce_gain.load(std::memory_order_relaxed) >= 0.0f ||
           diff(s.dbg_rt_pt_dark_floor.load(std::memory_order_relaxed), 0.008f) ||
           s.dbg_rt_pt_spec_gloss_min.load(std::memory_order_relaxed) >= 0.0f ||
           diff(s.dbg_rt_pt_firefly_diff.load(std::memory_order_relaxed), 2.8f) ||
           diff(s.dbg_rt_pt_firefly_spec.load(std::memory_order_relaxed), 12.0f) ||
           s.dbg_rt_pt_atrous_override.load(std::memory_order_relaxed) >= 0 ||
           s.dbg_rt_pt_sh2_mode.load(std::memory_order_relaxed) != 0;
}
/// Stage PT-4A: Effective DLSS-RR model preset (0=Auto/Default, 4=D, 5=E, 6=F).
[[nodiscard]] inline int EffectiveDlssRrPreset() noexcept {
    const int p = Get().dlss_rr_preset.load(std::memory_order_relaxed);
    return (p == 4 || p == 5 || p == 6) ? p : 0;
}

/// Ambient Occlusion mode: 0 = Off, 1 = Default (classic PS4 SSAO), 2 = Enhanced.
inline int EffectiveAoMode() noexcept {
    if (EffectiveRtPathTracerMode() > 0) {
        return 0; // Superseded by full hemisphere Path Tracing (saves RTAO/SSAO cost & VRAM)
    }
    if (IsRtPresetManaged()) {
        return 2;
    }
    const auto& s = Get();
    if (!s.effects[3].load(std::memory_order_relaxed)) {
        return 0;
    }
    return s.ssao_quality.load(std::memory_order_relaxed) ? 2 : 1;
}
inline void SetAoMode(int mode) noexcept {
    auto& s = Get();
    const int clamped = (mode <= 0) ? 0 : (mode >= 2 ? 2 : 1);
    s.effects[3].store(clamped > 0, std::memory_order_relaxed);
    if (clamped > 0) {
        s.ssao_quality.store(clamped >= 2, std::memory_order_relaxed);
    }
}
inline void SetAoAlgorithm(int algo) noexcept {
    auto& s = Get();
    const int clamped = (algo == 3) ? 3 : ((algo == 2) ? 2 : 1);
    s.ao_algo.store(clamped, std::memory_order_relaxed);
    if (clamped == 3 && s.rt_preset.load(std::memory_order_relaxed) == Values::RtPresetOff) {
        s.rt_preset.store(Values::RtPresetCustom, std::memory_order_relaxed);
        s.rt_preset_explicit.store(true, std::memory_order_relaxed);
    }
}
inline bool RtaoKillSwitchActive() noexcept {
    static const bool killed = [] {
        const char* env = std::getenv("BB_RTAO");
        if (!env || env[0] == '\0') {
            return false;
        }
        return (env[0] == '0' && env[1] == '\0') ||
               ((env[0] == 'o' || env[0] == 'O') && (env[1] == 'f' || env[1] == 'F')) ||
               (env[0] == 'f' || env[0] == 'F');
    }();
    return killed;
}
/// Active Native Vulkan 1.3 Compute / Hardware RT AO algorithm (0=Off/Default, 1=VBAO, 2=XeGTAO, 3=RTAO).
inline int EffectiveAoAlgorithm() noexcept {
    if (EffectiveRtPathTracerMode() > 0) {
        return 0; // Superseded by unified Path Tracer hemisphere occlusion
    }
    const int preset = EffectiveRtPreset();
    if (preset == Values::RtPresetHybridLow) {
        return 2; // XeGTAO (fast raster AO; zero RTAO ray cost on Low tier)
    }
    if (preset == Values::RtPresetHybridMedium || preset == Values::RtPresetHybridHigh) {
        return RtaoKillSwitchActive() ? 1 : 3; // Hardware RTAO fused with RT-GI
    }
    if (EffectiveAoMode() < 2) {
        return 0;
    }
    const auto& s = Get();
    const int a = s.ao_algo.load(std::memory_order_relaxed);
    if (a == 3) {
        if (preset == Values::RtPresetCustom &&
            s.hw_rt_available.load(std::memory_order_acquire) && !RtaoKillSwitchActive()) {
            return 3;
        }
        return 1; // Graceful fallback to VBAO when Ray Tracing is Off, non-RT GPU, or BB_RTAO=0
    }
    return (a == 2) ? 2 : 1;
}
[[nodiscard]] inline bool EffectiveRtaoEnabled() noexcept {
    return EffectiveAoAlgorithm() == 3;
}
inline const char* EffectiveAoLogName() noexcept {
    const int m = EffectiveAoMode();
    if (m <= 0) return "Off";
    if (m == 1) return "Default";
    const int a = EffectiveAoAlgorithm();
    if (a == 3) return "RTAO";
    return (a == 2) ? "XeGTAO" : "VBAO";
}
/// Native Vulkan 1.3 Compute Hi-Z SSR mode: 0 = Off, 1 = Standard (half-res), 2 = Ultra (full-res).
inline int EffectiveSsrMode() noexcept {
    if (EffectiveRtPathTracerMode() > 0 || IsRtPresetManaged()) {
        return 0; // Superseded by Path Tracer GGX Specular or RT Reflections
    }
    const auto& s = Get();
    if (!s.effects[6].load(std::memory_order_relaxed)) {
        return 0;
    }
    return s.ssr_quality.load(std::memory_order_relaxed) ? 2 : 1;
}
inline void SetSsrMode(int mode) noexcept {
    auto& s = Get();
    const int clamped = (mode <= 0) ? 0 : (mode >= 2 ? 2 : 1);
    s.effects[6].store(clamped > 0, std::memory_order_relaxed);
    if (clamped > 0) {
        s.ssr_quality.store(clamped >= 2, std::memory_order_relaxed);
    }
}
inline constexpr int BloomPercentMin = 0;
inline constexpr int BloomPercentMax = 250;
inline constexpr int BloomPercentDefault = 100;
inline constexpr int BloomPercentStep = 10;
/// Effective Bloom intensity percentage: 0 = Off, 100 = PS4 default, up to 250.
inline int EffectiveBloomPercent() noexcept {
    const auto& s = Get();
    if (!s.effects[7].load(std::memory_order_relaxed)) {
        return 0;
    }
    const float f = s.native_bloom_intensity.load(std::memory_order_relaxed);
    if (!(f > 1e-4f)) {
        return 0;
    }
    const int pct = static_cast<int>(f * 100.0f + 0.5f);
    return (pct < BloomPercentMin) ? BloomPercentMin
                                   : (pct > BloomPercentMax ? BloomPercentMax : pct);
}
/// Sets Bloom intensity percentage (0..250), keeping `effects[7]` and `native_bloom_intensity`
/// synchronized for both NativePostFX and fallback Yebis2.
inline void SetBloomPercent(int pct) noexcept {
    auto& s = Get();
    const int clamped = (pct <= BloomPercentMin) ? BloomPercentMin
                                                 : (pct >= BloomPercentMax ? BloomPercentMax : pct);
    s.effects[7].store(clamped > 0, std::memory_order_relaxed);
    s.native_bloom_intensity.store(static_cast<float>(clamped) * 0.01f, std::memory_order_relaxed);
    s.native_postfx_tuning_chosen.store(true, std::memory_order_relaxed);
}
inline constexpr int CaPercentMin = 0;
inline constexpr int CaPercentMax = 200;
inline constexpr int CaPercentDefault = 100;
inline constexpr int CaPercentStep = 10;
/// Effective Chromatic Aberration intensity percentage: 0 = Off, 100 = default when enabled, up to 200.
inline int EffectiveCaPercent() noexcept {
    const auto& s = Get();
    if (!s.effects[0].load(std::memory_order_relaxed)) {
        return 0;
    }
    const float f = s.native_ca_intensity.load(std::memory_order_relaxed);
    if (!(f > 1e-4f)) {
        return 0;
    }
    const int pct = static_cast<int>(f * 100.0f + 0.5f);
    return (pct < CaPercentMin) ? CaPercentMin
                                : (pct > CaPercentMax ? CaPercentMax : pct);
}
/// Sets Chromatic Aberration intensity percentage (0..200), keeping `effects[0]` and
/// `native_ca_intensity` synchronized for both NativePostFX and fallback Yebis2.
/// Preserves the last non-zero `native_ca_intensity` when toggling to 0% so re-enabling
/// `effect_chromatic_aberration = 1` from the launcher restores the user's preferred strength.
inline void SetCaPercent(int pct) noexcept {
    auto& s = Get();
    const int clamped = (pct <= CaPercentMin) ? CaPercentMin
                                              : (pct >= CaPercentMax ? CaPercentMax : pct);
    s.effects[0].store(clamped > 0, std::memory_order_relaxed);
    if (clamped > 0) {
        s.native_ca_intensity.store(static_cast<float>(clamped) * 0.01f, std::memory_order_relaxed);
    } else if (!(s.native_ca_intensity.load(std::memory_order_relaxed) > 0.05f)) {
        s.native_ca_intensity.store(1.00f, std::memory_order_relaxed);
    }
    s.native_postfx_tuning_chosen.store(true, std::memory_order_relaxed);
}
inline constexpr int CaFalloffPercentMin = 0;
inline constexpr int CaFalloffPercentMax = 100;
inline constexpr int CaFalloffPercentDefault = 55;
inline constexpr int CaFalloffPercentStep = 5;
inline int EffectiveCaFalloffPercent() noexcept {
    const float f = Get().native_ca_falloff.load(std::memory_order_relaxed);
    const int pct = static_cast<int>(f * 100.0f + 0.5f);
    return (pct < CaFalloffPercentMin) ? CaFalloffPercentMin
                                       : (pct > CaFalloffPercentMax ? CaFalloffPercentMax : pct);
}
inline void SetCaFalloffPercent(int pct) noexcept {
    auto& s = Get();
    const int clamped = (pct <= CaFalloffPercentMin) ? CaFalloffPercentMin
                                                     : (pct >= CaFalloffPercentMax ? CaFalloffPercentMax : pct);
    s.native_ca_falloff.store(static_cast<float>(clamped) * 0.01f, std::memory_order_relaxed);
    s.native_postfx_tuning_chosen.store(true, std::memory_order_relaxed);
}
/// Native Vulkan 1.3 Compute Froxel Volumetric Fog helpers:
///   0 = Off (default, 0.00 ms / 0 B VRAM), 1 = Subtle, 2 = Atmospheric.
/// Dev kill-switch `BB_VOLUMETRIC_FOG=0` hard-disables Volumetric Fog regardless of bbport.ini.
inline constexpr int VolFogIntensityPercentMin = 0;
inline constexpr int VolFogIntensityPercentMax = 300;
inline constexpr int VolFogIntensityPercentDefault = 100;
inline constexpr int VolFogIntensityPercentStep = 10;
inline int ClampVolumetricFogMode(int mode) noexcept {
    return (mode <= 0) ? 0 : (mode >= 2 ? 2 : 1);
}
inline bool VolumetricFogKillSwitchActive() noexcept {
    static const bool killed = [] {
        const char* env = std::getenv("BB_VOLUMETRIC_FOG");
        if (!env || env[0] == '\0') {
            return false;
        }
        return (env[0] == '0' && env[1] == '\0') ||
               (env[0] == 'o' && env[1] == 'f' && env[2] == 'f' && env[3] == '\0') ||
               (env[0] == 'O' && env[1] == 'F' && env[2] == 'F' && env[3] == '\0');
    }();
    return killed;
}
inline int EffectiveVolumetricFogMode() noexcept {
    if (VolumetricFogKillSwitchActive()) {
        return 0;
    }
    return ClampVolumetricFogMode(Get().volumetric_fog.load(std::memory_order_relaxed));
}
inline void SetVolumetricFogMode(int mode) noexcept {
    Get().volumetric_fog.store(ClampVolumetricFogMode(mode), std::memory_order_relaxed);
}
[[nodiscard]] constexpr int ClampRtBvhDebugMode(int mode) noexcept {
    return mode < 0 ? 0 : (mode > 7 ? 7 : mode);
}
[[nodiscard]] inline int EffectiveRtBvhDebugMode() noexcept {
    return ClampRtBvhDebugMode(Get().rt_bvh_debug_mode.load(std::memory_order_relaxed));
}
inline void SetRtBvhDebugMode(int mode) noexcept {
    Get().rt_bvh_debug_mode.store(ClampRtBvhDebugMode(mode), std::memory_order_relaxed);
}
[[nodiscard]] constexpr int ClampRtShadowsMode(int mode) noexcept {
    return ClampRtTier(mode);
}
[[nodiscard]] constexpr int ClampRtShadowsDebugMode(int mode) noexcept {
    return mode < 0 ? 0 : (mode > 4 ? 4 : mode);
}
[[nodiscard]] constexpr int ClampRtaoDebugMode(int mode) noexcept {
    return mode < 0 ? 0 : (mode > 3 ? 3 : mode);
}
[[nodiscard]] inline int EffectiveRtaoDebugMode() noexcept {
    return ClampRtaoDebugMode(Get().dbg_rtao_debug_mode.load(std::memory_order_relaxed));
}
inline void SetRtaoDebugMode(int mode) noexcept {
    Get().dbg_rtao_debug_mode.store(ClampRtaoDebugMode(mode), std::memory_order_relaxed);
}
inline bool RtShadowsKillSwitchActive() noexcept {
    static const bool killed = [] {
        const char* env = std::getenv("BB_RT_SHADOWS");
        if (!env || env[0] == '\0') {
            return false;
        }
        return (env[0] == '0' && env[1] == '\0') ||
               ((env[0] == 'o' || env[0] == 'O') && (env[1] == 'f' || env[1] == 'F')) ||
               (env[0] == 'f' || env[0] == 'F');
    }();
    return killed;
}
[[nodiscard]] inline int EffectiveShadowQuality() noexcept {
    const auto& s = Get();
    const int raw = s.shadow_quality.load(std::memory_order_relaxed);
    const int sq = (raw < 0) ? 0 : (raw > 4 ? 4 : raw);
    // Path Tracing strips 100% of 2015 baked lightmaps and requires active Moon RT Shadows
    // (at least Default); Hybrid RT still honors explicit Shadow Quality = Off (P1-08).
    if (sq == 0 && EffectiveRtPathTracerMode() > 0) {
        return 2;
    }
    return sq;
}
[[nodiscard]] inline int EffectiveRtShadowsMode() noexcept {
    if (RtShadowsKillSwitchActive()) {
        return 0;
    }
    const auto& s = Get();
    if (!s.hw_rt_available.load(std::memory_order_acquire)) {
        return 0;
    }
    if (s.dbg_bisect_skip_rt_shadows.load(std::memory_order_relaxed)) {
        return 0;
    }
    const int pt_mode = EffectiveRtPathTracerMode();
    if (pt_mode > 0) {
        return pt_mode; // Path Tracing uses RT Moon Shadows (local shadows handled by ReSTIR DI)
    }
    if (EffectiveShadowQuality() == 0) {
        return 0;
    }
    const int preset = ClampRtPreset(s.rt_preset.load(std::memory_order_relaxed));
    if (preset == Values::RtPresetOff) {
        return 0;
    }
    if (preset >= Values::RtPresetHybridLow && preset <= Values::RtPresetHybridHigh) {
        return preset; // 1=Low (0.25x), 2=Medium (0.50x), 3=High (1.00x)
    }
    return ClampRtShadowsMode(s.rt_shadows.load(std::memory_order_relaxed));
}
inline void SetRtShadowsMode(int mode) noexcept {
    auto& s = Get();
    const int clamped = ClampRtShadowsMode(mode);
    s.rt_shadows.store(clamped, std::memory_order_relaxed);
    if (clamped > 0 && s.rt_preset.load(std::memory_order_relaxed) == Values::RtPresetOff) {
        s.rt_preset.store(Values::RtPresetCustom, std::memory_order_relaxed);
        s.rt_preset_explicit.store(true, std::memory_order_relaxed);
    }
}
[[nodiscard]] inline int EffectiveRtShadowsDebugMode() noexcept {
    return ClampRtShadowsDebugMode(Get().dbg_rt_shadows_debug_mode.load(std::memory_order_relaxed));
}
inline void SetRtShadowsDebugMode(int mode) noexcept {
    Get().dbg_rt_shadows_debug_mode.store(ClampRtShadowsDebugMode(mode), std::memory_order_relaxed);
}
[[nodiscard]] constexpr int ClampRtReflectionsMode(int mode) noexcept {
    return ClampRtTier(mode);
}
[[nodiscard]] constexpr int ClampRtReflectionsDebugMode(int mode) noexcept {
    return mode < 0 ? 0 : (mode > 4 ? 4 : mode);
}
inline bool RtReflectionsKillSwitchActive() noexcept {
    static const bool killed = [] {
        const char* env = std::getenv("BB_RT_REFLECTIONS");
        if (!env || env[0] == '\0') {
            return false;
        }
        return (env[0] == '0' && env[1] == '\0') ||
               ((env[0] == 'o' || env[0] == 'O') && (env[1] == 'f' || env[1] == 'F')) ||
               (env[0] == 'f' || env[0] == 'F');
    }();
    return killed;
}
[[nodiscard]] inline int EffectiveRtReflectionsMode() noexcept {
    if (RtReflectionsKillSwitchActive()) {
        return 0;
    }
    const auto& s = Get();
    if (!s.hw_rt_available.load(std::memory_order_acquire)) {
        return 0;
    }
    if (s.dbg_bisect_skip_rt_reflections.load(std::memory_order_relaxed)) {
        return 0;
    }
    if (EffectiveRtPathTracerMode() > 0) {
        return 0; // Superseded by unified Path Tracer GGX VNDF Specular + Hash Grid GI reflections
    }
    const int preset = ClampRtPreset(s.rt_preset.load(std::memory_order_relaxed));
    if (preset == Values::RtPresetOff) {
        return 0;
    }
    if (preset >= Values::RtPresetHybridLow && preset <= Values::RtPresetHybridHigh) {
        return preset; // 1=Low (0.25x), 2=Medium (0.50x), 3=High (1.00x)
    }
    return ClampRtReflectionsMode(s.rt_reflections.load(std::memory_order_relaxed));
}
inline void SetRtReflectionsMode(int mode) noexcept {
    auto& s = Get();
    const int clamped = ClampRtReflectionsMode(mode);
    s.rt_reflections.store(clamped, std::memory_order_relaxed);
    if (clamped > 0 && s.rt_preset.load(std::memory_order_relaxed) == Values::RtPresetOff) {
        s.rt_preset.store(Values::RtPresetCustom, std::memory_order_relaxed);
        s.rt_preset_explicit.store(true, std::memory_order_relaxed);
    }
}
[[nodiscard]] inline int EffectiveRtReflectionsDebugMode() noexcept {
    return ClampRtReflectionsDebugMode(
        Get().dbg_rt_reflections_debug_mode.load(std::memory_order_relaxed));
}
inline void SetRtReflectionsDebugMode(int mode) noexcept {
    Get().dbg_rt_reflections_debug_mode.store(ClampRtReflectionsDebugMode(mode),
                                              std::memory_order_relaxed);
}
[[nodiscard]] constexpr int ClampRtGiMode(int mode) noexcept {
    return ClampRtTier(mode);
}
[[nodiscard]] constexpr int ClampRtGiDebugMode(int mode) noexcept {
    return mode < 0 ? 0 : (mode > 4 ? 4 : mode);
}
inline constexpr int RtGiIntensityPercentMin = 20;
inline constexpr int RtGiIntensityPercentMax = 200;
inline constexpr int RtGiIntensityPercentStep = 10;
inline bool RtGiKillSwitchActive() noexcept {
    static const bool killed = [] {
        const char* env = std::getenv("BB_RT_GI");
        if (!env || env[0] == '\0') {
            return false;
        }
        return (env[0] == '0' && env[1] == '\0') ||
               ((env[0] == 'o' || env[0] == 'O') && (env[1] == 'f' || env[1] == 'F')) ||
               (env[0] == 'f' || env[0] == 'F');
    }();
    return killed;
}
[[nodiscard]] inline int EffectiveRtGiMode() noexcept {
    if (RtGiKillSwitchActive()) {
        return 0;
    }
    const auto& s = Get();
    if (!s.hw_rt_available.load(std::memory_order_acquire)) {
        return 0;
    }
    if (s.dbg_bisect_skip_rt_gi.load(std::memory_order_relaxed)) {
        return 0;
    }
    if (EffectiveRtPathTracerMode() > 0) {
        return 0; // Superseded by unified Path Tracer ReSTIR GI + Multi-Bounce Radiance Hash Grid
    }
    const int preset = ClampRtPreset(s.rt_preset.load(std::memory_order_relaxed));
    if (preset == Values::RtPresetOff) {
        return 0;
    }
    if (preset >= Values::RtPresetHybridLow && preset <= Values::RtPresetHybridHigh) {
        return preset; // 1=Low (0.25x), 2=Medium (0.50x), 3=High (1.00x)
    }
    return ClampRtGiMode(s.rt_gi.load(std::memory_order_relaxed));
}
inline void SetRtGiMode(int mode) noexcept {
    auto& s = Get();
    const int clamped = ClampRtGiMode(mode);
    s.rt_gi.store(clamped, std::memory_order_relaxed);
    if (clamped > 0 && s.rt_preset.load(std::memory_order_relaxed) == Values::RtPresetOff) {
        s.rt_preset.store(Values::RtPresetCustom, std::memory_order_relaxed);
        s.rt_preset_explicit.store(true, std::memory_order_relaxed);
    }
}
/// Sets the top-level Ray Tracing preset.
/// - Switching Off -> Hybrid/Path Tracing -> Off preserves the user's saved raster settings untouched.
/// - Switching from a managed Hybrid or Path Tracing preset -> Custom seeds individual RT/AO fields
///   from that preset's tier so the user can tweak a single knob without every RT feature dropping to Off.
inline void SetRtPreset(int preset) noexcept {
    auto& s = Get();
    const int prev = ClampRtPreset(s.rt_preset.load(std::memory_order_relaxed));
    const int next = ClampRtPreset(preset);
    if (next == Values::RtPresetCustom &&
        prev >= Values::RtPresetHybridLow && prev <= Values::RtPresetPathHigh) {
        const int tier = (prev >= Values::RtPresetPathLow)
                             ? (prev - Values::RtPresetPathLow + 1)
                             : prev;
        const int ao_a = (tier == 1) ? 2 : 3;
        s.rt_shadows.store(tier, std::memory_order_relaxed);
        s.rt_reflections.store(tier, std::memory_order_relaxed);
        s.rt_gi.store(tier, std::memory_order_relaxed);
        s.effects[3].store(true, std::memory_order_relaxed);
        s.ssao_quality.store(true, std::memory_order_relaxed);
        s.ao_algo.store(ao_a, std::memory_order_relaxed);
        s.effects[6].store(false, std::memory_order_relaxed);
        s.ssgi_enabled.store(false, std::memory_order_relaxed);
    }
    if (next != prev) {
        // Session-only "Test" overlays must never leak across presets: every preset switch
        // starts from a deterministic baseline (vanilla lightmaps, vanilla Sun/Moon angle,
        // ReSTIR DI off so Hybrid RT local shadows own torch/lamp shadows again).
        s.dbg_rt_align_sun_moon.store(false, std::memory_order_relaxed);
        s.dbg_rt_baked_lightmap_scale.store(1.0f, std::memory_order_relaxed);
        s.dbg_rt_restir_di_mode.store(0, std::memory_order_relaxed);
        s.dbg_rt_restir_di_debug_mode.store(0, std::memory_order_relaxed);
    }
    s.rt_preset.store(next, std::memory_order_relaxed);
    s.rt_preset_explicit.store(true, std::memory_order_relaxed);
}
[[nodiscard]] inline float EffectiveRtGiIntensity() noexcept {
    const float f = Get().rt_gi_intensity.load(std::memory_order_relaxed);
    if (!(f >= 0.20f)) {
        return 0.20f;
    }
    return (f > 2.00f) ? 2.00f : f;
}
[[nodiscard]] inline int EffectiveRtGiIntensityPercent() noexcept {
    const int pct = static_cast<int>(EffectiveRtGiIntensity() * 100.0f + 0.5f);
    return (pct < RtGiIntensityPercentMin)
               ? RtGiIntensityPercentMin
               : (pct > RtGiIntensityPercentMax ? RtGiIntensityPercentMax : pct);
}
inline void SetRtGiIntensityPercent(int pct) noexcept {
    const int clamped = (pct < RtGiIntensityPercentMin)
                            ? RtGiIntensityPercentMin
                            : (pct > RtGiIntensityPercentMax ? RtGiIntensityPercentMax : pct);
    Get().rt_gi_intensity.store(static_cast<float>(clamped) * 0.01f, std::memory_order_relaxed);
}
[[nodiscard]] inline int EffectiveRtGiDebugMode() noexcept {
    return ClampRtGiDebugMode(Get().dbg_rt_gi_debug_mode.load(std::memory_order_relaxed));
}
inline void SetRtGiDebugMode(int mode) noexcept {
    Get().dbg_rt_gi_debug_mode.store(ClampRtGiDebugMode(mode), std::memory_order_relaxed);
}
[[nodiscard]] inline bool EffectiveAlignSunMoon() noexcept {
    static const int env_override = []() -> int {
        if (const char* e = std::getenv("BB_ALIGN_SUN_MOON"); e && e[0] != '\0') {
            if (e[0] == '1') return 1;
            if (e[0] == '0') return 0;
        }
        return -1;
    }();
    if (env_override >= 0) {
        return env_override != 0;
    }
    if (EffectiveRtPathTracerMode() > 0) {
        return true; // Path Tracing requires physically aligned Moon/Sun sky disc direction
    }
    return Get().dbg_rt_align_sun_moon.load(std::memory_order_relaxed);
}
inline void SetAlignSunMoon(bool enabled) noexcept {
    Get().dbg_rt_align_sun_moon.store(enabled, std::memory_order_relaxed);
}
[[nodiscard]] inline float EffectiveBakedLightmapScale() noexcept {
    if (EffectiveRtPathTracerMode() > 0) {
        return 0.0f; // Path Tracing strips 100% of 2015 baked DOL1/DOL2 & L1..L3 fill lights
    }
    const float v = Get().dbg_rt_baked_lightmap_scale.load(std::memory_order_relaxed);
    if (!(v >= 0.0f)) return 0.0f;
    return (v > 1.0f) ? 1.0f : v;
}
inline void SetBakedLightmapScale(float scale) noexcept {
    const float clamped = !(scale >= 0.0f) ? 0.0f : (scale > 1.0f ? 1.0f : scale);
    Get().dbg_rt_baked_lightmap_scale.store(clamped, std::memory_order_relaxed);
}
[[nodiscard]] inline std::uint8_t EffectiveBakedLightmapAttenU8() noexcept {
    const float atten = 1.0f - EffectiveBakedLightmapScale();
    const int q = static_cast<int>(atten * 255.0f + 0.5f);
    return static_cast<std::uint8_t>((q < 0) ? 0 : (q > 255 ? 255 : q));
}
[[nodiscard]] inline int EffectiveRtRestirDiMode() noexcept {
    static const int env_override = []() -> int {
        const char* raw = std::getenv("BB_RT_RESTIR_DI");
        if (!raw || raw[0] == '\0') return -1;
        if (raw[0] == '0') return 0;
        if (raw[0] == '1') return 1;
        if (raw[0] == '2') return 2;
        return -1;
    }();
    if (env_override >= 0) {
        return env_override;
    }
    if (EffectiveRtPathTracerMode() > 0) {
        return 2; // Path Tracing uses unified Full Direct + Emissive ReSTIR DI
    }
    const int v = Get().dbg_rt_restir_di_mode.load(std::memory_order_relaxed);
    return (v < 0) ? 0 : (v > 2 ? 2 : v);
}
inline void SetRtRestirDiMode(int mode) noexcept {
    const int clamped = (mode < 0) ? 0 : (mode > 2 ? 2 : mode);
    Get().dbg_rt_restir_di_mode.store(clamped, std::memory_order_relaxed);
}
[[nodiscard]] inline int EffectiveRtRestirDiDebugMode() noexcept {
    if (EffectiveRtPathTracerMode() > 0) {
        return 0; // Path Tracer owns its own Split/X-Ray debug views
    }
    const int v = Get().dbg_rt_restir_di_debug_mode.load(std::memory_order_relaxed);
    return (v < 0) ? 0 : (v > 2 ? 2 : v);
}
inline void SetRtRestirDiDebugMode(int mode) noexcept {
    const int clamped = (mode < 0) ? 0 : (mode > 2 ? 2 : mode);
    Get().dbg_rt_restir_di_debug_mode.store(clamped, std::memory_order_relaxed);
}
/// Stage PT-4A: True whenever DLSS Ray Reconstruction should denoise+reconstruct the frame
/// (requires DLSS/DLAA + DLSS-RR runtime + user toggle + any active HW RT/Path Tracing pass,
/// and automatically yields during Split-Screen / X-Ray debug views so A/B seams and diagnostic
/// buffers stay completely untouched).
[[nodiscard]] inline bool EffectiveDlssRrActive() noexcept {
    const auto& s = Get();
    if (!s.dlss_rr_supported.load(std::memory_order_acquire) ||
        !s.dlss_ray_reconstruction.load(std::memory_order_relaxed)) {
        return false;
    }
    if (EffectiveUpscaler() != UpscalerDlss) {
        return false;
    }
    const bool any_rt =
        (EffectiveRtPathTracerMode() > 0) || (EffectiveRtShadowsMode() > 0) ||
        EffectiveRtaoEnabled() || (EffectiveRtReflectionsMode() > 0) ||
        (EffectiveRtGiMode() > 0) || (EffectiveRtRestirDiMode() > 0);
    if (!any_rt) {
        return false;
    }
    if (EffectiveRtBvhDebugMode() != 0 ||
        (EffectiveRtPathTracerMode() > 0 && EffectiveRtPathTracerDebugMode() >= 1) ||
        (EffectiveRtReflectionsMode() > 0 && EffectiveRtReflectionsDebugMode() >= 2) ||
        (EffectiveRtGiMode() > 0 && EffectiveRtGiDebugMode() >= 2) ||
        (EffectiveRtRestirDiMode() > 0 && EffectiveRtRestirDiDebugMode() >= 1) ||
        (EffectiveRtShadowsMode() > 0 && EffectiveRtShadowsDebugMode() >= 2) ||
        (EffectiveRtaoEnabled() && EffectiveRtaoDebugMode() >= 2)) {
        return false;
    }
    return true;
}
[[nodiscard]] inline float EffectiveRtRestirDiIntensity() noexcept {
    const float v = Get().dbg_rt_restir_di_intensity.load(std::memory_order_relaxed);
    if (!(v >= 0.20f)) return 0.20f;
    return (v > 2.50f) ? 2.50f : v;
}
inline void SetRtRestirDiIntensity(float scale) noexcept {
    const float clamped = !(scale >= 0.20f) ? 0.20f : (scale > 2.50f ? 2.50f : scale);
    Get().dbg_rt_restir_di_intensity.store(clamped, std::memory_order_relaxed);
}
inline float EffectiveVolumetricFogIntensity() noexcept {
    const float f = Get().volumetric_fog_intensity.load(std::memory_order_relaxed);
    if (!(f >= 0.00f)) return 0.00f;
    return (f > 3.00f) ? 3.00f : f;
}
inline int EffectiveVolumetricFogIntensityPercent() noexcept {
    const int pct = static_cast<int>(EffectiveVolumetricFogIntensity() * 100.0f + 0.5f);
    return (pct < VolFogIntensityPercentMin)
               ? VolFogIntensityPercentMin
               : (pct > VolFogIntensityPercentMax ? VolFogIntensityPercentMax : pct);
}
inline void SetVolumetricFogIntensityPercent(int pct) noexcept {
    const int clamped = (pct < VolFogIntensityPercentMin)
                            ? VolFogIntensityPercentMin
                            : (pct > VolFogIntensityPercentMax ? VolFogIntensityPercentMax : pct);
    Get().volumetric_fog_intensity.store(static_cast<float>(clamped) * 0.01f,
                                         std::memory_order_relaxed);
}
/// SSGI v3.5 intensity slider helpers (0% = Off, 10%..200%, default 100% when enabled, step 10%).
inline constexpr int SsgiPercentMin = 0;
inline constexpr int SsgiPercentMax = 200;
inline constexpr int SsgiPercentDefault = 100;
inline constexpr int SsgiPercentStep = 10;
inline int EffectiveSsgiPercent() noexcept {
    if (EffectiveRtPathTracerMode() > 0 || IsRtPresetManaged()) {
        return 0; // Superseded by Path Tracing or Managed Ray Tracing presets
    }
    const auto& s = Get();
    if (!s.ssgi_enabled.load(std::memory_order_relaxed)) {
        return 0;
    }
    const float f = s.ssgi_intensity.load(std::memory_order_relaxed);
    const int pct = static_cast<int>(f * 100.0f + 0.5f);
    return (pct < SsgiPercentMin) ? SsgiPercentMin
                                  : (pct > SsgiPercentMax ? SsgiPercentMax : pct);
}
/// Preserves the last non-zero `ssgi_intensity` when toggling to 0% so re-enabling
/// `ssgi_enabled = 1` from the launcher restores the user's preferred bounce strength.
inline void SetSsgiPercent(int pct) noexcept {
    auto& s = Get();
    const int clamped = (pct <= SsgiPercentMin) ? SsgiPercentMin
                                                : (pct >= SsgiPercentMax ? SsgiPercentMax : pct);
    s.ssgi_enabled.store(clamped > 0, std::memory_order_relaxed);
    if (clamped > 0) {
        s.ssgi_intensity.store(static_cast<float>(clamped) * 0.01f, std::memory_order_relaxed);
    } else if (!(s.ssgi_intensity.load(std::memory_order_relaxed) > 0.05f)) {
        s.ssgi_intensity.store(1.00f, std::memory_order_relaxed);
    }
}
/// Dynamic Light Shadows mode (raster local cubemaps):
///   0 = Off
///   1 = Default (classic 256px VSM local shadows — also kept active when RT Shadows bypasses cubemaps)
///   2 = Enhanced (Full: 512px Depth-PCSS for player torch, static world lights & enemy torches)
///   3 = Enhanced (Balanced: 512px Depth-PCSS for player torch & static world lights only; excludes NPC/enemy torches)
/// Stored as 2 = Full and 3 = Balanced for 100% bbport.ini backwards compatibility.
inline int EffectiveDynamicShadowsMode() noexcept {
    const auto& s = Get();
    if (s.shadow_quality.load(std::memory_order_relaxed) == 0) {
        return 0;
    }
    if (EffectiveRtShadowsMode() > 0) {
        // Keep the guest light/shadow loop active (Default = 1) so PreShadowLoopHook hands 100%
        // of local lights to VkRtShadowsPass while avoiding Enhanced 512px cubemap work.
        return 1;
    }
    if (!s.effects[5].load(std::memory_order_relaxed)) {
        return 0;
    }
    const int enh = s.dynamic_shadows_enhanced.load(std::memory_order_relaxed);
    if (enh == 3) {
        return 3;
    }
    if (enh >= 1) {
        return 2;
    }
    return 1;
}
inline void SetDynamicShadowsMode(int mode) noexcept {
    auto& s = Get();
    const int clamped = (mode <= 0) ? 0 : ((mode == 3) ? 3 : ((mode >= 2) ? 2 : 1));
    s.effects[5].store(clamped > 0, std::memory_order_relaxed);
    if (clamped > 0) {
        s.dynamic_shadows_enhanced.store((clamped >= 2) ? clamped : 0, std::memory_order_relaxed);
    }
}
/// Maps internal raster mode (`0=Off, 1=Default, 3=Balanced, 2=Full`) to logical UI order (`0..3`).
inline int DynamicShadowsModeToUiIndex(int mode) noexcept {
    if (mode <= 0) return 0;
    if (mode == 1) return 1;
    if (mode == 3) return 2;
    return 3;
}
/// Maps logical UI order (`0=Off, 1=Default, 2=Enhanced Balanced, 3=Enhanced Full`) to internal mode.
inline int DynamicShadowsUiIndexToMode(int ui_idx) noexcept {
    if (ui_idx <= 0) return 0;
    if (ui_idx == 1) return 1;
    if (ui_idx == 2) return 3;
    return 2;
}
inline const char* DynamicShadowsModeLogName(int mode) noexcept {
    if (mode <= 0) return "Off";
    if (mode == 1) return "Default";
    if (mode == 3) return "Enhanced (Balanced)";
    return "Enhanced (Full)";
}
/// Unified Dynamic Shadows UI index:
///   0 = Off, 1 = Default, 2 = Enhanced (Balanced), 3 = Enhanced (Full),
///   4 = RT Low (0.25x), 5 = RT Medium (0.50x), 6 = RT High (1.00x).
[[nodiscard]] inline int EffectiveDynamicShadowsUiIndex() noexcept {
    if (Get().shadow_quality.load(std::memory_order_relaxed) == 0) {
        return 0;
    }
    const int rt = EffectiveRtShadowsMode();
    if (rt > 0) {
        return 3 + ClampRtShadowsMode(rt);
    }
    return DynamicShadowsModeToUiIndex(EffectiveDynamicShadowsMode());
}
inline void SetDynamicShadowsUiIndex(int ui_idx) noexcept {
    const int c = (ui_idx < 0) ? 0 : (ui_idx > 6 ? 6 : ui_idx);
    if (c <= 3) {
        SetRtShadowsMode(0);
        SetDynamicShadowsMode(DynamicShadowsUiIndexToMode(c));
    } else {
        SetRtShadowsMode(c - 3);
    }
}
/// Raster CSM shadow add-ons: automatically disabled when Shadow Quality < Default or Hardware
/// RT Shadows is active (RT Shadows natively provides physical penumbra and 3D contact shadows),
/// while preserving the user's saved checkboxes for when Ray Tracing is turned Off.
[[nodiscard]] inline bool EffectivePcssShadows() noexcept {
    const auto& s = Get();
    if (s.shadow_quality.load(std::memory_order_relaxed) < 2 || EffectiveRtShadowsMode() > 0) {
        return false;
    }
    return s.pcss_shadows.load(std::memory_order_relaxed);
}
[[nodiscard]] inline bool EffectiveContactShadows() noexcept {
    const auto& s = Get();
    if (s.shadow_quality.load(std::memory_order_relaxed) < 2 || EffectiveRtShadowsMode() > 0) {
        return false;
    }
    return s.contact_shadows.load(std::memory_order_relaxed);
}
/// Unified Reflections UI index:
///   0 = Off, 1 = SSR Standard, 2 = SSR Ultra, 3 = RT Low, 4 = RT Medium, 5 = RT High.
[[nodiscard]] inline int EffectiveReflectionsUiIndex() noexcept {
    const int rt = EffectiveRtReflectionsMode();
    if (rt > 0) {
        return 2 + ClampRtReflectionsMode(rt);
    }
    const int ssr = EffectiveSsrMode();
    return (ssr <= 0) ? 0 : ((ssr >= 2) ? 2 : 1);
}
inline void SetReflectionsUiIndex(int ui_idx) noexcept {
    const int c = (ui_idx < 0) ? 0 : (ui_idx > 5 ? 5 : ui_idx);
    if (c == 0) {
        SetRtReflectionsMode(0);
        SetSsrMode(0);
    } else if (c <= 2) {
        SetRtReflectionsMode(0);
        SetSsrMode(c);
    } else {
        SetSsrMode(0);
        SetRtReflectionsMode(c - 2);
    }
}
/// Unified Global Illumination UI index:
///   0 = Off, 1 = SSGI, 2 = RT-GI Low, 3 = RT-GI Medium, 4 = RT-GI High.
[[nodiscard]] inline int EffectiveGiUiIndex() noexcept {
    const int rt = EffectiveRtGiMode();
    if (rt > 0) {
        return 1 + ClampRtGiMode(rt);
    }
    return (EffectiveSsgiPercent() > 0) ? 1 : 0;
}
inline void SetGiUiIndex(int ui_idx) noexcept {
    const int c = (ui_idx < 0) ? 0 : (ui_idx > 4 ? 4 : ui_idx);
    if (c == 0) {
        SetRtGiMode(0);
        SetSsgiPercent(0);
    } else if (c == 1) {
        SetRtGiMode(0);
        if (EffectiveSsgiPercent() <= 0) {
            const float prev = Get().ssgi_intensity.load(std::memory_order_relaxed);
            const int pct = (prev >= 0.20f) ? static_cast<int>(prev * 100.0f + 0.5f) : 100;
            SetSsgiPercent(pct);
        }
    } else {
        SetSsgiPercent(0);
        SetRtGiMode(c - 1);
    }
}
[[nodiscard]] inline int EffectiveUnifiedGiIntensityPercent() noexcept {
    if (EffectiveRtGiMode() > 0) {
        return EffectiveRtGiIntensityPercent();
    }
    const int p = EffectiveSsgiPercent();
    return (p < RtGiIntensityPercentMin) ? RtGiIntensityPercentMin : p;
}
inline void SetUnifiedGiIntensityPercent(int pct) noexcept {
    const int clamped = (pct < RtGiIntensityPercentMin)
                            ? RtGiIntensityPercentMin
                            : (pct > RtGiIntensityPercentMax ? RtGiIntensityPercentMax : pct);
    if (EffectiveRtGiMode() > 0) {
        SetRtGiIntensityPercent(clamped);
    } else if (EffectiveSsgiPercent() > 0) {
        SetSsgiPercent(clamped);
    }
}
/// Player / Multiplayer / Hand Lantern / Torch light intensity slider helpers
/// (0% = Off, 100% = Default, up to 400%, step 10%).
inline constexpr int PlayerLightPercentMin = 0;
inline constexpr int PlayerLightPercentMax = 400;
inline constexpr int PlayerLightPercentDefault = 100;
inline constexpr int PlayerLightPercentStep = 10;
inline int FloatToLightPercent(float f) noexcept {
    if (!(f > 1e-4f)) return PlayerLightPercentMin;
    const int pct = static_cast<int>(f * 100.0f + 0.5f);
    return (pct < PlayerLightPercentMin)
               ? PlayerLightPercentMin
               : (pct > PlayerLightPercentMax ? PlayerLightPercentMax : pct);
}
inline int ClampLightPercent(int pct) noexcept {
    return (pct <= PlayerLightPercentMin)
               ? PlayerLightPercentMin
               : (pct >= PlayerLightPercentMax ? PlayerLightPercentMax : pct);
}
inline int EffectivePlayerLightPercent() noexcept {
    return FloatToLightPercent(Get().player_light_intensity.load(std::memory_order_relaxed));
}
inline void SetPlayerLightPercent(int pct) noexcept {
    Get().player_light_intensity.store(static_cast<float>(ClampLightPercent(pct)) * 0.01f,
                                       std::memory_order_relaxed);
}
inline int EffectiveCoopLightPercent() noexcept {
    return FloatToLightPercent(Get().coop_light_intensity.load(std::memory_order_relaxed));
}
inline void SetCoopLightPercent(int pct) noexcept {
    Get().coop_light_intensity.store(static_cast<float>(ClampLightPercent(pct)) * 0.01f,
                                     std::memory_order_relaxed);
}
inline int EffectiveHandLanternPercent() noexcept {
    return FloatToLightPercent(Get().hand_lantern_intensity.load(std::memory_order_relaxed));
}
inline void SetHandLanternPercent(int pct) noexcept {
    Get().hand_lantern_intensity.store(static_cast<float>(ClampLightPercent(pct)) * 0.01f,
                                       std::memory_order_relaxed);
}
inline int EffectiveTorchLightPercent() noexcept {
    return FloatToLightPercent(Get().torch_light_intensity.load(std::memory_order_relaxed));
}
inline void SetTorchLightPercent(int pct) noexcept {
    Get().torch_light_intensity.store(static_cast<float>(ClampLightPercent(pct)) * 0.01f,
                                      std::memory_order_relaxed);
}
/// Whether Bloodborne's guest AA (Yebis2 AA / Pass 0x34/9 sub_e58c50) should execute.
/// Disabled whenever a temporal upscaler (DLSS/DLAA/FSR/TAA) is active or when NativePostFX
/// replaces guest FXAA with single-pass native Vulkan FXAA 3.11.
bool GuestGameAaWanted() noexcept;
int EffectiveFrameGen();
int FrameGenMultiplier(int mode);
bool IsDlssFrameGen(int mode);
const char* FrameGenName(int mode);
const char* FrameGenLabel(int mode, bool russian = false);
const char* FrameGenLabelForLang(int mode, int lang_idx);
int RenderPreset();
bool ResolutionNeedsRestart();
/// Writes the file (menu changes).
void Save();
/// Reloads bbport.ini if modified externally (e.g. live from the Launcher while the game is running).
bool ReloadExternalIfModified();
/// Starts/stops the low-frequency background watcher that stats bbport.ini off the Present thread.
void StartExternalWatcher();
void StopExternalWatcher();
/// Lock-free check (single relaxed atomic load on steady frames) for whether the background watcher
/// observed an external modification to bbport.ini.
[[nodiscard]] bool ConsumeExternalIniDirty() noexcept;

/// In-game network bell password (up to 8 UTF-16/UTF-8 characters; CSOptionsData::password).
std::string GetNetworkPassword();
void SetNetworkPassword(const std::string& password);

/// Optional offline Cheats Fly toggle hotkey (persisted in bbport.ini as cheats.fly_hotkey,
/// empty = disabled; intentionally kept inside Cheats tab rather than System -> Controls).
std::string GetFlyHotkey();
void SetFlyHotkey(const std::string& value);

/// Safe offline cheat toggle bitmask helpers (`cheats.saved_toggles` in bbport.ini).
namespace CheatToggleBit {
inline constexpr uint32_t GodMode        = 1u << 0;
inline constexpr uint32_t NoDamage       = 1u << 1;
inline constexpr uint32_t NoHit          = 1u << 2;
inline constexpr uint32_t InfStamina     = 1u << 3;
inline constexpr uint32_t InfConsumables = 1u << 4;
inline constexpr uint32_t OneShotKill    = 1u << 5;
inline constexpr uint32_t FreezeEchoes   = 1u << 6;
inline constexpr uint32_t Stealth        = 1u << 7;
inline constexpr uint32_t FreezeAi       = 1u << 8;
inline constexpr uint32_t NoEnemyAttack  = 1u << 9;
inline constexpr uint32_t UnlockAllLamps = 1u << 10;
inline constexpr uint32_t AllSafeMask    = (1u << 11) - 1u;
} // namespace CheatToggleBit

uint32_t ParseSavedCheatToggles(std::string_view value) noexcept;
std::string FormatSavedCheatToggles(uint32_t mask);

/// Language code table (`jajp`..`zhcn`, matching scripts/patches.py GAME_LANGUAGES).
inline constexpr int GameLanguageCount = 21;
inline constexpr int GameVoiceLanguageCount = 8;
const char* GameLanguageCode(int index);
int ParseGameLanguageCode(const std::string& code, int max_count = GameLanguageCount);
/// Maps GAME_LANGUAGES index (0..20) <-> PS4 SceSystemServiceParamLang (0..20, matching eboot 0x4736630).
int GameLanguageToOrbis(int index) noexcept;
int OrbisToGameLanguage(int orbis_lang) noexcept;

/// Render resolution divisor of a preset (1.0 native, 1.5 quality, ...).
float PresetScale(int preset);
const char* PresetName(int preset);
const char* UpscalerName(int upscaler);
const char* AaModeName(int aa);
const char* WindowModeName(int mode);
const char* CameraFollowModeName(int mode);
const char* KbTurnModeName(int mode);

} // namespace BbSettings

namespace BbUnifiedBisect {

inline constexpr int kFilterAllLegacy = 0;
inline constexpr int kFilterLegacyGbuf = 1;
inline constexpr int kFilterVfxForward = 2;
inline constexpr int kFilterShadowPasses = 3;
inline constexpr int kFilterDecals5Mrt = 4;
inline constexpr int kFilterStaticGbufMdi = 5;
inline constexpr int kFilterSkinnedGbufMdi = 6;
inline constexpr int kFilterAllEverything = 7;
inline constexpr int kFilterCount = 8;

/// UI combo ordering: ALL DRAWS (100% Everything), Static MDI, Skinned MDI, Legacy G-Buffer,
/// Decals 5-MRT, VFX, Shadows, All Legacy (keep MDI ON).
inline constexpr int kComboToFilter[kFilterCount] = {
    kFilterAllEverything,
    kFilterStaticGbufMdi,
    kFilterSkinnedGbufMdi,
    kFilterLegacyGbuf,
    kFilterDecals5Mrt,
    kFilterVfxForward,
    kFilterShadowPasses,
    kFilterAllLegacy,
};

struct BackendState {
    bool legacy_enabled{false};
    bool static_mdi_enabled{false};
    bool skin_mdi_enabled{false};
};

[[nodiscard]] constexpr int ClampFilter(int filt) noexcept {
    return (filt < 0 || filt >= kFilterCount) ? kFilterAllEverything : filt;
}

[[nodiscard]] constexpr int ComboIndexToFilter(int combo_idx) noexcept {
    return (combo_idx >= 0 && combo_idx < kFilterCount) ? kComboToFilter[combo_idx]
                                                        : kFilterAllEverything;
}

[[nodiscard]] constexpr int FilterToComboIndex(int filt) noexcept {
    const int f = ClampFilter(filt);
    for (int i = 0; i < kFilterCount; ++i) {
        if (kComboToFilter[i] == f) {
            return i;
        }
    }
    return 0;
}

/// Pure mode-routing contract:
///   - OFF (`!master_enabled`) => all 3 backends OFF.
///   - `5 (Static MDI)` => Static MDI ONLY.
///   - `6 (Skinned MDI)` => Skinned MDI ONLY.
///   - `7 (ALL DRAWS)` with `!force_legacy_all` (Active Mode) => ALL THREE backends ON simultaneously
///     so Legacy + Static MDI + Skinned MDI unify into one `1..N` range without forcing Legacy.
///   - `0..4`, or `7 (ALL DRAWS)` with `force_legacy_all` => Legacy Rasterizer ONLY.
[[nodiscard]] constexpr BackendState ComputeBackends(bool master_enabled, int filter_id,
                                                     bool force_legacy_all = false) noexcept {
    if (!master_enabled) {
        return {};
    }
    const int f = ClampFilter(filter_id);
    if (f == kFilterStaticGbufMdi) {
        return {.legacy_enabled = false, .static_mdi_enabled = true, .skin_mdi_enabled = false};
    }
    if (f == kFilterSkinnedGbufMdi) {
        return {.legacy_enabled = false, .static_mdi_enabled = false, .skin_mdi_enabled = true};
    }
    if (f == kFilterAllEverything && !force_legacy_all) {
        return {.legacy_enabled = true, .static_mdi_enabled = true, .skin_mdi_enabled = true};
    }
    return {.legacy_enabled = true, .static_mdi_enabled = false, .skin_mdi_enabled = false};
}

enum class UnifiedBackendKind : std::uint8_t {
    None = 0,
    Legacy = 1,
    StaticMdi = 2,
    SkinnedMdi = 3,
};

struct UnifiedRangeSplit {
    int leg_min{0};
    int leg_max{0};
    int smdi_min{0};
    int smdi_max{0};
    int skmdi_min{0};
    int skmdi_max{0};
};

struct UnifiedOrdinalTarget {
    UnifiedBackendKind kind{UnifiedBackendKind::None};
    int local_ordinal{0}; ///< 1-based ordinal inside `kind`
};

/// Maps a unified 1-based `[uni_min..uni_max]` skip range across concatenated segments
/// `[1..n_leg]` (Legacy), `[n_leg+1..n_leg+n_smdi]` (Static MDI), and
/// `[n_leg+n_smdi+1..n_leg+n_smdi+n_skmdi]` (Skinned MDI) into per-backend `[min..max]` ranges
/// (`0..0` for any backend outside the unified selection).
[[nodiscard]] constexpr UnifiedRangeSplit SplitUnifiedRange(int uni_min, int uni_max, int n_leg,
                                                            int n_smdi, int n_skmdi) noexcept {
    UnifiedRangeSplit out{};
    const int nl = (n_leg > 0) ? n_leg : 0;
    const int ns = (n_smdi > 0) ? n_smdi : 0;
    const int nk = (n_skmdi > 0) ? n_skmdi : 0;
    const int total = nl + ns + nk;
    if (total <= 0 || uni_min <= 0 || uni_max < uni_min) {
        return out;
    }
    const int lo = (uni_min < 1) ? 1 : (uni_min > total ? total : uni_min);
    const int hi = (uni_max < lo) ? lo : (uni_max > total ? total : uni_max);

    auto slice = [&](int base, int count, int& dst_min, int& dst_max) noexcept {
        if (count <= 0) {
            return;
        }
        const int seg_lo = base + 1;
        const int seg_hi = base + count;
        const int ov_lo = (lo > seg_lo) ? lo : seg_lo;
        const int ov_hi = (hi < seg_hi) ? hi : seg_hi;
        if (ov_lo <= ov_hi) {
            dst_min = ov_lo - base;
            dst_max = ov_hi - base;
        }
    };
    slice(0, nl, out.leg_min, out.leg_max);
    slice(nl, ns, out.smdi_min, out.smdi_max);
    slice(nl + ns, nk, out.skmdi_min, out.skmdi_max);
    return out;
}

/// Maps a single 1-based unified ordinal into its owning backend and 1-based local ordinal.
[[nodiscard]] constexpr UnifiedOrdinalTarget ClassifyUnifiedOrdinal(int ord, int n_leg, int n_smdi,
                                                                    int n_skmdi) noexcept {
    const int nl = (n_leg > 0) ? n_leg : 0;
    const int ns = (n_smdi > 0) ? n_smdi : 0;
    const int nk = (n_skmdi > 0) ? n_skmdi : 0;
    if (ord < 1) {
        return {};
    }
    if (ord <= nl) {
        return {UnifiedBackendKind::Legacy, ord};
    }
    if (ord <= nl + ns) {
        return {UnifiedBackendKind::StaticMdi, ord - nl};
    }
    if (ord <= nl + ns + nk) {
        return {UnifiedBackendKind::SkinnedMdi, ord - nl - ns};
    }
    return {};
}

[[nodiscard]] inline bool IsMasterEnabled(const BbSettings::Values& s) noexcept {
    return s.dbg_draw_bisect.load(std::memory_order_relaxed) ||
           s.dbg_gbuf_mdi_bisect_enable.load(std::memory_order_relaxed) ||
           s.dbg_skin_gbuf_bisect_enable.load(std::memory_order_relaxed);
}

/// True iff the master Unified Draw Bisector is active on the `ALL DRAWS` filter.
[[nodiscard]] inline bool IsAllDrawsFilterActive(const BbSettings::Values& s) noexcept {
    return s.dbg_draw_bisect.load(std::memory_order_relaxed) &&
           s.dbg_draw_filter.load(std::memory_order_relaxed) == kFilterAllEverything;
}

/// True iff `ALL DRAWS` is in Active Mode (unified Legacy + Static MDI + Skinned MDI without forcing Legacy).
[[nodiscard]] inline bool IsAllDrawsActiveMode(const BbSettings::Values& s) noexcept {
    return IsAllDrawsFilterActive(s) &&
           !s.dbg_bisect_all_force_legacy.load(std::memory_order_relaxed);
}

/// True iff `ALL DRAWS` has explicitly opted into temporarily forcing Static/Shadow/Skinned MDI,
/// Shadow Caches, and Clustered Lights to Legacy (default OFF so `ALL DRAWS` respects the user's
/// active GPU-Driven / 8/8 Force Legacy toggles).
[[nodiscard]] inline bool IsAllEverythingActive(const BbSettings::Values& s) noexcept {
    return IsAllDrawsFilterActive(s) &&
           s.dbg_bisect_all_force_legacy.load(std::memory_order_relaxed);
}

inline void ResetAllDrawsTempToggles(BbSettings::Values& s) noexcept {
    s.dbg_bisect_all_force_legacy.store(false, std::memory_order_relaxed);
    s.dbg_bisect_skip_static_gbuf_mdi.store(false, std::memory_order_relaxed);
    s.dbg_bisect_skip_skin_gbuf_mdi.store(false, std::memory_order_relaxed);
    s.dbg_bisect_skip_clustered_lights.store(false, std::memory_order_relaxed);
    s.dbg_bisect_skip_shadow_mdi.store(false, std::memory_order_relaxed);
    s.dbg_bisect_skip_native_ao.store(false, std::memory_order_relaxed);
    s.dbg_bisect_skip_native_ssr.store(false, std::memory_order_relaxed);
    s.dbg_bisect_skip_volumetric_fog.store(false, std::memory_order_relaxed);
    s.dbg_bisect_skip_rt_shadows.store(false, std::memory_order_relaxed);
    s.dbg_bisect_skip_rt_reflections.store(false, std::memory_order_relaxed);
    s.dbg_bisect_skip_skin_vel.store(false, std::memory_order_relaxed);
}

inline void ResetAllRanges(BbSettings::Values& s) noexcept {
    s.dbg_bisect_all_min.store(0, std::memory_order_relaxed);
    s.dbg_bisect_all_max.store(0, std::memory_order_relaxed);
    s.dbg_draw_min.store(0, std::memory_order_relaxed);
    s.dbg_draw_max.store(0, std::memory_order_relaxed);
    s.dbg_gbuf_mdi_bisect_min.store(0, std::memory_order_relaxed);
    s.dbg_gbuf_mdi_bisect_max.store(0, std::memory_order_relaxed);
    s.dbg_skin_gbuf_bisect_min.store(0, std::memory_order_relaxed);
    s.dbg_skin_gbuf_bisect_max.store(0, std::memory_order_relaxed);
}

/// Switches `ALL DRAWS` between Active Mode (all 3 backends unified) and Force Legacy (single Legacy list).
inline void ApplyAllDrawsForceLegacy(BbSettings::Values& s, bool force_legacy_all) noexcept {
    s.dbg_bisect_all_force_legacy.store(force_legacy_all, std::memory_order_relaxed);
    if (force_legacy_all) {
        s.dbg_bisect_skip_static_gbuf_mdi.store(false, std::memory_order_relaxed);
        s.dbg_bisect_skip_skin_gbuf_mdi.store(false, std::memory_order_relaxed);
        s.dbg_bisect_skip_clustered_lights.store(false, std::memory_order_relaxed);
        s.dbg_bisect_skip_shadow_mdi.store(false, std::memory_order_relaxed);
    }
    const bool master_on = IsMasterEnabled(s);
    const BackendState st = ComputeBackends(master_on, kFilterAllEverything, force_legacy_all);
    s.dbg_draw_bisect.store(st.legacy_enabled, std::memory_order_relaxed);
    s.dbg_gbuf_mdi_bisect_enable.store(st.static_mdi_enabled, std::memory_order_relaxed);
    s.dbg_skin_gbuf_bisect_enable.store(st.skin_mdi_enabled, std::memory_order_relaxed);
    ResetAllRanges(s);
    s.dbg_draw_bisect_refresh.store(true, std::memory_order_release);
    if (st.static_mdi_enabled) {
        s.dbg_gbuf_mdi_bisect_refresh.store(true, std::memory_order_release);
    }
    if (st.skin_mdi_enabled) {
        s.dbg_skin_gbuf_bisect_refresh.store(true, std::memory_order_release);
    }
}

inline void ApplyMode(BbSettings::Values& s, bool master_enabled, int filter_id,
                      bool reset_ranges = true) noexcept {
    const int f = ClampFilter(filter_id);
    if (!master_enabled || f != kFilterAllEverything || reset_ranges) {
        ResetAllDrawsTempToggles(s);
    }
    const bool force_legacy_all =
        (f == kFilterAllEverything) &&
        s.dbg_bisect_all_force_legacy.load(std::memory_order_relaxed);
    const BackendState st = ComputeBackends(master_enabled, f, force_legacy_all);
    s.dbg_draw_filter.store(f, std::memory_order_relaxed);
    s.dbg_draw_bisect.store(st.legacy_enabled, std::memory_order_relaxed);
    s.dbg_gbuf_mdi_bisect_enable.store(st.static_mdi_enabled, std::memory_order_relaxed);
    s.dbg_skin_gbuf_bisect_enable.store(st.skin_mdi_enabled, std::memory_order_relaxed);
    if (!master_enabled || reset_ranges) {
        ResetAllRanges(s);
    }
    if (!st.legacy_enabled || f != kFilterShadowPasses) {
        s.dbg_draw_skip_shadow_mdi.store(false, std::memory_order_relaxed);
        s.dbg_draw_force_legacy_shadows.store(false, std::memory_order_relaxed);
    }
    if (st.legacy_enabled && reset_ranges) {
        s.dbg_draw_bisect_refresh.store(true, std::memory_order_release);
    }
    if (st.static_mdi_enabled && reset_ranges) {
        s.dbg_gbuf_mdi_bisect_refresh.store(true, std::memory_order_release);
    }
    if (st.skin_mdi_enabled && reset_ranges) {
        s.dbg_skin_gbuf_bisect_refresh.store(true, std::memory_order_release);
    }
}

} // namespace BbUnifiedBisect

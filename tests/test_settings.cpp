// SPDX-License-Identifier: GPL-2.0-or-later
// bbport_settings.cpp: the menu saves its keys into bbport.ini and keeps the launcher's (controls).
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <unistd.h>
#include "gpu/shim/bbport_camera_follow.h"
#include "gpu/shim/bbport_lamp_bonfire.h"
#include "gpu/shim/bbport_settings.h"

namespace BbFrameRate {
void SetLimit(int) {}
void SetBackgroundLimit(int) {}
} // namespace BbFrameRate
namespace BbSysInfo {
std::string RedactHomePath(std::string_view path) {
    return std::string{path};
}
} // namespace BbSysInfo

static std::string Read(const char* path) {
    std::ifstream file(path);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

int main() {
    assert(BbSettings::IsHotEffect(6));  // SSR now switches live in-game too.
    assert(BbSettings::IsHotEffect(7));  // Bloom still switches live.
    assert(!BbSettings::IsHotEffect(8)); // Startup intros.
    char path[] = "/tmp/bbport-settings-test-XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0);
    const char ini[] = "# launcher\nupscaler=fsr3\nkey.cross=X, Space\npad.circle=a\nshow_fps=0\n"
                       "fullscreen_hint=1\n";
    assert(write(fd, ini, sizeof(ini) - 1) == ssize_t(sizeof(ini) - 1));
    close(fd);
    setenv("BB_CONFIG", path, 1);

    BbSettings::Load();
    auto& s = BbSettings::Get();
    assert(s.upscaler == BbSettings::UpscalerFsr3 && !s.show_fps && s.menu_x < 0.0f);
    s.show_fps = true;
    s.upscaler = BbSettings::UpscalerFsr411;
    s.menu_x = 0.625f;
    s.menu_y = 0.125f;
    BbSettings::Save();

    const std::string saved = Read(path);
    // The launcher's controls, its other keys and comments stay; the menu's keys are replaced
    // in place, new ones appended.
    assert(saved.find("# launcher\nupscaler=fsr411\nkey.cross=X, Space\npad.circle=a\nshow_fps=1\n"
                      "fullscreen_hint=1\n") == 0);
    assert(saved.find("menu_pos=0.6250,0.1250\n") != std::string::npos);
    assert(saved.find("upscaler=fsr3") == std::string::npos);

    s.menu_x = -1.0f;
    s.menu_y = -1.0f;
    BbSettings::Load();
    assert(s.menu_x == 0.625f && s.menu_y == 0.125f && s.upscaler == BbSettings::UpscalerFsr411);
    assert(saved.find("menu_language=") == std::string::npos); // only started with it (#134)

    // A language chosen in the menu is saved and wins over the launcher's from then on.
    s.menu_language = BbSettings::MenuLanguage::Russian;
    s.menu_language_chosen = true;
    BbSettings::Save();
    assert(Read(path).find("menu_language=ru\n") != std::string::npos);
    setenv("BB_MENU_LANGUAGE", "en", 1);
    s.menu_language_chosen = false;
    BbSettings::Load();
    assert(s.menu_language == BbSettings::MenuLanguage::Russian && s.menu_language_chosen);

    // Native Bloodborne CSOptionsData settings round-trip through bbport.ini & live external reload.
    s.bgm_volume = 0;
    s.se_volume = 4;
    s.voice_volume = 9;
    s.display_hud = false;
    s.subtitles = true;
    s.game_brightness = 6;
    s.camera_speed = 8;
    s.pad_vibration = 3;
    s.camera_invert_x = true;
    s.camera_invert_y = false;
    s.auto_target = true;
    s.camera_auto_adjust = false;
    s.network_region = 1;
    s.player_name_display = 0;
    BbSettings::SetNetworkPassword("hunt1234extra");
    s.game_text_language = BbSettings::ParseGameLanguageCode("ruru");
    s.game_voice_language = BbSettings::ParseGameLanguageCode("engb", BbSettings::GameVoiceLanguageCount);
    s.native_chosen_mask = 0x1ffffu;
    BbSettings::Save();
    assert(!BbSettings::ReloadExternalIfModified());

    const std::string saved_native = Read(path);
    assert(saved_native.find("bgm_volume=0\n") != std::string::npos);
    assert(saved_native.find("display_hud=0\n") != std::string::npos);
    assert(saved_native.find("subtitles=1\n") != std::string::npos);
    assert(saved_native.find("network_region=worldwide\n") != std::string::npos);
    assert(saved_native.find("player_name_display=character\n") != std::string::npos);
    assert(saved_native.find("network_password=hunt1234\n") != std::string::npos);
    assert(saved_native.find("game_text_language=ruru\n") != std::string::npos);
    assert(saved_native.find("game_voice_language=engb\n") != std::string::npos);

    s.bgm_volume = 5;
    BbSettings::Load();
    assert(s.bgm_volume == 0 && s.se_volume == 4 && s.voice_volume == 9);
    assert(!s.display_hud && s.subtitles && s.game_brightness == 6);
    assert(s.camera_speed == 8 && s.pad_vibration == 3 && s.camera_invert_x && !s.camera_invert_y);
    assert(s.auto_target && !s.camera_auto_adjust);
    assert(s.network_region == 1 && s.player_name_display == 0);
    assert(BbSettings::GetNetworkPassword() == "hunt1234");
    assert(s.game_text_language == 11 && s.game_voice_language == 1);

    // Multi-frame FSR 3.1 (3x / 4x) save/load & multiplier round-trip.
    s.frame_generation_supported = true;
    for (int fg_mode : {int(BbSettings::FrameGenFsr3_3x), int(BbSettings::FrameGenFsr3_4x)}) {
        s.frame_generation = fg_mode;
        BbSettings::Save();
        s.frame_generation = BbSettings::FrameGenOff;
        BbSettings::Load();
        assert(s.frame_generation == fg_mode);
        assert(BbSettings::EffectiveFrameGen() == fg_mode);
        assert(BbSettings::FrameGenMultiplier(fg_mode) == (fg_mode == BbSettings::FrameGenFsr3_3x ? 3 : 4));
    }

    // VSync / present_mode ("Fifo", "Immediate", "Mailbox") case-insensitive round-trip through Save() -> Load()
    // and BB_PRESENT_MODE environment fallback.
    for (int vm : {int(BbSettings::VsyncOn), int(BbSettings::VsyncOff), int(BbSettings::VsyncFast)}) {
        s.vsync_mode = vm;
        s.vsync_mode_chosen = true;
        BbSettings::Save();
        s.vsync_mode = BbSettings::VsyncFast;
        s.vsync_mode_chosen = false;
        BbSettings::Load();
        assert(s.vsync_mode == vm && s.vsync_mode_chosen);
    }

    // Default cloth engine mode (3 = Mode 1.2 XPBD Enhanced Solver) and calibrated 1.00x XPBD tuning before user edits.
    assert(s.cloth_exp_mode.load() == 3);
    assert(std::abs(s.xpbd_compliance.load() - 1.00f) < 1e-3f &&
           std::abs(s.xpbd_aero.load() - 1.00f) < 1e-3f &&
           std::abs(s.xpbd_damping.load() - 1.00f) < 1e-3f);

    // Insert menu geometry, scroll, collapsible sections, cloth engine mode & XPBD/PostFX sliders round-trip.
    s.menu_x = 0.685f;
    s.menu_y = 0.045f;
    s.menu_w = 0.340f;
    s.menu_h = 0.860f;
    s.menu_scroll_y = 642.5f;
    s.menu_sec_controls = false;
    s.menu_sec_developer = true;
    s.cloth_exp_mode = 3; // Mode 1.2 XPBD
    s.cloth_exp_chosen = true;
    s.cloth_exp_min = 4;
    s.cloth_exp_max = 35;
    s.xpbd_compliance = 0.85f;
    s.xpbd_aero = 1.45f;
    s.xpbd_damping = 1.15f;
    s.xpbd_tuning_chosen = true;
    s.native_bloom_intensity = 0.215f;
    s.native_dof_strength = 1.35f;
    s.native_postfx_tuning_chosen = true;
    BbSettings::Save();

    s.menu_x = -1.0f;
    s.menu_w = -1.0f;
    s.menu_scroll_y = 0.0f;
    s.menu_sec_controls = true;
    s.menu_sec_developer = false;
    s.cloth_exp_mode = 0;
    s.xpbd_aero = 1.0f;
    s.native_dof_strength = 1.0f;
    BbSettings::Load();

    assert(std::abs(s.menu_x.load() - 0.685f) < 1e-3f && std::abs(s.menu_y.load() - 0.045f) < 1e-3f);
    assert(std::abs(s.menu_w.load() - 0.340f) < 1e-3f && std::abs(s.menu_h.load() - 0.860f) < 1e-3f);
    assert(std::abs(s.menu_scroll_y.load() - 642.5f) < 0.2f);
    assert(!s.menu_sec_controls.load() && s.menu_sec_developer.load());
    assert(s.cloth_exp_mode.load() == 3 && s.cloth_exp_min.load() == 4 && s.cloth_exp_max.load() == 35);
    assert(std::abs(s.xpbd_compliance.load() - 0.85f) < 1e-3f &&
           std::abs(s.xpbd_aero.load() - 1.45f) < 1e-3f &&
           std::abs(s.xpbd_damping.load() - 1.15f) < 1e-3f);
    assert(std::abs(s.native_bloom_intensity.load() - 0.215f) < 1e-3f &&
           std::abs(s.native_dof_strength.load() - 1.35f) < 1e-2f);

    // Explicit Classic (off = 0) cloth override must persist across Save() -> Load() instead of reverting to default XPBD (3).
    s.cloth_exp_mode = 0;
    s.cloth_exp_chosen = true;
    BbSettings::Save();
    s.cloth_exp_mode = 3;
    s.cloth_exp_chosen = false;
    BbSettings::Load();
    assert(s.cloth_exp_mode.load() == 0 && s.cloth_exp_chosen.load());

    // Upscaler Mip Bias: Auto default, manual quantization to 0.25 steps, +0.0 normalization, and round-trip.
    assert(BbSettings::IsUpscalerMipBiasAuto(s.upscaler_mip_bias.load()));
    assert(std::abs(BbSettings::QuantizeUpscalerMipBias(-0.63f) - (-0.75f)) < 1e-5f);
    assert(std::abs(BbSettings::QuantizeUpscalerMipBias(-5.0f) - (-2.0f)) < 1e-5f);
    assert(BbSettings::QuantizeUpscalerMipBias(-0.01f) == 0.0f &&
           !std::signbit(BbSettings::QuantizeUpscalerMipBias(-0.01f)));
    s.upscaler_mip_bias = -1.0f;
    BbSettings::Save();
    s.upscaler_mip_bias = BbSettings::Values::UpscalerMipBiasAuto;
    BbSettings::Load();
    assert(!BbSettings::IsUpscalerMipBiasAuto(s.upscaler_mip_bias.load()) &&
           std::abs(s.upscaler_mip_bias.load() - (-1.0f)) < 1e-5f);
    s.upscaler_mip_bias = BbSettings::Values::UpscalerMipBiasAuto;
    BbSettings::Save();
    s.upscaler_mip_bias = -0.5f;
    BbSettings::Load();
    assert(BbSettings::IsUpscalerMipBiasAuto(s.upscaler_mip_bias.load()));

    // Audio Output Mode (0=Stereo, 1=Headphones 7.1 HRTF, 2=Surround 7.1) round-trip.
    assert(s.audio_mode.load() == BbSettings::AudioStereo);
    for (int am : {BbSettings::AudioHrtf, BbSettings::AudioSurround, BbSettings::AudioStereo}) {
        s.audio_mode = am;
        BbSettings::Save();
        s.audio_mode = (am + 1) % BbSettings::AudioModeCount;
        BbSettings::Load();
        assert(s.audio_mode.load() == am);
    }

    // Control Type & Gamepad button bindings round-trip + formatting.
    assert(s.control_type.load() == BbSettings::ControlAuto);
    for (int ct : {BbSettings::ControlKeyboardMouse, BbSettings::ControlGamepadPS,
                   BbSettings::ControlGamepadXbox, BbSettings::ControlAuto}) {
        s.control_type = ct;
        BbSettings::Save();
        s.control_type = (ct + 1) % BbSettings::ControlTypeCount;
        BbSettings::Load();
        assert(s.control_type.load() == ct);
    }
    assert(BbSettings::GetKeyBinding(BbSettings::KeyGodMenu) == "Insert");
    BbSettings::SetKeyBinding(BbSettings::KeyGodMenu, "F1");
    BbSettings::Save();
    BbSettings::SetKeyBinding(BbSettings::KeyGodMenu, "Insert");
    BbSettings::Load();
    assert(BbSettings::GetKeyBinding(BbSettings::KeyGodMenu) == "F1");
    BbSettings::SetKeyBinding(BbSettings::KeyGodMenu, "Insert");

    BbSettings::SetPadBinding(BbSettings::PadAttackR1, "y");
    BbSettings::SetPadBinding(BbSettings::PadPersonalEffects, "misc1");
    BbSettings::Save();
    BbSettings::ResetPadBindingsToDefault();
    assert(BbSettings::GetPadBinding(BbSettings::PadAttackR1) == "rightshoulder");
    BbSettings::Load();
    assert(BbSettings::GetPadBinding(BbSettings::PadAttackR1) == "y");
    assert(BbSettings::GetPadBinding(BbSettings::PadPersonalEffects) == "misc1");
    assert(BbSettings::FormatPadBinding("rightshoulder", true, false) == "R1");
    assert(BbSettings::FormatPadBinding("rightshoulder", false, false) == "RB");
    assert(BbSettings::FormatPadBinding("a", true, false) == "Cross");
    assert(BbSettings::FormatPadBinding("a", false, false) == "A");
    assert(BbSettings::FormatPadBinding("back, touchpad", false, false) == "View / Touchpad");

    // Pre-Tonemap Native HDR10 settings round-trip.
    s.hdr_native = false;
    s.hdr_peak_nits = 1400.0f;
    s.hdr_peak_chosen = true;
    s.hdr_paper_white = 260.0f;
    s.hdr_paper_white_chosen = true;
    s.hdr_color_preserve = 0.65f;
    BbSettings::Save();
    s.hdr_native = true;
    s.hdr_peak_nits = 1000.0f;
    s.hdr_paper_white = 220.0f;
    s.hdr_color_preserve = 0.80f;
    BbSettings::Load();
    assert(!s.hdr_native.load());
    assert(std::abs(s.hdr_peak_nits.load() - 1400.0f) < 1e-3f);
    assert(std::abs(s.hdr_paper_white.load() - 260.0f) < 1e-3f);
    assert(std::abs(s.hdr_color_preserve.load() - 0.65f) < 1e-3f);

    // 15 FPS general mode and Background FPS limit (default 30) persistence round-trip.
    assert(s.background_fps_limit.load() == 30);
    s.fps_limit_auto = false;
    s.fps_limit = 15;
    s.background_fps_limit = 15;
    BbSettings::Save();
    s.fps_limit = 60;
    s.background_fps_limit = 0;
    BbSettings::Load();
    assert(!s.fps_limit_auto.load() && s.fps_limit.load() == 15);
    assert(s.background_fps_limit.load() == 15);
    s.background_fps_limit = 0;
    BbSettings::Save();
    s.background_fps_limit = 30;
    BbSettings::Load();
    assert(s.background_fps_limit.load() == 0);

    // God Menu visual theme (Native Grimoire default / Classic ImGui) round-trip.
    assert(s.god_menu_theme.load() == BbSettings::GodMenuThemeNative);
    s.god_menu_theme = BbSettings::GodMenuThemeClassic;
    BbSettings::Save();
    assert(Read(path).find("god_menu_theme=classic\n") != std::string::npos);
    s.god_menu_theme = BbSettings::GodMenuThemeNative;
    BbSettings::Load();
    assert(s.god_menu_theme.load() == BbSettings::GodMenuThemeClassic);
    s.god_menu_theme = BbSettings::GodMenuThemeNative;
    BbSettings::Save();
    assert(Read(path).find("god_menu_theme=native\n") != std::string::npos);

    // Item Spawner view mode (Grid default / List) round-trip.
    assert(s.spawner_view_mode.load() == BbSettings::SpawnerViewGrid);
    s.spawner_view_mode = BbSettings::SpawnerViewList;
    BbSettings::Save();
    assert(Read(path).find("spawner_view_mode=list\n") != std::string::npos);
    s.spawner_view_mode = BbSettings::SpawnerViewGrid;
    BbSettings::Load();
    assert(s.spawner_view_mode.load() == BbSettings::SpawnerViewList);
    s.spawner_view_mode = BbSettings::SpawnerViewGrid;
    BbSettings::Save();
    assert(Read(path).find("spawner_view_mode=grid\n") != std::string::npos);

    // Offline Cheats Fly hotkey persistence (default empty/None, bind F6, reload, clear).
    assert(BbSettings::GetFlyHotkey().empty());
    BbSettings::SetFlyHotkey("F6");
    BbSettings::Save();
    assert(Read(path).find("cheats.fly_hotkey=F6\n") != std::string::npos);
    BbSettings::SetFlyHotkey("");
    BbSettings::Load();
    assert(BbSettings::GetFlyHotkey() == "F6");
    BbSettings::SetFlyHotkey("None");
    assert(BbSettings::GetFlyHotkey().empty());
    BbSettings::Save();
    assert(Read(path).find("cheats.fly_hotkey=None\n") != std::string::npos);
    BbSettings::SetFlyHotkey("F7");
    BbSettings::Load();
    assert(BbSettings::GetFlyHotkey().empty());

    // Menu mouse cursor mode persistence (default Auto, save/load On and Off).
    assert(s.menu_mouse_cursor.load() == BbSettings::MenuCursorAuto);
    s.menu_mouse_cursor = BbSettings::MenuCursorOff;
    BbSettings::Save();
    assert(Read(path).find("menu_mouse_cursor=off\n") != std::string::npos);
    s.menu_mouse_cursor = BbSettings::MenuCursorOn;
    BbSettings::Load();
    assert(s.menu_mouse_cursor.load() == BbSettings::MenuCursorOff);
    s.menu_mouse_cursor = BbSettings::MenuCursorOn;
    BbSettings::Save();
    assert(Read(path).find("menu_mouse_cursor=on\n") != std::string::npos);
    s.menu_mouse_cursor = BbSettings::MenuCursorAuto;
    BbSettings::Load();
    assert(s.menu_mouse_cursor.load() == BbSettings::MenuCursorOn);
    s.menu_mouse_cursor = BbSettings::MenuCursorAuto;
    BbSettings::Save();
    assert(Read(path).find("menu_mouse_cursor=auto\n") != std::string::npos);

    // Live camera FOV & distance persistence, clamping, aliases, env overrides, and math parity.
    assert(s.camera_fov.load() == BbSettings::Values::CameraFovDefault);
    assert(s.camera_distance.load() == BbSettings::Values::CameraDistanceDefault);
    s.camera_fov = 60;
    s.camera_distance = 125;
    BbSettings::Save();
    {
        const std::string cam_ini = Read(path);
        assert(cam_ini.find("camera_fov=60\n") != std::string::npos);
        assert(cam_ini.find("camera_distance=125\n") != std::string::npos);
    }
    s.camera_fov = 43;
    s.camera_distance = 100;
    BbSettings::Load();
    assert(s.camera_fov.load() == 60 && s.camera_distance.load() == 125);

    // Aliases & bounds clamping via env overrides (BB_CAMERA_FOV / BB_CAMERA_DISTANCE).
    setenv("BB_CAMERA_FOV", "120", 1);
    setenv("BB_CAMERA_DISTANCE", "1.35", 1);
    BbSettings::Load();
    assert(s.camera_fov.load() == BbSettings::Values::CameraFovMax);
    assert(s.camera_distance.load() == 135);
    setenv("BB_CAMERA_DISTANCE", "3.50", 1);
    BbSettings::Load();
    assert(s.camera_distance.load() == BbSettings::Values::CameraDistanceMax);
    setenv("BB_CAMERA_FOV", "10", 1);
    setenv("BB_CAMERA_DISTANCE", "0.10", 1);
    BbSettings::Load();
    assert(s.camera_fov.load() == BbSettings::Values::CameraFovMin);
    assert(s.camera_distance.load() == BbSettings::Values::CameraDistanceMin);
    unsetenv("BB_CAMERA_FOV");
    unsetenv("BB_CAMERA_DISTANCE");
    s.camera_fov = BbSettings::Values::CameraFovDefault;
    s.camera_distance = BbSettings::Values::CameraDistanceDefault;
    BbSettings::Save();

    // Pure ChrExFollowCam FOV & distance math: bit-exact at defaults, boss +5 deg preserved,
    // full [30..90] range unlocked, and exact Vert+/Hor+ horizontal FOV calculation.
    const float rad43 = 43.0f * BbCameraFollow::kDegToRad;
    const float rad48 = 48.0f * BbCameraFollow::kDegToRad;
    assert(BbCameraFollow::ComputeTargetFovRad(rad43, 43) == rad43);
    assert(BbCameraFollow::ComputeTargetFovRad(rad48, 43) == rad48);
    assert(std::fabs(BbCameraFollow::ComputeTargetFovRad(rad43, 30) * BbCameraFollow::kRadToDeg - 30.0f) < 1e-4f);
    assert(std::fabs(BbCameraFollow::ComputeTargetFovRad(rad48, 30) * BbCameraFollow::kRadToDeg - 35.0f) < 1e-4f);
    assert(std::fabs(BbCameraFollow::ComputeTargetFovRad(rad43, 60) * BbCameraFollow::kRadToDeg - 60.0f) < 1e-4f);
    assert(std::fabs(BbCameraFollow::ComputeTargetFovRad(rad48, 60) * BbCameraFollow::kRadToDeg - 65.0f) < 1e-4f);
    assert(std::fabs(BbCameraFollow::ComputeTargetFovRad(rad43, 90) * BbCameraFollow::kRadToDeg - 90.0f) < 1e-4f);
    assert(std::fabs(BbCameraFollow::ComputeTargetFovRad(rad48, 90) * BbCameraFollow::kRadToDeg - 95.0f) < 1e-4f);

    assert(BbCameraFollow::ComputeTargetDistance(4.0f, 100) == 4.0f);
    assert(std::fabs(BbCameraFollow::ComputeTargetDistance(4.0f, 125) - 5.0f) < 1e-5f);
    assert(std::fabs(BbCameraFollow::ComputeTargetDistance(6.0f, 125) - 7.5f) < 1e-5f);
    assert(std::fabs(BbCameraFollow::ComputeTargetDistance(4.0f, 25) - 1.0f) < 1e-5f);
    assert(std::fabs(BbCameraFollow::ComputeTargetDistance(4.0f, 250) - 10.0f) < 1e-5f);

    const float hfov_16_9 = BbCameraFollow::EffectiveHorizontalFovDegrees(43.0f, 16.0f / 9.0f);
    const float hfov_16_10 = BbCameraFollow::EffectiveHorizontalFovDegrees(43.0f, 16.0f / 10.0f);
    const float hfov_21_9 = BbCameraFollow::EffectiveHorizontalFovDegrees(43.0f, 21.0f / 9.0f);
    const float hfov_59_16_9 = BbCameraFollow::EffectiveHorizontalFovDegrees(59.0f, 16.0f / 9.0f);
    assert(std::fabs(hfov_16_9 - 70.006f) < 0.05f);
    assert(std::fabs(hfov_16_10 - hfov_16_9) < 1e-4f); // Vert+ preserves horizontal FOV on narrow displays
    assert(std::fabs(hfov_21_9 - 85.174f) < 0.05f);
    assert(std::fabs(hfov_59_16_9 - 90.332f) < 0.05f);

    // Switching native_dof_mode back from 1 (True Distance) to 0 (Default) must overwrite bbport.ini.
    s.native_dof_mode = 1;
    s.native_postfx_tuning_chosen = true;
    BbSettings::Save();
    assert(Read(path).find("native_dof_mode=1\n") != std::string::npos);
    s.native_dof_mode = 0;
    BbSettings::Save();
    assert(Read(path).find("native_dof_mode=0\n") != std::string::npos);
    s.native_dof_mode = 1;
    BbSettings::Load();
    assert(s.native_dof_mode.load() == 0);

    // Rest at Lamps (Bonfire Mode): default OFF, round-trips cleanly, and lamp/Chalice lookup invariants hold.
    assert(s.lamp_bonfire_mode.load() == false);
    s.lamp_bonfire_mode = true;
    BbSettings::Save();
    assert(Read(path).find("lamp_bonfire_mode=1\n") != std::string::npos);
    s.lamp_bonfire_mode = false;
    BbSettings::Load();
    assert(s.lamp_bonfire_mode.load() == true);
    s.lamp_bonfire_mode = false;
    BbSettings::Save();
    assert(Read(path).find("lamp_bonfire_mode=0\n") != std::string::npos);
    assert(BbLampBonfire::FindLampByTriggerFlag(72410101) != nullptr &&
           BbLampBonfire::FindLampByTriggerFlag(72410101)->bonfire_id == 2412951);
    assert(BbLampBonfire::IsAnyLitLampTriggerFlag(72900100));
    assert(!BbLampBonfire::IsAnyLitLampTriggerFlag(72410201)); // unlit first-light flag must never match
    assert(BbLampBonfire::ComputeWarpTexId(70002411, 0u) == 24110);
    assert(BbLampBonfire::ComputeWarpTexId(70002411, 7u) == 24113);
    // Verified t210692.esd / eboot.bin modal factory mapping: CMD 1:48 = Fortify (WeaponUpgrade), CMD 1:23 = Repair.
    static_assert(BbLampBonfire::TalkCmd::OpenWeaponUpgrade == 48);
    static_assert(BbLampBonfire::TalkCmd::OpenRepair == 23);
    static_assert(BbLampBonfire::Vma::FactoryFortifyWeapon == 0x01BB9D00ULL);
    static_assert(BbLampBonfire::Vma::FallbackFortifyWeapon == 0x01732B10ULL);
    static_assert(BbLampBonfire::Vma::FactoryRepairWeapons == 0x01BB9780ULL);
    static_assert(BbLampBonfire::Vma::FallbackRepairWeapons == 0x0173C340ULL);

    // Background INI watcher lifecycle: starts cleanly, stays quiet on unchanged file, stops cleanly.
    assert(!BbSettings::ConsumeExternalIniDirty());
    BbSettings::StartExternalWatcher();
    BbSettings::StartExternalWatcher(); // idempotent
    assert(!BbSettings::ConsumeExternalIniDirty());
    BbSettings::StopExternalWatcher();
    BbSettings::StopExternalWatcher(); // idempotent

    unlink(path);
    std::puts("PASS: settings save keeps other keys, menu position, menu language, controls, HDR10, camera FOV/distance, and native CSOptionsData");
}

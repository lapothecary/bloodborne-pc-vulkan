// SPDX-License-Identifier: GPL-2.0-or-later
// bbport_settings.cpp: the menu saves its keys into bbport.ini and keeps the launcher's (controls).
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#ifndef _WIN32
#include <sys/mman.h>
#endif
#include <unistd.h>
#include <vector>
#include "dantelion_gx/include/gx_runtime_flags.h"
#include "gpu/common/thread.h"
#include "gpu/game_engine/game_engine_movemap.h"
#include "gpu/shim/bb_guest_mem.h"
#include "gpu/shim/bb_world_state.h"
#include "gpu/shim/bbport_camera_follow.h"
#include "gpu/shim/bbport_dyn_shadow_policy.h"
#include "gpu/shim/bbport_engine_fixes.h"
#include "gpu/shim/bbport_fast_load.h"
#include "gpu/shim/bbport_lamp_bonfire.h"
#include "gpu/shim/bbport_moon_align.h"
#include "gpu/shim/bbport_moon_phase.h"
#include "gpu/shim/bbport_settings.h"

namespace Common {
void SetCurrentThreadName(const char*) {}
void SetCurrentThreadPriority(ThreadPriority) {}
} // namespace Common

extern "C" {
__attribute__((visibility("hidden"))) GxRuntimeFlags g_gx_runtime_flags = {
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, -1,          0,           6u,          1u,
    0u,          {0u},
};
__attribute__((visibility("hidden"))) void GX_SYSV_ABI gx_runtime_flags_init() noexcept {}
}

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

    // Pre-Tonemap Native HDR10 settings round-trip + runtime-only Compare/Debug non-persistence.
    assert(std::abs(s.hdr_highlight_boost.load() - 1.0f) < 1e-3f);
    assert(std::abs(s.hdr_paper_white.load() - 200.0f) < 1e-3f);
    assert(std::abs(s.hdr_ui_nits.load() - 200.0f) < 1e-3f);
    s.hdr_native = false;
    s.hdr_peak_nits = 1400.0f;
    s.hdr_peak_chosen = true;
    s.hdr_paper_white = 260.0f;
    s.hdr_paper_white_chosen = true;
    s.hdr_ui_nits = 140.0f;
    s.hdr_ui_nits_chosen = true;
    s.hdr_highlight_boost = 1.40f;
    s.hdr_color_preserve = 0.65f;
    s.hdr_compare = true;
    s.hdr_debug = true;
    BbSettings::Save();
    s.hdr_native = true;
    s.hdr_peak_nits = 1000.0f;
    s.hdr_paper_white = 200.0f;
    s.hdr_ui_nits = 200.0f;
    s.hdr_highlight_boost = 1.0f;
    s.hdr_color_preserve = 0.80f;
    s.hdr_compare = false;
    s.hdr_debug = false;
    BbSettings::Load();
    assert(!s.hdr_native.load());
    assert(std::abs(s.hdr_peak_nits.load() - 1400.0f) < 1e-3f);
    assert(std::abs(s.hdr_paper_white.load() - 260.0f) < 1e-3f);
    assert(std::abs(s.hdr_ui_nits.load() - 140.0f) < 1e-3f);
    assert(std::abs(s.hdr_highlight_boost.load() - 1.40f) < 1e-3f);
    assert(std::abs(s.hdr_color_preserve.load() - 0.65f) < 1e-3f);
    assert(!s.hdr_compare.load());
    assert(!s.hdr_debug.load());

    // Verify FSR 4 safe fallback to FSR 3.1 when GPU lacks hardware INT8 dot4 (e.g. RDNA 1).
    s.upscaler = BbSettings::UpscalerFsr4;
    BbSettings::ConfigureUpscalerSupport(/*fsr4=*/false, /*fsr411=*/false);
    assert(s.upscaler.load() == BbSettings::UpscalerFsr3);
    assert(s.fsr4_problem.load() != nullptr);

    // Pure-math verification of S-tier HDR10 curve (ExpandNativeHdrHighlights + Log2 top-30%
    // peak roll-off + pure 2.2 OLED EOTF): verifies shadows are untouched, UI stays at paper_white,
    // highlights reach near display peak monotonically without clipping across 400/1000/2000 nits.
    {
        auto smoothstep_f = [](float e0, float e1, float x) {
            const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
            return t * t * (3.0f - 2.0f * t);
        };
        auto eval_hdr_nits = [&](float m, float paper, float peak, float boost) {
            const float peak_ratio = std::max(peak / std::max(paper, 80.0f), 1.0f);
            float m_exp = m;
            constexpr float knee = 0.45f;
            if (boost > 1e-4f && peak_ratio > 1.01f && m > knee) {
                const float head_scale =
                    std::clamp(std::log2(peak_ratio) / std::log2(5.0f), 0.0f, 1.25f);
                const float gamma_hi = 1.0f + boost * (0.25f + 0.95f * head_scale);
                const float w = smoothstep_f(knee, 1.0f, m);
                const float exp_eff = 1.0f + (gamma_hi - 1.0f) * w;
                m_exp = knee * std::pow(m / knee, exp_eff);
            }
            float nits = m_exp * paper;
            if (nits > paper && peak > paper + 1e-3f) {
                const float max_stops = std::log2(peak / paper);
                const float knee_stops = 0.70f * max_stops;
                const float st = std::log2(nits / paper);
                if (st > knee_stops) {
                    const float rem = std::max(max_stops - knee_stops, 1e-4f);
                    const float d = st - knee_stops;
                    nits = paper * std::exp2(knee_stops + rem * (d / (d + rem)));
                }
            }
            return std::min(nits, peak);
        };
        // 1. Midtones & shadows (<= 0.45) are 100% invariant to boost and peak.
        assert(std::abs(eval_hdr_nits(0.05f, 200.0f, 1000.0f, 1.0f) - 10.0f) < 1e-3f);
        assert(std::abs(eval_hdr_nits(0.45f, 200.0f, 1000.0f, 1.4f) - 90.0f) < 1e-3f);
        // 2. Steam Deck OLED target (paper=200, peak=1000, boost=1.0 High): Moon (1.5x) & fire
        //    (5x) push strongly into 800..960 nits while staying strictly below 1000 nits.
        const float n_moon = eval_hdr_nits(1.60f, 200.0f, 1000.0f, 1.0f);
        const float n_fire = eval_hdr_nits(5.00f, 200.0f, 1000.0f, 1.0f);
        const float n_spark = eval_hdr_nits(12.0f, 200.0f, 1000.0f, 1.0f);
        assert(n_moon > 780.0f && n_moon < 900.0f);
        assert(n_fire > n_moon && n_fire > 910.0f && n_fire < 970.0f);
        assert(n_spark > n_fire && n_spark < 1000.0f);
        // 3. Strict monotonicity across peaks (400 / 1000 / 2000) and boosts (0.0 / 1.0 / 1.4).
        for (float peak : {400.0f, 1000.0f, 2000.0f}) {
            for (float boost : {0.0f, 0.7f, 1.0f, 1.4f}) {
                float prev = -1.0f;
                for (float m : {0.0f, 0.05f, 0.25f, 0.45f, 0.70f, 1.0f, 1.5f, 3.0f, 10.0f, 50.0f}) {
                    const float cur = eval_hdr_nits(m, 200.0f, peak, boost);
                    assert(std::isfinite(cur) && cur >= prev && cur <= peak + 1e-3f);
                    prev = cur;
                }
            }
        }
        // 4. Pure 2.2 OLED EOTF dark shadow depth vs piecewise sRGB linear toe (e=0.04).
        const float srgb_toe = 0.04f / 12.92f;
        const float gamma22_toe = std::pow(0.04f, 2.2f);
        assert(gamma22_toe < srgb_toe * 0.35f);
    }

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

    // Native Vulkan 1.3 Compute Hi-Z SSR unified 3-level mode (Off / Standard / Ultra) round-trip.
    assert(BbSettings::EffectiveSsrMode() == 0); // Default = Off
    assert(!s.contact_shadows.load());           // Default = Off (lightweight out-of-the-box)
    assert(!s.pcss_shadows.load());              // Default = Off (lightweight out-of-the-box)
    BbSettings::SetSsrMode(2);
    assert(BbSettings::EffectiveSsrMode() == 2);
    BbSettings::Save();
    BbSettings::SetSsrMode(1);
    BbSettings::Load();
    assert(BbSettings::EffectiveSsrMode() == 2);
    BbSettings::SetSsrMode(0);
    assert(BbSettings::EffectiveSsrMode() == 0);
    BbSettings::Save();
    BbSettings::SetSsrMode(2);
    BbSettings::Load();
    assert(BbSettings::EffectiveSsrMode() == 0);
    BbSettings::SetSsrMode(0);
    BbSettings::Save();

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

    // Chalice & Story boss bonfire-reset protection:
    // 1. Chalice bosses with npcType==0 & isSkipBonfireReset==0 (Watchers 10304090, Brainsucker 10127000,
    //    Watchdog 305000, Keeper 10306000) MUST be protected when identified by EMEVD, while regular mobs
    //    sharing the exact same NpcParam ID MUST continue respawning normally.
    static_assert(BbLampBonfire::ShouldProtectEnemyFromBonfireReset(10304090, 0, 23, 23, false, true));
    static_assert(BbLampBonfire::ShouldProtectEnemyFromBonfireReset(10127000, 0, 25, 25, false, true));
    static_assert(BbLampBonfire::ShouldProtectEnemyFromBonfireReset(305000, 0, 23, 23, false, true));
    static_assert(!BbLampBonfire::ShouldProtectEnemyFromBonfireReset(10127000, 0, 25, 25, false, false));
    static_assert(!BbLampBonfire::ShouldProtectEnemyFromBonfireReset(10304000, 0, 23, 23, false, false));
    static_assert(BbLampBonfire::ShouldProtectEnemyFromBonfireReset(205000, 1, 23, 23, false, false));
    static_assert(BbLampBonfire::ShouldProtectEnemyFromBonfireReset(304090, 0, 23, 23, true, false));
    static_assert(BbLampBonfire::ShouldProtectEnemyFromBonfireReset(118000, 0, 23, 23, false, false));

    // 1b. Issue #71: SpEffect heal guard (0x013D5310) MUST suppress non-negative hp_delta
    //     (SpEffect 110 bonfire reset heal = +maxHp) while letting real SpEffect damage
    //     (poison/rapid poison/frenzy/bleed, hp_delta < 0) register normally.
    static_assert(BbLampBonfire::Vma::PushSpEffectAttackHit == 0x013D5310ULL);
    static_assert(BbLampBonfire::ShouldSuppressSpEffectAttackHit(1000));
    static_assert(BbLampBonfire::ShouldSuppressSpEffectAttackHit(1));
    static_assert(BbLampBonfire::ShouldSuppressSpEffectAttackHit(0));
    static_assert(!BbLampBonfire::ShouldSuppressSpEffectAttackHit(-1));
    static_assert(!BbLampBonfire::ShouldSuppressSpEffectAttackHit(-500));

    // 1c. Chalice Hunter & Pthumerian mob respawn during Rest at Lamps (e.g. cummmfpk Bone Ash Hunter):
    //     - In Chalices (is_chalice=true), non-boss hostile hunters (7000..7210 / X00007000..X00007210)
    //       and Pthumerian mobs (10305005/10305015 & floor variants) MUST respawn (not protected).
    //     - Bosses (is_active_boss / is_emevd_boss / npc_type!=0), Silverbeast lightning dummy
    //       (10511100), Wandering Madness (118000/330099), and non-chalice story/DLC hunters
    //       (is_chalice=false: Djura/Henryk/Bloody Crow/Alfred/Brador/7060) MUST stay protected.
    static_assert(BbLampBonfire::IsChaliceRespawnableSkipEnemy(7040, 0, 23, 23, false, false, true)); // cummmfpk Bone Ash Hunter c0000
    static_assert(BbLampBonfire::IsChaliceRespawnableSkipEnemy(7060, 0, 23, 23, false, false, true));
    static_assert(BbLampBonfire::IsChaliceRespawnableSkipEnemy(100007040, 0, 23, 23, false, false, true));
    static_assert(BbLampBonfire::IsChaliceRespawnableSkipEnemy(300007160, 0, 23, 23, false, false, true));
    static_assert(BbLampBonfire::IsChaliceRespawnableSkipEnemy(10305005, 0, 23, 23, false, false, true));
    static_assert(BbLampBonfire::IsChaliceRespawnableSkipEnemy(210305015, 0, 23, 23, false, false, true));
    static_assert(!BbLampBonfire::ShouldProtectEnemyFromBonfireReset(7040, 0, 23, 23, false, false, true));
    static_assert(!BbLampBonfire::ShouldProtectEnemyFromBonfireReset(7060, 0, 23, 23, false, false, true));
    static_assert(!BbLampBonfire::ShouldProtectEnemyFromBonfireReset(100007040, 0, 23, 23, false, false, true));
    static_assert(!BbLampBonfire::ShouldProtectEnemyFromBonfireReset(10305005, 0, 23, 23, false, false, true));
    static_assert(BbLampBonfire::ShouldProtectEnemyFromBonfireReset(7070, 0, 23, 23, false, true, true));
    static_assert(BbLampBonfire::ShouldProtectEnemyFromBonfireReset(7060, 0, 23, 23, true, false, true));
    static_assert(BbLampBonfire::ShouldProtectEnemyFromBonfireReset(100007200, 1, 23, 23, false, false, true));
    static_assert(!BbLampBonfire::IsChaliceRespawnableSkipEnemy(10511100, 0, 23, 23, false, false, true));
    static_assert(!BbLampBonfire::IsChaliceRespawnableSkipEnemy(107000, 0, 23, 23, false, false, true));
    static_assert(BbLampBonfire::ShouldProtectEnemyFromBonfireReset(118000, 0, 23, 23, false, false, true));
    static_assert(BbLampBonfire::ShouldProtectEnemyFromBonfireReset(7040, 0, 23, 23, false, false, false));
    static_assert(BbLampBonfire::ShouldProtectEnemyFromBonfireReset(7060, 0, 23, 23, false, false, false));
    static_assert(BbLampBonfire::ShouldProtectEnemyFromBonfireReset(6521, 0, 23, 23, false, false, false));
    static_assert(BbLampBonfire::ShouldProtectEnemyFromBonfireReset(6400, 0, 23, 23, false, false, false));
    // 1d. Vtable -> NpcParamHolder* offset mapping (EnemyIns +0x3C8 vs Chalice c0000 PlayerIns +0x440):
    {
        constexpr std::uint64_t kBase = 0x100000000ull;
        constexpr std::uint64_t kEnemyV = kBase + BbLampBonfire::Vma::EnemyInsVtable;
        constexpr std::uint64_t kPlayerV0 = kBase + BbLampBonfire::Vma::PlayerInsVtable0;
        constexpr std::uint64_t kPlayerV1 = kBase + BbLampBonfire::Vma::PlayerInsVtable1;
        // EnemyIns uses +0x3C8 on both Story/DLC and Chalice maps:
        static_assert(BbLampBonfire::ResolveBonfireNpcHolderOffset(kEnemyV, kEnemyV, kPlayerV0, kPlayerV1, false, false) == 0x3C8u);
        static_assert(BbLampBonfire::ResolveBonfireNpcHolderOffset(kEnemyV, kEnemyV, kPlayerV0, kPlayerV1, true, false) == 0x3C8u);
        // Non-local PlayerIns uses +0x440 on BOTH Chalice (Bone Ash Hunter 7040) and Story/DLC
        // maps (so one-time human Hunter invaders like Research Hall 6580/6585 get isSkipBonfireReset=1, refs #71):
        static_assert(BbLampBonfire::ResolveBonfireNpcHolderOffset(kPlayerV0, kEnemyV, kPlayerV0, kPlayerV1, true, false) == 0x440u);
        static_assert(BbLampBonfire::ResolveBonfireNpcHolderOffset(kPlayerV1, kEnemyV, kPlayerV0, kPlayerV1, true, false) == 0x440u);
        static_assert(BbLampBonfire::ResolveBonfireNpcHolderOffset(kPlayerV0, kEnemyV, kPlayerV0, kPlayerV1, false, false) == 0x440u);
        static_assert(BbLampBonfire::ResolveBonfireNpcHolderOffset(kPlayerV1, kEnemyV, kPlayerV0, kPlayerV1, false, false) == 0x440u);
        // Research Hall one-time Church Hunters (6580/6585) are strictly protected from bonfire respawn:
        static_assert(BbLampBonfire::ShouldProtectEnemyFromBonfireReset(6580, 0, 23, 23, false, false, false));
        static_assert(BbLampBonfire::ShouldProtectEnemyFromBonfireReset(6585, 0, 23, 23, false, false, false));
        // Local player and unknown vtables always return 0:
        static_assert(BbLampBonfire::ResolveBonfireNpcHolderOffset(kPlayerV0, kEnemyV, kPlayerV0, kPlayerV1, true, true) == 0u);
        static_assert(BbLampBonfire::ResolveBonfireNpcHolderOffset(kPlayerV1, kEnemyV, kPlayerV0, kPlayerV1, true, true) == 0u);
        static_assert(BbLampBonfire::ResolveBonfireNpcHolderOffset(kPlayerV0, kEnemyV, kPlayerV0, kPlayerV1, false, true) == 0u);
        static_assert(BbLampBonfire::ResolveBonfireNpcHolderOffset(0u, kEnemyV, kPlayerV0, kPlayerV1, true, false) == 0u);
        static_assert(BbLampBonfire::ResolveBonfireNpcHolderOffset(kBase + 0x1234ull, kEnemyV, kPlayerV0, kPlayerV1, true, false) == 0u);
    }
    {
        // Verify PerInstanceNpcParamOverride preserves npc_holder_off and sets/clears bit 25 cleanly.
        std::array<std::uint8_t, BbLampBonfire::Vma::NpcParamRowSize> fake_row{};
        const std::size_t off = static_cast<std::size_t>(BbLampBonfire::Vma::NpcParamBonfireFlagsOff);
        const std::uint32_t bit = BbLampBonfire::Vma::NpcParamSkipBonfireResetBit;
        std::memcpy(&fake_row[off], &bit, 4u);
        BbLampBonfire::PerInstanceNpcParamOverride ov{};
        assert(ov.npc_holder_off == BbLampBonfire::Vma::EnemyInsNpcHolderOff);
        ov.npc_holder_off = BbLampBonfire::Vma::PlayerInsNpcHolderOff;
        ov.PrepareClonedRowFrom(fake_row.data(), /*set_skip_bonfire_reset=*/false);
        std::uint32_t out_flags = 0u;
        std::memcpy(&out_flags, &ov.cloned_row[off], 4u);
        assert((out_flags & bit) == 0u);
        assert(ov.npc_holder_off == 0x440u);
        ov.PrepareClonedRowFrom(ov.cloned_row.data(), /*set_skip_bonfire_reset=*/true);
        std::memcpy(&out_flags, &ov.cloned_row[off], 4u);
        assert((out_flags & bit) == bit);
    }

    // 2. EMEVD boss entity_id extractor: build synthetic 64-bit EVD\0 buffers mirroring split-file
    //    Chalice Dungeons (m29.emevd + m29_01_19_34.emevd EV 0) and Story/DLC direct boss events.
    {
        struct EvdIns {
            std::uint32_t bank;
            std::uint32_t iid;
            std::vector<std::int32_t> args;
        };
        struct EvdParam {
            std::uint64_t ins_idx;
            std::uint64_t tgt_off;
            std::uint64_t src_off;
            std::uint32_t len;
        };
        struct EvdEvent {
            std::uint64_t ev_id;
            std::uint32_t rb;
            std::vector<EvdIns> ins;
            std::vector<EvdParam> params;
        };
        auto build_evd = [](const std::vector<EvdEvent>& events) -> std::vector<std::uint8_t> {
            std::size_t total_ins = 0, total_params = 0, total_args = 0;
            for (const auto& ev : events) {
                total_ins += ev.ins.size();
                total_params += ev.params.size();
                for (const auto& i : ev.ins) {
                    total_args += i.args.size() * 4u;
                }
            }
            const std::uint64_t ev_off = 0x90u;
            const std::uint64_t ins_off = ev_off + events.size() * 0x30u;
            const std::uint64_t param_off = ins_off + total_ins * 0x20u;
            const std::uint64_t arg_off = param_off + total_params * 0x20u;
            const std::uint32_t file_sz = static_cast<std::uint32_t>(arg_off + total_args);
            std::vector<std::uint8_t> buf(file_sz, 0u);
            auto put_u32 = [&](std::size_t o, std::uint32_t v) { std::memcpy(&buf[o], &v, 4); };
            auto put_u64 = [&](std::size_t o, std::uint64_t v) { std::memcpy(&buf[o], &v, 8); };
            put_u32(0x00u, 0x00445645u); // "EVD\0"
            put_u32(0x0Cu, file_sz);
            put_u64(0x10u, events.size());
            put_u64(0x18u, ev_off);
            put_u64(0x20u, total_ins);
            put_u64(0x28u, ins_off);
            put_u64(0x50u, total_params);
            put_u64(0x58u, param_off);
            put_u64(0x70u, total_args);
            put_u64(0x78u, arg_off);

            std::uint64_t cur_ins_byte = 0, cur_param_byte = 0, cur_arg_byte = 0;
            for (std::size_t e = 0; e < events.size(); ++e) {
                const auto& ev = events[e];
                const std::size_t eo = static_cast<std::size_t>(ev_off + e * 0x30u);
                put_u64(eo + 0x00u, ev.ev_id);
                put_u64(eo + 0x08u, ev.ins.size());
                put_u64(eo + 0x10u, cur_ins_byte);
                put_u64(eo + 0x18u, ev.params.size());
                put_u64(eo + 0x20u, cur_param_byte);
                put_u32(eo + 0x28u, ev.rb);
                for (const auto& ins : ev.ins) {
                    const std::size_t io = static_cast<std::size_t>(ins_off + cur_ins_byte);
                    const std::uint64_t asz = ins.args.size() * 4u;
                    put_u32(io + 0x00u, ins.bank);
                    put_u32(io + 0x04u, ins.iid);
                    put_u64(io + 0x08u, asz);
                    put_u64(io + 0x10u, asz > 0 ? cur_arg_byte : ~0ull);
                    if (asz > 0) {
                        std::memcpy(&buf[arg_off + cur_arg_byte], ins.args.data(), asz);
                        cur_arg_byte += asz;
                    }
                    cur_ins_byte += 0x20u;
                }
                for (const auto& p : ev.params) {
                    const std::size_t po = static_cast<std::size_t>(param_off + cur_param_byte);
                    put_u64(po + 0x00u, p.ins_idx);
                    put_u64(po + 0x08u, p.tgt_off);
                    put_u64(po + 0x10u, p.src_off);
                    put_u32(po + 0x18u, p.len);
                    cur_param_byte += 0x20u;
                }
            }
            return buf;
        };

        // Split-file m29.emevd: Watchers 3x boss bar (12906795), single boss death (12901690),
        // and lever banner 15 (12900192, must NOT trigger boss detection).
        const auto m29_buf = build_evd({
            {12906795u, 0u,
             {
                 {2003u, 11u, {1, 0, 0, 304001}},
                 {2003u, 11u, {1, 0, 1, 304002}},
                 {2003u, 11u, {1, 0, 2, 304003}},
             },
             {
                 {0u, 4u, 0u, 4u},
                 {1u, 4u, 20u, 4u},
                 {2u, 4u, 24u, 4u},
             }},
            {12901690u, 0u,
             {
                 {4u, 0u, {255, 0, 1}},
                 {2007u, 2u, {1}}, // PREY SLAUGHTERED
             },
             {
                 {0u, 4u, 0u, 4u},
             }},
            {12900192u, 0u,
             {
                 {4u, 0u, {0, 0, 1}},
                 {2007u, 2u, {15}}, // Lever pulled banner (NOT a boss kill banner!)
             },
             {
                 {0u, 4u, 0u, 4u},
             }},
        });
        // Split-file Chalice submap m29_01_19_34.emevd EV 0 calling m29 templates.
        const auto submap_buf = build_evd({
            {0u, 0u,
             {
                 {2000u, 0u, {0, 12906795, 2900100, 304001, 12901800, 12905500, 12905520, 2900110, 2900120}},
                 {2000u, 0u, {1, 12901690, 2900451, 2901002, 2903024, 12901801}},
                 {2000u, 0u, {0, 12900192, 2901800}},
                 {2000u, 0u, {0, 12900260, 2900200}},
             },
             {}},
        });
        // Single-file Story/DLC map with direct 2003[11], direct 2007[2](2) NIGHTMARE SLAIN + 4[0],
        // and local player 10000 (which must be excluded).
        const auto story_buf = build_evd({
            {12410800u, 0u,
             {
                 {2003u, 11u, {1, 2410800, 0, 200000}},
             },
             {}},
            {13600800u, 0u,
             {
                 {4u, 0u, {0, 3600800, 1}},
                 {4u, 0u, {0, 10000, 0}},
                 {2007u, 2u, {2}}, // NIGHTMARE SLAIN
             },
             {}},
        });

        const std::array<BbLampBonfire::EmevdBufferView, 3> views = {{
            {m29_buf.data(), m29_buf.size()},
            {submap_buf.data(), submap_buf.size()},
            {story_buf.data(), story_buf.size()},
        }};
        const std::int32_t dyn_args[1] = {2900477};
        const BbLampBonfire::EmevdArgInstanceView extra = {
            12901690u, reinterpret_cast<const std::uint8_t*>(dyn_args), sizeof(dyn_args)};
        std::array<std::int32_t, 32> boss_ids{};
        const std::size_t n_boss = BbLampBonfire::ExtractBossEntityIdsFromEmevdBuffers(
            views.data(), views.size(), &extra, 1u, boss_ids.data(), boss_ids.size());
        auto has_id = [&](std::int32_t id) {
            return std::find(boss_ids.begin(), boss_ids.begin() + static_cast<std::ptrdiff_t>(n_boss), id) !=
                   boss_ids.begin() + static_cast<std::ptrdiff_t>(n_boss);
        };
        assert(n_boss == 7u);
        assert(has_id(2900100));
        assert(has_id(2900110));
        assert(has_id(2900120));
        assert(has_id(2900451));
        assert(has_id(2410800));
        assert(has_id(3600800));
        assert(has_id(2900477));
        assert(!has_id(2901800)); // lever banner 15 must NOT match
        assert(!has_id(2900200)); // regular mob must NOT match
        assert(!has_id(10000));   // local player must NOT match

        // Verify boss detection works with ZERO live extra_args (boss already dead & event exited).
        std::array<std::int32_t, 32> dead_boss_ids{};
        const std::size_t n_dead = BbLampBonfire::ExtractBossEntityIdsFromEmevdBuffers(
            views.data(), 2u, nullptr, 0u, dead_boss_ids.data(), dead_boss_ids.size());
        assert(n_dead == 4u);

        // 2b. Boss-linked minions (Pass 3):
        //   - Chalice Rom (m29 EV 12901690 + EV 12906912): Rom's spiders MUST be protected.
        //   - Bell Maiden spiders (m29 EV 12901272): Bell Maiden is NOT a boss -> spiders MUST NOT be protected!
        //   - Story Hemwick Witch Mad Ones (m22 EV 12201800 + EV 12201803 via boss death flag 12201800): MUST be protected.
        //   - One Reborn Bell Maidens (2004[4] Kill inside boss death event): MUST be protected.
        //   - Repeatable rb==1 kill event watching a boss flag: MUST NOT match (rb != 0).
        const auto m29_rom_buf = build_evd({
            // Boss death event EV 12901690 (arg0 = boss_eid, arg12 = boss_flag)
            {12901690u, 0u,
             {
                 {4u, 0u, {0, 0, 1}},
                 {2007u, 2u, {1}},
                 {2003u, 2u, {0, 1}},
             },
             {
                 {0u, 4u, 0u, 4u},
                 {2u, 0u, 12u, 4u},
             }},
            // Rom spider minion kill event EV 12906912 (rb=0: arg0 = boss_eid, arg4 = spider_eid)
            {12906912u, 0u,
             {
                 {4u, 0u, {1, 0, 1}},
                 {2004u, 5u, {0, 0}},
                 {2004u, 4u, {0, 0}},
             },
             {
                 {0u, 4u, 0u, 4u},
                 {1u, 0u, 4u, 4u},
                 {2u, 0u, 4u, 4u},
             }},
            // Non-boss Bell Maiden spider event EV 12901272 (rb=0: arg0 = summoner_eid, arg8 = red_spider_eid)
            {12901272u, 0u,
             {
                 {4u, 0u, {2, 0, 1}},
                 {2004u, 4u, {0, 1}},
             },
             {
                 {0u, 4u, 0u, 4u},
                 {1u, 0u, 8u, 4u},
             }},
            // Repeatable rb==1 event (must be ignored by Pass 3!)
            {12905147u, 1u,
             {
                 {3u, 0u, {256, 0}},
                 {2004u, 4u, {0, 1}},
             },
             {
                 {0u, 4u, 4u, 4u},
                 {1u, 0u, 0u, 4u},
             }},
        });
        const auto rom_submap_buf = build_evd({
            {0u, 0u,
             {
                 // Rom boss (eid=2900100, flag=12901800)
                 {2000u, 0u, {0, 12901690, 2900100, 0, 0, 12901800}},
                 // 3 Rom boss spiders (2900110..2900112)
                 {2000u, 0u, {0, 12906912, 2900100, 2900110, 12905520}},
                 {2000u, 0u, {1, 12906912, 2900100, 2900111, 12905520}},
                 {2000u, 0u, {2, 12906912, 2900100, 2900112, 12905520}},
                 // Regular Bell Maiden (2900500, NOT a boss!) summoning 2 level spiders (2900510..2900511)
                 {2000u, 0u, {0, 12901272, 2900500, 0, 2900510}},
                 {2000u, 0u, {1, 12901272, 2900500, 0, 2900511}},
                 // Repeatable rb==1 regular mob referencing flag 12901800
                 {2000u, 0u, {0, 12905147, 2900600, 12901800}},
             },
             {}},
        });
        const auto story_minions_buf = build_evd({
            // Hemwick Witches EV 12201800 (sets own ev_id flag 12201800 on completion)
            {12201800u, 0u,
             {
                 {4u, 0u, {1, 2200800, 1}},
                 {2007u, 2u, {1}},
             },
             {}},
            // Hemwick Mad Ones EV 12201803 (rb=0, triggered by flag 12201800)
            {12201803u, 0u,
             {
                 {3u, 0u, {256, 12201800}},
                 {2004u, 4u, {2200810, 0}},
                 {2004u, 4u, {2200811, 0}},
             },
             {}},
            // One Reborn EV 12801800 (kills Bell Maidens directly inside boss death event)
            {12801800u, 0u,
             {
                 {4u, 0u, {0, 2800800, 1}},
                 {2007u, 2u, {1}},
                 {2004u, 4u, {2800520, 0}},
             },
             {}},
        });
        const std::array<BbLampBonfire::EmevdBufferView, 3> minion_views = {{
            {m29_rom_buf.data(), m29_rom_buf.size()},
            {rom_submap_buf.data(), rom_submap_buf.size()},
            {story_minions_buf.data(), story_minions_buf.size()},
        }};
        std::array<std::int32_t, 64> rom_ids{};
        const std::size_t n_rom = BbLampBonfire::ExtractBossEntityIdsFromEmevdBuffers(
            minion_views.data(), minion_views.size(), nullptr, 0u, rom_ids.data(), rom_ids.size());
        auto has_rom_id = [&](std::int32_t id) {
            return std::find(rom_ids.begin(), rom_ids.begin() + static_cast<std::ptrdiff_t>(n_rom), id) !=
                   rom_ids.begin() + static_cast<std::ptrdiff_t>(n_rom);
        };
        assert(n_rom == 9u);
        assert(has_rom_id(2900100)); // Chalice Rom
        assert(has_rom_id(2900110)); // Rom spider 1
        assert(has_rom_id(2900111)); // Rom spider 2
        assert(has_rom_id(2900112)); // Rom spider 3
        assert(has_rom_id(2200800)); // Witch of Hemwick
        assert(has_rom_id(2200810)); // Hemwick Mad One 1
        assert(has_rom_id(2200811)); // Hemwick Mad One 2
        assert(has_rom_id(2800800)); // The One Reborn
        assert(has_rom_id(2800520)); // One Reborn Bell Maiden
        assert(!has_rom_id(2900500)); // Non-boss Bell Maiden must still respawn!
        assert(!has_rom_id(2900510)); // Non-boss Bell Maiden spider 1 must still respawn!
        assert(!has_rom_id(2900511)); // Non-boss Bell Maiden spider 2 must still respawn!
        assert(!has_rom_id(2900600)); // Repeatable rb==1 flag-only mob must still respawn!

        // 2c. Celestial Emissary (m24_02 EV 12421700 2004[5] Disable + EV 12424770 rb==1 Kill),
        //     Shadows of Yharnam snakes (m27_00 EV 12704830 rb==1 Kill), and NIGHTMARE SLAIN
        //     banner 17 (Micolash m26_00 EV 12601800 / Moon Presence / Orphan of Kos) while
        //     keeping non-boss area Emissaries, banner 16 messages, and non-boss rb==1 summoners
        //     respawning normally.
        const auto emissary_shadows_buf = build_evd({
            // Celestial Emissary EV 12421700: disables 2 adds + 1 spawner via 2004[5](eid, 0)
            {12421700u, 0u,
             {
                 {2004u, 5u, {2420810, 0}},
                 {2004u, 5u, {2420711, 0}},
                 {2004u, 5u, {2420712, 0}},
                 {2004u, 5u, {2420750, 0}},
                 {4u, 0u, {0, 2420811, 1}},
                 {2007u, 2u, {1}},
             },
             {}},
            // Celestial Emissary EV 12424770 (rb=1): kills parameterized add (arg+4) when 2420811 dies
            {12424770u, 1u,
             {
                 {4u, 0u, {1, 2420811, 1}},
                 {2004u, 4u, {0, 1}},
             },
             {{1u, 0u, 4u, 4u}}},
            // Shadows of Yharnam boss death EV 12701800 + rb=1 snake-kill EV 12704830
            {12701800u, 0u,
             {
                 {4u, 0u, {1, 2700800, 1}},
                 {2007u, 2u, {1}},
             },
             {}},
            {12704830u, 1u,
             {
                 {4u, 2u, {1, 2700800, 5, 0}},
                 {2004u, 4u, {0, 0}},
             },
             {{1u, 0u, 0u, 4u}}},
            // Micolash EV 12601800 using NIGHTMARE SLAIN banner 17 + 2004[5](eid, 0)
            {12601800u, 0u,
             {
                 {2004u, 5u, {2600800, 0}},
                 {2004u, 5u, {2600801, 0}},
                 {4u, 0u, {0, 2600800, 1}},
                 {2007u, 2u, {17}},
             },
             {}},
            // Non-boss banner 16 area message event: must NOT mark 2420714 as a boss!
            {12405259u, 1u,
             {
                 {4u, 0u, {0, 2420714, 1}},
                 {2007u, 2u, {16}},
             },
             {}},
            // Non-boss rb=1 summoner kill (m29 EV 12906500): summoner 2900516 is NOT a boss!
            {12906500u, 1u,
             {
                 {4u, 0u, {0, 0, 1}},
                 {2004u, 4u, {0, 1}},
             },
             {{0u, 4u, 4u, 4u}, {1u, 0u, 0u, 4u}}},
            // EV 0 calls
            {0u, 0u,
             {
                 {2000u, 0u, {0, 12424770, 2423713, 2420713}}, // Add caught strictly via rb==1 Kill
                 {2000u, 0u, {0, 12704830, 2700803}},          // Shadows snake caught via rb==1 Kill
                 {2000u, 0u, {0, 12906500, 2900517, 2900516}}, // Non-boss summoner add (must NOT match)
             },
             {}},
        });
        const BbLampBonfire::EmevdBufferView emi_view{emissary_shadows_buf.data(),
                                                      emissary_shadows_buf.size()};
        std::array<std::int32_t, 64> emi_ids{};
        const std::size_t n_emi = BbLampBonfire::ExtractBossEntityIdsFromEmevdBuffers(
            &emi_view, 1u, nullptr, 0u, emi_ids.data(), emi_ids.size());
        auto has_emi_id = [&](std::int32_t id) {
            return std::find(emi_ids.begin(), emi_ids.begin() + static_cast<std::ptrdiff_t>(n_emi), id) !=
                   emi_ids.begin() + static_cast<std::ptrdiff_t>(n_emi);
        };
        assert(has_emi_id(2420810));  // Celestial Emissary phase 1
        assert(has_emi_id(2420811));  // Celestial Emissary phase 2
        assert(has_emi_id(2420711));  // Emissary add via 2004[5](0)
        assert(has_emi_id(2420712));  // Emissary add via 2004[5](0)
        assert(has_emi_id(2420750));  // Emissary spawner via 2004[5](0)
        assert(has_emi_id(2420713));  // Emissary add via rb==1 EV 12424770
        assert(has_emi_id(2700800));  // Shadow of Yharnam
        assert(has_emi_id(2700803));  // Shadow summoned snake via rb==1 EV 12704830
        assert(has_emi_id(2600800));  // Micolash via NIGHTMARE SLAIN banner 17
        assert(has_emi_id(2600801));  // Micolash copy via banner 17 + 2004[5](0)
        assert(!has_emi_id(2420714)); // Non-boss banner 16 / area Emissary must still respawn!
        assert(!has_emi_id(2900516)); // Non-boss summoner must still respawn!
        assert(!has_emi_id(2900517)); // Non-boss summoner add must still respawn!
    }

    // 3. Per-instance NpcParam override: boss sharing NpcParam 10127000 with a regular mob gets
    //    isSkipBonfireReset ONLY on its own cloned row while the shared row stays untouched.
    {
        alignas(16) std::array<std::uint8_t, BbLampBonfire::Vma::NpcParamRowSize> shared_row{};
        for (std::size_t i = 0; i < shared_row.size(); ++i) {
            shared_row[i] = static_cast<std::uint8_t>((i * 7u) & 0xFFu);
        }
        shared_row[BbLampBonfire::Vma::NpcParamTypeOff] = 0u;
        shared_row[BbLampBonfire::Vma::NpcParamTeamOff] = 25u;
        const std::uint32_t orig_flags = 0x00A55A01u; // bit 25 (0x02000000) is OFF
        std::memcpy(&shared_row[BbLampBonfire::Vma::NpcParamBonfireFlagsOff], &orig_flags, 4u);

        struct FakeNpcHolder {
            std::int32_t id = 10127000;
            std::uint32_t pad = 0;
            std::uint8_t* row = nullptr;
        };
        FakeNpcHolder boss_holder{10127000, 0, shared_row.data()};
        FakeNpcHolder mob_holder{10127000, 0, shared_row.data()};

        BbLampBonfire::PerInstanceNpcParamOverride ov{};
        ov.npc_holder_addr = reinterpret_cast<std::uint64_t>(&boss_holder);
        ov.orig_row_addr = reinterpret_cast<std::uint64_t>(boss_holder.row);
        ov.PrepareClonedRowFrom(boss_holder.row);
        boss_holder.row = ov.cloned_row.data();

        std::uint32_t boss_flags = 0, mob_flags = 0;
        std::memcpy(&boss_flags, &boss_holder.row[BbLampBonfire::Vma::NpcParamBonfireFlagsOff], 4u);
        std::memcpy(&mob_flags, &mob_holder.row[BbLampBonfire::Vma::NpcParamBonfireFlagsOff], 4u);
        assert((boss_flags & BbLampBonfire::Vma::NpcParamSkipBonfireResetBit) != 0u);
        assert((boss_flags & ~BbLampBonfire::Vma::NpcParamSkipBonfireResetBit) == orig_flags);
        assert(mob_flags == orig_flags); // shared row & regular mob untouched!
        assert(boss_holder.row[BbLampBonfire::Vma::NpcParamTypeOff] == 0u);
        assert(boss_holder.row[BbLampBonfire::Vma::NpcParamTeamOff] == 25u);

        // Restore original row pointer.
        boss_holder.row = reinterpret_cast<std::uint8_t*>(ov.orig_row_addr);
        assert(boss_holder.row == shared_row.data());
    }

    // 4. EventFlagMan::GetFlag (`EventFlagManLookupFlag`) Chalice Ritual Altar remap regression:
    //    Reproduces `EventFlagMan::SelectChaliceAltar (0x013b89b0)` erasing & re-inserting
    //    `block_id = 12907` (Chalice lamps `12907810..12907930`) with a new flat block index while
    //    leaving `(sentinel, root, map_size, flat_base, divisor)` unchanged, plus `kind == 2`
    //    dynamic external-pointer remaps (`0x013bb590`/`0x013bc3a0`).
    {
        struct alignas(8) FakeRbNode {
            FakeRbNode* left = nullptr;    // +0x00
            FakeRbNode* parent = nullptr;  // +0x08 (for sentinel: root)
            FakeRbNode* right = nullptr;   // +0x10
            std::uint8_t color = 0;        // +0x18
            std::uint8_t is_nil = 0;       // +0x19
            std::uint8_t pad0[6]{};        // +0x1A..0x1F
            std::uint32_t key = 0;         // +0x20 (block_id)
            std::uint32_t pad1 = 0;        // +0x24
            std::uint32_t kind = 0;        // +0x28 (1 = flat_base + stride*bidx, 2 = external ptr)
            std::uint32_t pad2 = 0;        // +0x2C
            std::uint64_t val = 0;         // +0x30 (bidx or external uint8_t*)
        };
        static_assert(offsetof(FakeRbNode, is_nil) == 0x19);
        static_assert(offsetof(FakeRbNode, key) == 0x20);
        static_assert(offsetof(FakeRbNode, kind) == 0x28);
        static_assert(offsetof(FakeRbNode, val) == 0x30);

        constexpr std::uint32_t kStride = 128u;
        std::array<std::uint8_t, kStride * 4u> flat_blocks{};
        std::array<std::uint8_t, kStride> ext_a{};
        std::array<std::uint8_t, kStride> ext_b{};

        auto set_bit = [](std::uint8_t* block, std::uint32_t rem) {
            block[rem >> 3] |= static_cast<std::uint8_t>(1u << ((~rem) & 7u));
        };
        // Altar 1 (bidx=1): completed Central Pthumeru (all 7 lamps lit).
        const std::int32_t kChaliceLamps[7] = {
            12907810, 12907830, 12907850, 12907870, 12907890, 12907910, 12907930};
        for (std::int32_t fl : kChaliceLamps) {
            set_bit(flat_blocks.data() + kStride * 1u, static_cast<std::uint32_t>(fl % 1000));
        }
        // Altar 2 (bidx=2): freshly created Lower Pthumeru (0 lamps lit yet).
        // Dynamic kind==2 block `19907`: flag 19907042 set ONLY in ext_a, clear in ext_b.
        set_bit(ext_a.data(), 42u);
        // High flag block `94605` (bidx=3): flag 94605001 set (Barrett div1000 verification).
        set_bit(flat_blocks.data() + kStride * 3u, 1u);

        FakeRbNode sentinel{};
        sentinel.left = sentinel.parent = sentinel.right = &sentinel;
        sentinel.is_nil = 1u;

        // Balanced 3-node tree: root = 19907, left = 12907, right = 94605.
        FakeRbNode n_left{&sentinel, nullptr, &sentinel, 0u, 0u, {}, 12907u, 0u, 1u, 0u, 1u};
        FakeRbNode n_right{&sentinel, nullptr, &sentinel, 0u, 0u, {}, 94605u, 0u, 1u, 0u, 3u};
        FakeRbNode n_root{&n_left, &sentinel, &n_right, 1u, 0u, {}, 19907u, 0u, 2u, 0u,
                          reinterpret_cast<std::uint64_t>(ext_a.data())};
        n_left.parent = &n_root;
        n_right.parent = &n_root;
        sentinel.parent = &n_root;

        alignas(8) std::array<std::uint8_t, 0x48> fake_mgr{};
        const std::uint32_t divisor = 1000u;
        const std::uint8_t* flat_ptr = flat_blocks.data();
        const FakeRbNode* sent_ptr = &sentinel;
        const std::uint64_t map_size = 3u;
        std::memcpy(fake_mgr.data() + 0x1C, &divisor, 4u);
        std::memcpy(fake_mgr.data() + 0x20, &kStride, 4u);
        std::memcpy(fake_mgr.data() + 0x28, &flat_ptr, 8u);
        std::memcpy(fake_mgr.data() + 0x38, &sent_ptr, 8u);
        std::memcpy(fake_mgr.data() + 0x40, &map_size, 8u);

        // 1) Altar 1 bound -> all 7 Central Pthumeru lamps read as 1.
        for (std::int32_t fl : kChaliceLamps) {
            assert(BbGameEngine::EventFlagManLookupFlag(fake_mgr.data(), fl) == 1u);
        }
        assert(BbGameEngine::EventFlagManLookupFlag(fake_mgr.data(), 12907811) == 0u);
        assert(BbGameEngine::EventFlagManLookupFlag(fake_mgr.data(), 19907042) == 1u);
        assert(BbGameEngine::EventFlagManLookupFlag(fake_mgr.data(), 94605001) == 1u);

        // 2) Switch to Altar 2 (same sentinel, root, map_size, flat_base, divisor!):
        //    Previously g_eflag_cache returned stale Altar 1 flags!
        n_left.val = 2u;
        for (std::int32_t fl : kChaliceLamps) {
            assert(BbGameEngine::EventFlagManLookupFlag(fake_mgr.data(), fl) == 0u);
        }
        // Switch back to Altar 1 -> immediately 1 again.
        n_left.val = 1u;
        assert(BbGameEngine::EventFlagManLookupFlag(fake_mgr.data(), 12907810) == 1u);
        assert(BbGameEngine::EventFlagManLookupFlag(fake_mgr.data(), 12907930) == 1u);

        // 3) Dynamic kind==2 external pointer swap with identical tree header -> immediately reflects ext_b.
        n_root.val = reinterpret_cast<std::uint64_t>(ext_b.data());
        assert(BbGameEngine::EventFlagManLookupFlag(fake_mgr.data(), 19907042) == 0u);
        n_root.val = 0u; // null external pointer -> safe 0
        assert(BbGameEngine::EventFlagManLookupFlag(fake_mgr.data(), 19907042) == 0u);

        // 4) Negative / missing block / null manager guards.
        assert(BbGameEngine::EventFlagManLookupFlag(fake_mgr.data(), -1) == 0u);
        assert(BbGameEngine::EventFlagManLookupFlag(fake_mgr.data(), 12908000) == 0u);
        assert(BbGameEngine::EventFlagManLookupFlag(nullptr, 12907810) == 0u);
    }

    // NativePostFX runtime gate: when the 04_SceneRenderer dispatch hook is unavailable
    // (e.g. BB_DIRECT_VULKAN=0 or BB_GX_SKIP_MODS=04 legacy PM4 fallback), NativePostFxActive()
    // returns false and GuestGameAaWanted() re-enables guest Yebis2 FXAA cleanly.
    {
        s.effects[4] = true;
        s.upscaler = BbSettings::UpscalerOff;
        s.aa_mode = BbSettings::AaFxaa;
        s.native_postfx = true;
        BbSettings::SetNativePostFxPipelineAvailable(true);
        assert(BbSettings::NativePostFxActive());
        assert(!BbSettings::GuestGameAaWanted());

        BbSettings::SetNativePostFxPipelineAvailable(false);
        assert(!BbSettings::NativePostFxActive());
        assert(BbSettings::GuestGameAaWanted());

        BbSettings::SetNativePostFxPipelineAvailable(true);
        assert(BbSettings::NativePostFxActive());
        assert(!BbSettings::GuestGameAaWanted());
    }

    // Dynamic Shadows 4-mode encoding: Off (0), Default (1), Enhanced Balanced (3), Enhanced Full (2)
    // with 100% backwards-compatible bbport.ini loading (`dynamic_shadows_enhanced=1/true` -> Full 2).
    {
        s.shadow_quality = 2;
        BbSettings::SetDynamicShadowsMode(0);
        assert(BbSettings::EffectiveDynamicShadowsMode() == 0);
        assert(BbSettings::DynamicShadowsModeToUiIndex(0) == 0);
        assert(BbSettings::DynamicShadowsUiIndexToMode(0) == 0);

        BbSettings::SetDynamicShadowsMode(1);
        assert(BbSettings::EffectiveDynamicShadowsMode() == 1);
        assert(BbSettings::DynamicShadowsModeToUiIndex(1) == 1);
        assert(BbSettings::DynamicShadowsUiIndexToMode(1) == 1);

        BbSettings::SetDynamicShadowsMode(3); // Enhanced (Balanced) -> UI index 2
        assert(BbSettings::EffectiveDynamicShadowsMode() == 3);
        assert(BbSettings::DynamicShadowsModeToUiIndex(3) == 2);
        assert(BbSettings::DynamicShadowsUiIndexToMode(2) == 3);
        assert(std::string_view(BbSettings::DynamicShadowsModeLogName(3)) == "Enhanced (Balanced)");

        // Shadow Quality = Off disables local shadows while preserving saved Balanced (3).
        s.shadow_quality = 0;
        assert(BbSettings::EffectiveDynamicShadowsMode() == 0);
        s.shadow_quality = 2;
        assert(BbSettings::EffectiveDynamicShadowsMode() == 3);

        // Save & reload Balanced (3) via bbport.ini.
        BbSettings::Save();
        s.dynamic_shadows_enhanced = 0;
        BbSettings::Load();
        assert(BbSettings::EffectiveDynamicShadowsMode() == 3);

        // Save & reload Full (2) -> UI index 3.
        BbSettings::SetDynamicShadowsMode(2);
        assert(BbSettings::EffectiveDynamicShadowsMode() == 2);
        assert(BbSettings::DynamicShadowsModeToUiIndex(2) == 3);
        assert(BbSettings::DynamicShadowsUiIndexToMode(3) == 2);
        assert(std::string_view(BbSettings::DynamicShadowsModeLogName(2)) == "Enhanced (Full)");
        BbSettings::Save();
        s.dynamic_shadows_enhanced = 0;
        BbSettings::Load();
        assert(BbSettings::EffectiveDynamicShadowsMode() == 2);

        // Legacy `dynamic_shadows_enhanced=1` INI file from v1.3.7 must load as Enhanced (Full) (2).
        {
            std::ofstream f(path, std::ios::trunc);
            f << "shadow_quality=2\n"
              << "effect_dynamic_shadows=1\n"
              << "dynamic_shadows_enhanced=1\n";
        }
        s.dynamic_shadows_enhanced = 0;
        BbSettings::Load();
        assert(BbSettings::EffectiveDynamicShadowsMode() == 2);
    }

    // Wave 1 Step 3.3b: `auto_hud_log_15s` (`dbg_auto_hud_log_15s`) persists across restarts.
    {
        assert(s.dbg_auto_hud_log_15s.load());
        s.dbg_auto_hud_log_15s.store(false);
        BbSettings::Save();
        assert(Read(path).find("auto_hud_log_15s=0\n") != std::string::npos);
        s.dbg_auto_hud_log_15s.store(true);
        BbSettings::Load();
        assert(!s.dbg_auto_hud_log_15s.load());

        s.dbg_auto_hud_log_15s.store(true);
        BbSettings::Save();
        assert(Read(path).find("auto_hud_log_15s=1\n") != std::string::npos);
        s.dbg_auto_hud_log_15s.store(false);
        BbSettings::Load();
        assert(s.dbg_auto_hud_log_15s.load());
    }

    // Character Motion Vectors: TemporalMotionNeeded() across all AA/Upscaler/FG combinations +
    // one-time migration of legacy auto-saved `object_motion=0` + explicit persistence.
    {
        s.dlss_supported = true;
        s.fsr4_supported = true;
        s.fsr411_supported = true;
        s.dlssg_supported = true;
        s.upscaler = BbSettings::UpscalerOff;
        s.frame_generation = BbSettings::FrameGenOff;

        // Non-temporal modes: Off, FXAA, SMAA 1x -> false.
        s.aa_mode = BbSettings::AaOff;
        assert(!BbSettings::TemporalMotionNeeded());
        s.aa_mode = BbSettings::AaFxaa;
        assert(!BbSettings::TemporalMotionNeeded());
        s.aa_mode = BbSettings::AaSmaa;
        assert(!BbSettings::TemporalMotionNeeded());

        // Temporal AA modes (with UpscalerOff, FrameGenOff) -> true.
        s.aa_mode = BbSettings::AaSmaaT2x;
        assert(BbSettings::TemporalMotionNeeded());
        s.aa_mode = BbSettings::AaTaa;
        assert(BbSettings::TemporalMotionNeeded());
        s.aa_mode = BbSettings::AaDlaa;
        assert(BbSettings::TemporalMotionNeeded());
        s.aa_mode = BbSettings::AaDlaaCnn;
        assert(BbSettings::TemporalMotionNeeded());

        // Upscalers (with FXAA, FrameGenOff) -> true.
        s.aa_mode = BbSettings::AaFxaa;
        s.upscaler = BbSettings::UpscalerFsr3;
        assert(BbSettings::TemporalMotionNeeded());
        s.upscaler = BbSettings::UpscalerFsr4;
        assert(BbSettings::TemporalMotionNeeded());
        s.upscaler = BbSettings::UpscalerDlss;
        assert(BbSettings::TemporalMotionNeeded());

        // Standalone Frame Generation (with FXAA, UpscalerOff) -> true.
        s.upscaler = BbSettings::UpscalerOff;
        s.frame_generation = BbSettings::FrameGenFsr3;
        assert(BbSettings::TemporalMotionNeeded());
        s.frame_generation = BbSettings::FrameGenDlss2x;
        assert(BbSettings::TemporalMotionNeeded());
        s.frame_generation = BbSettings::FrameGenOff;
        assert(!BbSettings::TemporalMotionNeeded());

        // Legacy pre-v1.3.8 INI with auto-saved `object_motion=0` (no `object_motion_chosen`)
        // migrates cleanly to `true` once.
        unsetenv("BB_OBJECT_MOTION");
        {
            std::ofstream f(path, std::ios::trunc);
            f << "upscaler=off\naa_mode=fxaa\nobject_motion=0\n";
        }
        BbSettings::Load();
        assert(s.object_motion.load() == true);
        assert(s.object_motion_chosen.load() == false);

        // Explicit user Off persists via `object_motion=0` + `object_motion_chosen=1`.
        s.object_motion = false;
        s.object_motion_chosen = true;
        BbSettings::Save();
        const std::string om_saved = Read(path);
        assert(om_saved.find("object_motion=0\n") != std::string::npos);
        assert(om_saved.find("object_motion_chosen=1\n") != std::string::npos);
        BbSettings::Load();
        assert(s.object_motion.load() == false);
        assert(s.object_motion_chosen.load() == true);

        // Explicit `BB_OBJECT_MOTION=0` env override beats default for the session WITHOUT
        // permanently poisoning `object_motion_chosen` in `bbport.ini` on a subsequent Save().
        {
            std::ofstream f(path, std::ios::trunc);
            f << "upscaler=off\naa_mode=fxaa\n";
        }
        setenv("BB_OBJECT_MOTION", "0", 1);
        BbSettings::Load();
        assert(s.object_motion.load() == false);
        assert(s.object_motion_chosen.load() == false);
        BbSettings::Save();
        assert(Read(path).find("object_motion_chosen=1") == std::string::npos);
        unsetenv("BB_OBJECT_MOTION");
        BbSettings::Load();
        assert(s.object_motion.load() == true);
        assert(s.object_motion_chosen.load() == false);

        setenv("BB_OBJECT_MOTION", "1", 1);
        BbSettings::Load();
        assert(s.object_motion.load() == true);
        assert(s.object_motion_chosen.load() == false);
        unsetenv("BB_OBJECT_MOTION");
    }

    // Background INI watcher lifecycle: starts cleanly, stays quiet on unchanged file, stops cleanly.
    assert(!BbSettings::ConsumeExternalIniDirty());
    BbSettings::StartExternalWatcher();
    BbSettings::StartExternalWatcher(); // idempotent
    assert(!BbSettings::ConsumeExternalIniDirty());
    BbSettings::StopExternalWatcher();
    BbSettings::StopExternalWatcher(); // idempotent

    // Enhanced Dynamic Shadows pop-off/pop-in policy helpers (`bbport_dyn_shadow_policy.h`):
    {
        using namespace BbDynShadow;
        // 1. Radius-aware effective distance (`r <= 5 m -> 0`, `r = 10 m -> +2.5 m`, `r = 20 m -> +5 m` cap).
        assert(std::fabs(ComputeDynShadowEffectiveDist(12.0f, 3.0f) - 12.0f) < 1e-5f);
        assert(std::fabs(ComputeDynShadowEffectiveDist(12.0f, 5.0f) - 12.0f) < 1e-5f);
        assert(std::fabs(ComputeDynShadowEffectiveDist(17.1f, 10.0f) - 14.6f) < 1e-5f);
        assert(std::fabs(ComputeDynShadowEffectiveDist(12.0f, 20.0f) - 7.0f) < 1e-5f);
        assert(std::fabs(ComputeDynShadowEffectiveDist(2.0f, 20.0f) - 0.0f) < 1e-5f);

        // 2. Initial & hysteretic tiering across all 4 tiers (`512/256/128/64px`) with zero oscillation.
        assert(InitialDynShadowTier(4.0f, 0) == 0);
        assert(InitialDynShadowTier(4.0f, 1) == 1);
        assert(InitialDynShadowTier(12.0f, 0) == 1);
        assert(InitialDynShadowTier(20.0f, 0) == 2);
        assert(InitialDynShadowTier(30.0f, 0) == 3);
        // Inside deadbands `[9.0..10.5]`, `[15.0..17.0]`, `[28.0..31.0]`: tier MUST stay sticky!
        assert(UpdateDynShadowHysteresisTier(0, 10.0f, 0) == 0);
        assert(UpdateDynShadowHysteresisTier(1, 10.0f, 0) == 1);
        assert(UpdateDynShadowHysteresisTier(0, 10.6f, 0) == 1);
        assert(UpdateDynShadowHysteresisTier(1, 8.9f, 0) == 0);
        assert(UpdateDynShadowHysteresisTier(1, 16.5f, 0) == 1);
        assert(UpdateDynShadowHysteresisTier(2, 16.5f, 0) == 2);
        assert(UpdateDynShadowHysteresisTier(1, 17.1f, 0) == 2);
        assert(UpdateDynShadowHysteresisTier(2, 14.9f, 0) == 1);
        assert(UpdateDynShadowHysteresisTier(2, 30.0f, 0) == 2);
        assert(UpdateDynShadowHysteresisTier(3, 30.0f, 0) == 3);
        assert(UpdateDynShadowHysteresisTier(2, 31.1f, 0) == 3);
        assert(UpdateDynShadowHysteresisTier(3, 27.9f, 0) == 2);
        assert(UpdateDynShadowHysteresisTier(0, 5.0f, 1) == 1);

        // 3. Smooth distance fade (`1.0` at `<= 25 m`, `<= 0.07` at entry gate `32.5 m`, `0.0` at `>= 33 m`).
        assert(std::fabs(ComputeDynShadowDistFade(10.0f, false) - 1.0f) < 1e-5f);
        assert(std::fabs(ComputeDynShadowDistFade(25.0f, false) - 1.0f) < 1e-5f);
        const float entry_fade = ComputeDynShadowDistFade(32.5f, false);
        assert(entry_fade > 0.0f && entry_fade <= 0.07f);
        assert(std::fabs(ComputeDynShadowDistFade(33.0f, false) - 0.0f) < 1e-5f);
        assert(std::fabs(ComputeDynShadowDistFade(40.0f, false) - 0.0f) < 1e-5f);
        assert(std::fabs(ComputeDynShadowDistFade(40.0f, true) - 1.0f) < 1e-5f);

        // 4. Continuous frustum & behind-camera/behind-Hunter weighting (`5.0x` in-view boost,
        //    zero jump at `max_pd = 0`, `cos_v = -0.05`, and `player_fwd_d = -0.5`).
        const float w_neg = ComputeDynShadowFrustumWeight(-0.01f, 3.0f, 0.8f, 10.0f, 8.0f);
        const float w_zero = ComputeDynShadowFrustumWeight(0.0f, 3.0f, 0.8f, 10.0f, 8.0f);
        const float w_pos = ComputeDynShadowFrustumWeight(+0.01f, 3.0f, 0.8f, 10.0f, 8.0f);
        assert(std::fabs(w_neg - 5.0f) < 1e-5f);
        assert(std::fabs(w_zero - 5.0f) < 1e-5f);
        assert(std::fabs(w_pos - w_zero) < 0.02f);
        assert(std::fabs(ComputeDynShadowFrustumWeight(20.0f, 10.0f, 0.5f, 10.0f, 5.0f) - 1.0f) < 1e-5f);
        // Smooth camera-rear rolloff (`cos_v = -0.05` -> no jump, full behind at `cos_v <= -0.4, d >= 4.5` -> 0.10x).
        const float w_side = ComputeDynShadowFrustumWeight(10.0f, 5.0f, -0.05f, 10.0f, 1.0f);
        const float w_side2 = ComputeDynShadowFrustumWeight(10.0f, 5.0f, -0.055f, 10.0f, 1.0f);
        assert(std::fabs(w_side - 1.0f) < 1e-5f);
        assert(std::fabs(w_side2 - w_side) < 0.02f);
        assert(std::fabs(ComputeDynShadowFrustumWeight(10.0f, 5.0f, -0.6f, 6.0f, 1.0f) - 0.10f) < 1e-5f);
        // Smooth behind-Hunter rolloff (`player_fwd_d = -0.5` -> no jump, full behind -> 0.08x even if `cos_v > 0`).
        const float w_pf0 = ComputeDynShadowFrustumWeight(10.0f, 5.0f, 0.2f, 6.0f, -0.5f);
        const float w_pf1 = ComputeDynShadowFrustumWeight(10.0f, 5.0f, 0.2f, 6.0f, -0.52f);
        assert(std::fabs(w_pf0 - 1.0f) < 1e-5f);
        assert(std::fabs(w_pf1 - w_pf0) < 0.02f);
        assert(std::fabs(ComputeDynShadowFrustumWeight(10.0f, 5.0f, 0.2f, 6.0f, -3.5f) - 0.08f) < 1e-5f);
        // Close behind Hunter (`d_player = 2.2 m, fwd = -1.8 m`) preserves `rear_scale == 1.0f`
        // so the Hunter keeps casting a forward shadow onto the floor!
        assert(std::fabs(ComputeDynShadowFrustumWeight(10.0f, 5.0f, -0.9f, 2.2f, -1.8f) - 1.0f) < 1e-5f);
        assert(std::fabs(ComputeDynShadowFrustumWeight(10.0f, 5.0f, 0.1f, 3.0f, -2.5f) - 1.0f) < 1e-5f);

        // 4b. Hunter's Dream Workshop BLOCK 8 regression (`20261226_204412.log`):
        //     Visible workbench (`d=10m, luma=0.54, fwd=+9.7m, max_pd=-1m`) and altar
        //     (`d=13.1m, luma=0.53, fwd=+13.1m, max_pd=-1m`) MUST strictly outscore behind-Hunter
        //     HDR yard/roof lights (`luma=7.68`, `luma=3.84`) AND the porch lamp (`d=5.2m, fwd=-4.4m`,
        //     positive `cos_v` from 3rd-person camera).
        const float eff_r_room = std::sqrt(6.0f);
        const float eff_r_yard = std::sqrt(7.5f);
        const float workbench_score =
            ComputeDynShadowPromoBaseScore(0.54f, eff_r_room, 10.0f, true) *
            ComputeDynShadowFrustumWeight(-1.0f, 6.0f, 0.97f, 10.0f, 9.7f);
        const float altar_score =
            ComputeDynShadowPromoBaseScore(0.53f, eff_r_room, 13.1f, true) *
            ComputeDynShadowFrustumWeight(-1.0f, 6.0f, 0.98f, 13.1f, 13.1f);
        const float hdr_768_behind =
            ComputeDynShadowPromoBaseScore(7.68f, eff_r_yard, 8.6f, true) *
            ComputeDynShadowFrustumWeight(3.0f, 7.5f, -0.25f, 8.6f, -3.7f);
        const float hdr_384_behind =
            ComputeDynShadowPromoBaseScore(3.84f, eff_r_yard, 9.3f, true) *
            ComputeDynShadowFrustumWeight(4.0f, 7.5f, -0.45f, 9.3f, -5.8f);
        const float porch_behind_hunter =
            ComputeDynShadowPromoBaseScore(0.54f, eff_r_yard, 5.2f, true) *
            ComputeDynShadowFrustumWeight(1.5f, 7.5f, 0.25f, 5.2f, -4.4f);
        assert(workbench_score > hdr_768_behind * 3.0f);
        assert(workbench_score > hdr_384_behind * 5.0f);
        assert(workbench_score > porch_behind_hunter * 3.0f);
        assert(altar_score > hdr_768_behind * 2.0f);
        assert(altar_score > hdr_384_behind * 3.0f);
        assert(altar_score > porch_behind_hunter * 2.0f);

        // 4c. Behind-camera / behind-Hunter native suppression (`IsDynShadowBehindCameraNative`):
        //     NEVER flags close lights (`<= 4.5 m`, Hunter forward shadow) or in-frustum lights (`<= 1.0 m`).
        assert(!IsDynShadowBehindCameraNative(4.0f, -0.6f, 4.5f, -4.0f));
        assert(!IsDynShadowBehindCameraNative(4.0f, -0.9f, 2.5f, -2.5f));
        assert(!IsDynShadowBehindCameraNative(1.0f, -0.5f, 8.0f, -5.0f));
        assert(!IsDynShadowBehindCameraNative(0.0f, -0.5f, 10.0f, -5.0f));
        assert(!IsDynShadowBehindCameraNative(4.0f, -0.15f, 8.0f, -2.0f));
        assert(IsDynShadowBehindCameraNative(4.0f, -0.5f, 8.0f, 1.0f));   // behind camera
        assert(IsDynShadowBehindCameraNative(1.5f, 0.25f, 5.2f, -4.4f));  // porch behind Hunter (3rd-person cos_v > 0)

        // 5. Promo fade stepping (instant activate, smooth 0.22 s ramp-in, smooth 0.25 s fade-out).
        assert(std::fabs(StepDynShadowPromoFade(0.0f, 0.016f, true, true) - 1.0f) < 1e-5f);
        const float f1 = StepDynShadowPromoFade(0.0f, 0.022f, true, false);
        assert(std::fabs(f1 - 0.10f) < 1e-4f);
        assert(std::fabs(StepDynShadowPromoFade(0.95f, 0.05f, true, false) - 1.0f) < 1e-5f);
        const float fo = StepDynShadowPromoFade(1.0f, 0.025f, false, false);
        assert(std::fabs(fo - 0.90f) < 1e-4f);
        assert(std::fabs(StepDynShadowPromoFade(0.05f, 0.05f, false, false) - 0.0f) < 1e-5f);

        // 6. Phase 1 (48 -> 144 local shadow faces / 24 cubemaps via viewIdx banks 0 / 8 / 9):
        //    6a. Exact 1:1 bijection across all 144 faces + 0 collisions with viewIdx 0 slots 0..63.
        {
            std::array<bool, kMaxShadowPassSlots> seen_slots{};
            // Reserve non-local viewIdx=0 pass slots (0..4 CSM, 0x35..0x3f scene/postfx).
            for (std::uint32_t p = 0u; p < 64u; ++p) {
                const std::uint32_t slot = ShadowPassSlotIndex(0u, p);
                assert(slot == p);
                if (p < 5u || p > 0x34u) {
                    assert(!IsLocalShadowViewPass(0u, p));
                    assert(LocalShadowFaceIndex(0u, p) == 0xFFFFFFFFu);
                    seen_slots[slot] = true;
                }
            }
            for (std::uint32_t face = 0u; face < kMaxLocalShadowFaces; ++face) {
                std::uint32_t out_view = 0xDEADBEEFu;
                std::uint32_t out_pass = 0xDEADBEEFu;
                assert(EncodeLocalShadowFaceViewPass(face, 0u, out_view, out_pass));
                if (face < 48u) {
                    assert(out_view == 0u && out_pass == face + 5u);
                } else if (face < 96u) {
                    assert(out_view == kLocalShadowExtViewBank1 && out_pass == (face - 48u) + 5u);
                } else {
                    assert(out_view == kLocalShadowExtViewBank2 && out_pass == (face - 96u) + 5u);
                }
                assert(IsLocalShadowViewPass(out_view, out_pass));
                assert(LocalShadowFaceIndex(out_view, out_pass) == face);
                const std::uint32_t slot = ShadowPassSlotIndex(out_view, out_pass);
                assert(slot < kMaxShadowPassSlots);
                assert(!seen_slots[slot]);
                seen_slots[slot] = true;
            }
            for (std::uint32_t s_i = 0u; s_i < kMaxShadowPassSlots; ++s_i) {
                assert(seen_slots[s_i]);
            }
            // Strict boundaries: faceIdx >= 144 rejected; inViewIdx != 0 only allowed for faceIdx < 48.
            std::uint32_t ov = 0u, op = 0u;
            assert(!EncodeLocalShadowFaceViewPass(144u, 0u, ov, op));
            assert(!EncodeLocalShadowFaceViewPass(200u, 0u, ov, op));
            assert(EncodeLocalShadowFaceViewPass(0u, 1u, ov, op) && ov == 1u && op == 5u);
            assert(EncodeLocalShadowFaceViewPass(47u, 2u, ov, op) && ov == 2u && op == 0x34u);
            assert(!EncodeLocalShadowFaceViewPass(48u, 1u, ov, op));
            assert(!EncodeLocalShadowFaceViewPass(96u, 3u, ov, op));
            assert(!IsLocalShadowViewPass(1u, 5u));
            assert(!IsLocalShadowViewPass(7u, 5u));
            assert(!IsLocalShadowViewPass(8u, 4u));
            assert(!IsLocalShadowViewPass(8u, 0x35u));
            assert(!IsLocalShadowViewPass(9u, 0x3eu));
            assert(ShadowPassSlotIndex(8u, 4u) == 0xFFFFFFFFu);
            assert(ShadowPassSlotIndex(8u, 0x35u) == 0xFFFFFFFFu);
            assert(ShadowPassSlotIndex(9u, 0x3eu) == 0xFFFFFFFFu);
            assert(ShadowPassSlotIndex(1u, 5u) == 0xFFFFFFFFu);
        }

        //    6b. GXRenderJobQueue_SortJobsByKey rotation & highestSortKey guard simulation:
        //        strict ordering: pass 0 < CSM (1..4) < Local 0..47 (v0) < Local 48..95 (v8)
        //        < Local 96..143 (v9) < Refl (0x35) < CSM DynOverlay (0x3d) < Main (0x3e)
        //        < PostFX (0x3f) < v1 / HUD, with zero corruption of highestSortKey or foreign jobs.
        {
            auto pack_key = [](std::uint32_t view, std::uint32_t pass, std::uint32_t sp,
                               std::uint32_t phase) -> std::uint32_t {
                return (view << 28u) | ((pass & 0x3Fu) << 22u) | ((sp & 0x3Fu) << 16u) |
                       (phase & 0xFFFFu);
            };
            struct SimJob {
                std::uint32_t sortKey;
                int order_tag;
                const char* label;
            };

            // Simulate Enqueue highestSortKey tracking with viewIdx 8/9 interleaved before HUD (0xFFFFFFFF).
            std::uint32_t highest_key = 0u;
            auto sim_enqueue = [&](std::uint32_t raw_key) -> std::uint32_t {
                std::uint32_t k = raw_key;
                if (k == 0xFFFFFFFFu) {
                    const std::uint32_t next_bucket = (highest_key + 0x400000u) & 0x0FC00000u;
                    k = (highest_key & 0xF03FFFFFu) | next_bucket;
                }
                if (ShouldUpdateRenderJobHighestSortKey(k) && highest_key < k) {
                    highest_key = k;
                }
                return k;
            };
            const std::uint32_t k_main = sim_enqueue(pack_key(0u, 0x3eu, 4u, 5u));
            const std::uint32_t k_ext8_first = sim_enqueue(pack_key(8u, 5u, 0u, 3u));
            const std::uint32_t k_ext9_last = sim_enqueue(pack_key(9u, 0x34u, 4u, 5u));
            assert(highest_key == k_main); // viewIdx 8/9 MUST NOT poison highestSortKey!
            const std::uint32_t k_v1 = sim_enqueue(pack_key(1u, 0x10u, 0u, 1u));
            assert(highest_key == k_v1);
            const std::uint32_t k_hud = sim_enqueue(0xFFFFFFFFu);
            assert((k_hud >> 28u) == 1u); // Resolved strictly on viewIdx=1 (<8), NEVER viewIdx=8/9!
            assert(k_hud > k_v1);

            std::vector<SimJob> jobs = {
                {k_hud, 100, "hud"},
                {pack_key(0u, 0x3fu, 0u, 1u), 90, "postfx"},
                {k_ext9_last, 52, "local_v9_last"},
                {pack_key(0u, 0x35u, 0u, 1u), 60, "refl"},
                {pack_key(0u, 1u, 0u, 3u), 10, "csm_q0"},
                {k_v1, 95, "view1"},
                {pack_key(8u, 5u, 0u, 3u), 40, "local_v8_first_a"},
                {pack_key(0u, 0x34u, 4u, 5u), 31, "local_v0_last"},
                {pack_key(0u, 0u, 0u, 1u), 1, "preframe"},
                {pack_key(9u, 5u, 0u, 3u), 50, "local_v9_first"},
                {k_main, 80, "main_gbuf"},
                {pack_key(8u, 0x34u, 4u, 5u), 42, "local_v8_last"},
                {pack_key(0u, 0x3du, 0u, 1u), 70, "csm_dyn_overlay"},
                {pack_key(0u, 5u, 0u, 3u), 30, "local_v0_first"},
                {pack_key(8u, 5u, 0u, 3u), 41, "local_v8_first_b"}, // duplicate key stability check
                {pack_key(0u, 4u, 0u, 3u), 11, "csm_q3"},
            };
            (void)k_ext8_first;
            std::stable_sort(jobs.begin(), jobs.end(), [](const SimJob& a, const SimJob& b) {
                return a.sortKey < b.sortKey;
            });
            const std::size_t moved1 = RotateExtendedLocalShadowSortEntries(
                jobs.data(), jobs.size(), [](const SimJob& j) noexcept { return j.sortKey; });
            assert(moved1 == 5u);

            const std::vector<int> expected_order = {
                1, 10, 11, 30, 31, 40, 41, 42, 50, 52, 60, 70, 80, 90, 95, 100};
            assert(jobs.size() == expected_order.size());
            for (std::size_t i = 0; i < jobs.size(); ++i) {
                assert(jobs[i].order_tag == expected_order[i]);
            }

            // Idempotency check: rotating an already-rotated sequence moves 0 entries & keeps exact order!
            const std::size_t moved_idem = RotateExtendedLocalShadowSortEntries(
                jobs.data(), jobs.size(), [](const SimJob& j) noexcept { return j.sortKey; });
            assert(moved_idem == 0u);
            for (std::size_t i = 0; i < jobs.size(); ++i) {
                assert(jobs[i].order_tag == expected_order[i]);
            }

            // Two-stage pipeline simulation (Bug #2 -> Bug #1):
            // Stage A: rotate 24-byte `GxCmdHeader24` array at `0x22b0d5d` (before `sub_0ec6f80`);
            // Stage B: `sub_0ec6f80` submits each header to `GXRenderJobQueue` with
            //          `(packedWord & 0xFFFF0000) | (startIdx & 0xFFFF)`, `sub_21b4f70` re-sorts
            //          ascending by 32-bit key, and `bb_gx_rotate_ext_local_shadow_jobs` rotates again!
            struct SimCmdHeader24 {
                std::uint32_t packedWord;
                std::uint32_t tag;
                std::uint64_t payload;
                std::uint8_t flag0;
                std::uint8_t flag1;
                std::uint8_t pad[6];
            };
            static_assert(sizeof(SimCmdHeader24) == 24u);
            std::vector<SimCmdHeader24> hdrs;
            hdrs.reserve(jobs.size());
            for (const auto& j : jobs) {
                hdrs.push_back(SimCmdHeader24{j.sortKey, static_cast<std::uint32_t>(j.order_tag),
                                              0ULL, 0u, 0u, {}});
            }
            // Start unsorted -> `sub_228c430` sorts ascending by packedWord -> Stage A rotates at `0x22b0d5d`.
            std::stable_sort(hdrs.begin(), hdrs.end(), [](const SimCmdHeader24& a, const SimCmdHeader24& b) {
                return a.packedWord < b.packedWord;
            });
            const std::size_t hdr_moved = RotateExtendedLocalShadowSortEntries(
                hdrs.data(), hdrs.size(), [](const SimCmdHeader24& h) noexcept { return h.packedWord; });
            assert(hdr_moved == 5u);
            for (std::size_t i = 0; i < hdrs.size(); ++i) {
                assert(static_cast<int>(hdrs[i].tag) == expected_order[i]);
            }
            // Stage B: `sub_0ec6f80` emits job keys `(packedWord & 0xFFFF0000) | idx` -> `sub_21b4f70` -> rotate!
            std::vector<SimJob> stage_b;
            stage_b.reserve(hdrs.size());
            for (std::size_t idx = 0; idx < hdrs.size(); ++idx) {
                const std::uint32_t jk =
                    (hdrs[idx].packedWord & 0xFFFF0000u) | static_cast<std::uint32_t>(idx & 0xFFFFu);
                stage_b.push_back(SimJob{jk, static_cast<int>(hdrs[idx].tag), ""});
            }
            std::stable_sort(stage_b.begin(), stage_b.end(), [](const SimJob& a, const SimJob& b) {
                return a.sortKey < b.sortKey;
            });
            const std::size_t job_moved = RotateExtendedLocalShadowSortEntries(
                stage_b.data(), stage_b.size(), [](const SimJob& j) noexcept { return j.sortKey; });
            assert(job_moved == 5u);
            for (std::size_t i = 0; i < stage_b.size(); ++i) {
                assert(stage_b[i].order_tag == expected_order[i]);
            }
        }

        //    6c. CountVisibleCubemapFaces (5-vertex pyramid test) & Enhanced cubemap budgets:
        {
            // Camera at origin looking +Z, 90-degree horizontal & vertical FOV, near=0.5, far=50:
            // dot(n, P) + d <= 0 is inside.
            const float inv_s2 = 0.70710678f;
            const float cam_planes[6][4] = {
                {-inv_s2, 0.0f, -inv_s2, 0.0f}, // left:   x >= -z  -> -x - z <= 0
                {inv_s2, 0.0f, -inv_s2, 0.0f},  // right:  x <= +z  -> +x - z <= 0
                {0.0f, -inv_s2, -inv_s2, 0.0f}, // bottom: y >= -z  -> -y - z <= 0
                {0.0f, inv_s2, -inv_s2, 0.0f},  // top:    y <= +z  -> +y - z <= 0
                {0.0f, 0.0f, -1.0f, 0.5f},      // near:   z >= 0.5 -> -z + 0.5 <= 0
                {0.0f, 0.0f, 1.0f, -50.0f},     // far:    z <= 50  -> +z - 50 <= 0
            };
            const float pos_center[3] = {0.0f, 0.0f, 10.0f};
            assert(CountVisibleCubemapFaces(pos_center, 5.0f, cam_planes) == 6);
            // With 1.15x reach & 1.80 m conservative margin: a light at z = -1.0 m stays within the
            // 1.80 m near-plane safety zone (keeps all 6 faces rendered), while a light at z = -3.0 m
            // strictly culls the rear -Z face (fewer than 6 faces).
            const float pos_near_edge[3] = {0.0f, 0.0f, -1.0f};
            assert(CountVisibleCubemapFaces(pos_near_edge, 4.0f, cam_planes) == 6);
            const float pos_behind[3] = {0.0f, 0.0f, -3.0f};
            const int vf_behind = CountVisibleCubemapFaces(pos_behind, 4.0f, cam_planes);
            assert(vf_behind >= 1 && vf_behind < 6);

            // Budgets: both Enhanced Full (mode 2) and Enhanced Balanced (mode 3) scale by
            // shadow_quality (Low=12, Default=16, High=20, Ultra=24, clamped to pool_cap=16 on
            // low-VRAM); stock 48-face fallback keeps 5/6/7.
            for (const int emode : {2, 3}) {
                assert(ComputeEnhancedDynShadowMaxTotal(emode, 1, 24, true) == 12);
                assert(ComputeEnhancedDynShadowMaxTotal(emode, 2, 24, true) == 16);
                assert(ComputeEnhancedDynShadowMaxTotal(emode, 3, 24, true) == 20);
                assert(ComputeEnhancedDynShadowMaxTotal(emode, 4, 24, true) == 24);
                assert(ComputeEnhancedDynShadowMaxTotal(emode, 4, 16, true) == 16);
            }
            assert(ComputeEnhancedDynShadowMaxTotal(2, 1, 8, false) == 5);
            assert(ComputeEnhancedDynShadowMaxTotal(2, 2, 8, false) == 6);
            assert(ComputeEnhancedDynShadowMaxTotal(2, 4, 8, false) == 7);
        }

        //    6d. Hand Lantern sticky classification & player self-caster exclusion filter:
        {
            const float player_pos[3] = {10.0f, 2.0f, -5.0f};
            const float lantern_pos[3] = {9.84f, 2.98f, -5.12f}; // waist-mounted (hd=0.20m, dy=0.98m)
            const float torch_pos[3] = {10.0f, 2.92f, -4.13f};   // extended forward (hd=0.87m, dy=0.92m)
            constexpr std::uint64_t kPlayerDispEnt = 0x00000010A0001200ull;
            constexpr std::uint64_t kOtherEnt = 0x00000010A0008800ull;
            const std::uint32_t kLanternAndTorchFlags =
                kLocalShadowFlagHasPlayerPos | kLocalShadowFlagHasPlayerTorch |
                kLocalShadowFlagHasPlayerLantern;

            // Face identification: matches Hand Lantern (<=0.35m), never matches Torch (0.87m) or off flag.
            assert(IsHandLanternShadowFace(kLanternAndTorchFlags, lantern_pos, lantern_pos));
            const float lantern_jitter[3] = {lantern_pos[0] + 0.10f, lantern_pos[1] - 0.05f,
                                             lantern_pos[2] + 0.08f};
            assert(IsHandLanternShadowFace(kLanternAndTorchFlags, lantern_jitter, lantern_pos));
            assert(!IsHandLanternShadowFace(kLanternAndTorchFlags, torch_pos, lantern_pos));
            assert(!IsHandLanternShadowFace(kLocalShadowFlagHasPlayerPos | kLocalShadowFlagHasPlayerTorch,
                                            lantern_pos, lantern_pos));

            // 1. Exact player_disp_entity pointer -> always skip (even if AABB is arbitrary).
            const float far_min[3] = {0.0f, 0.0f, 0.0f};
            const float far_max[3] = {5.0f, 5.0f, 5.0f};
            assert(IsPlayerSelfCasterAabbForHandLantern(kPlayerDispEnt, kPlayerDispEnt, false, true,
                                                        player_pos, far_min, far_max));

            // 2. Map or Obj directly on player_pos -> NEVER skip (tables, walls, books, doors, bottles).
            const float on_player_min[3] = {9.7f, 2.0f, -5.3f};
            const float on_player_max[3] = {10.3f, 3.2f, -4.7f};
            assert(!IsPlayerSelfCasterAabbForHandLantern(kOtherEnt, kPlayerDispEnt, true, true,
                                                         player_pos, on_player_min, on_player_max));

            // 3. Attached cloak / lantern cage / long weapon around player_pos -> skip.
            const float cloak_min[3] = {9.4f, 2.1f, -5.6f};
            const float cloak_max[3] = {10.6f, 3.8f, -4.4f};
            assert(IsPlayerSelfCasterAabbForHandLantern(kOtherEnt, kPlayerDispEnt, false, true,
                                                        player_pos, cloak_min, cloak_max));
            const float cage_min[3] = {9.75f, 2.90f, -5.20f};
            const float cage_max[3] = {9.95f, 3.15f, -5.00f};
            assert(IsPlayerSelfCasterAabbForHandLantern(kOtherEnt, kPlayerDispEnt, false, true,
                                                        player_pos, cage_min, cage_max));
            const float weapon_min[3] = {9.2f, 2.2f, -6.1f};
            const float weapon_max[3] = {11.1f, 3.9f, -3.7f}; // center ~ (10.15, 3.05, -4.90), half=(0.95,0.85,1.20)
            assert(IsPlayerSelfCasterAabbForHandLantern(kOtherEnt, kPlayerDispEnt, false, true,
                                                        player_pos, weapon_min, weapon_max));

            // 4. Melee enemy at dh = 0.80 m -> keep!
            const float enemy_min[3] = {10.45f, 2.0f, -5.35f};
            const float enemy_max[3] = {11.15f, 3.8f, -4.65f}; // center x = 10.80 (dh = 0.80 m)
            assert(!IsPlayerSelfCasterAabbForHandLantern(kOtherEnt, kPlayerDispEnt, false, true,
                                                         player_pos, enemy_min, enemy_max));

            // 5. Giant boss towering directly above player (dh = 0.20 m, ex = 2.5 m) -> keep!
            const float boss_min[3] = {7.7f, 2.0f, -7.5f};
            const float boss_max[3] = {12.7f, 6.2f, -2.5f}; // center x = 10.20 (dh = 0.20 m), ex = 2.5 m
            assert(!IsPlayerSelfCasterAabbForHandLantern(kOtherEnt, kPlayerDispEnt, false, true,
                                                         player_pos, boss_min, boss_max));

            // 6. Sticky Hand Lantern classification: initial tight latch + wider dodge-roll hold;
            //    extended Torch (hd = 0.87 m) NEVER latches as Hand Lantern.
            assert(ClassifyPlayerHandLantern(true, false, 0.20f, 0.98f));  // normal waist latch
            assert(!ClassifyPlayerHandLantern(true, false, 0.87f, 0.92f)); // Torch never latches
            assert(!ClassifyPlayerHandLantern(true, false, 0.50f, 0.30f)); // roll pose without prior latch -> false
            assert(ClassifyPlayerHandLantern(true, true, 0.50f, 0.30f));   // dodge roll with sticky latch -> true!
            assert(!ClassifyPlayerHandLantern(true, true, 0.87f, 0.92f));  // Torch still false even if sticky
            assert(!ClassifyPlayerHandLantern(false, true, 0.20f, 0.98f)); // non-player-held always false

            // 6b. Player equipped long-weapon / attire extra DispEntity exclusion (#33):
            constexpr std::uint64_t kWeaponDispEnt = 0x00000010A0003340ull;
            constexpr std::uint64_t kLeftGunDispEnt = 0x00000010A00033C0ull;
            constexpr std::uint64_t kExtraArr[2] = {kWeaponDispEnt, kLeftGunDispEnt};
            assert(MatchesExtraCarrierDispEntity(kWeaponDispEnt, kExtraArr, 2u));
            assert(MatchesExtraCarrierDispEntity(kLeftGunDispEnt, kExtraArr, 2u));
            assert(!MatchesExtraCarrierDispEntity(kOtherEnt, kExtraArr, 2u));
            assert(!MatchesExtraCarrierDispEntity(0ull, kExtraArr, 2u));
            assert(!MatchesExtraCarrierDispEntity(kWeaponDispEnt, kExtraArr, 0u));
            assert(!MatchesExtraCarrierDispEntity(kWeaponDispEnt, nullptr, 2u));

            // 7. Generalized NPC Hand Lantern carrier exclusion (e.g. Simon the Harrowed):
            struct TestNpcCarrier {
                float lantern_pos[3];
                float chr_pos[3];
                std::uint64_t disp_entity;
            };
            constexpr std::uint64_t kSimonDispEnt = 0x00000010B0004400ull;
            const float simon_pos[3] = {15.0f, 2.0f, -5.0f};
            const float simon_lantern_pos[3] = {14.82f, 2.95f, -5.10f}; // hd=0.206m, dy=0.95m
            const float world_lamp_pos[3] = {15.0f, 4.10f, -5.0f};      // overhead lamp (dy=2.10m)
            const float npc_torch_pos[3] = {15.85f, 2.95f, -5.0f};      // extended torch (hd=0.85m)
            float npc_d2 = 0.0f;
            assert(ClassifyNpcHandLantern(simon_lantern_pos, simon_pos, npc_d2));
            assert(!ClassifyNpcHandLantern(world_lamp_pos, simon_pos, npc_d2));
            assert(!ClassifyNpcHandLantern(npc_torch_pos, simon_pos, npc_d2));

            const TestNpcCarrier simon_arr[1] = {{
                {simon_lantern_pos[0], simon_lantern_pos[1], simon_lantern_pos[2]},
                {simon_pos[0], simon_pos[1], simon_pos[2]},
                kSimonDispEnt,
            }};

            // 7a. On Simon's own Hand Lantern cubemap -> matches Simon ONLY:
            const auto simon_match = MatchHandLanternCarrier(
                kLanternAndTorchFlags, simon_lantern_pos, player_pos, lantern_pos,
                kPlayerDispEnt, simon_arr, 1u);
            assert(simon_match.matched && simon_match.has_carrier_pos);
            assert(simon_match.carrier_disp_entity == kSimonDispEnt);
            const float simon_cloak_min[3] = {14.5f, 2.1f, -5.5f};
            const float simon_cloak_max[3] = {15.5f, 3.8f, -4.5f};
            // Simon himself & his cloak are excluded from his own lantern:
            assert(IsCarrierSelfCasterAabbForHandLantern(
                kSimonDispEnt, simon_match.carrier_disp_entity, false,
                simon_match.has_carrier_pos, simon_match.carrier_pos, far_min, far_max));
            assert(IsCarrierSelfCasterAabbForHandLantern(
                kOtherEnt, simon_match.carrier_disp_entity, false,
                simon_match.has_carrier_pos, simon_match.carrier_pos,
                simon_cloak_min, simon_cloak_max));
            // Local player, Map/Obj walls, and giant bosses are NOT excluded from Simon's lantern:
            assert(!IsCarrierSelfCasterAabbForHandLantern(
                kPlayerDispEnt, simon_match.carrier_disp_entity, false,
                simon_match.has_carrier_pos, simon_match.carrier_pos, cloak_min, cloak_max));
            assert(!IsCarrierSelfCasterAabbForHandLantern(
                kOtherEnt, simon_match.carrier_disp_entity, true,
                simon_match.has_carrier_pos, simon_match.carrier_pos,
                simon_cloak_min, simon_cloak_max));
            const float simon_boss_min[3] = {12.5f, 2.0f, -7.5f};
            const float simon_boss_max[3] = {17.5f, 6.2f, -2.5f};
            assert(!IsCarrierSelfCasterAabbForHandLantern(
                kOtherEnt, simon_match.carrier_disp_entity, false,
                simon_match.has_carrier_pos, simon_match.carrier_pos,
                simon_boss_min, simon_boss_max));

            // 7b. On Player's Torch or world lamp -> NO carrier match (Simon casts full shadows!):
            const auto torch_match = MatchHandLanternCarrier(
                kLanternAndTorchFlags, torch_pos, player_pos, lantern_pos,
                kPlayerDispEnt, simon_arr, 1u);
            assert(!torch_match.matched);
            const auto lamp_match = MatchHandLanternCarrier(
                kLanternAndTorchFlags, world_lamp_pos, player_pos, lantern_pos,
                kPlayerDispEnt, simon_arr, 1u);
            assert(!lamp_match.matched);

            // 7c. On Player's Hand Lantern -> matches Player ONLY (Simon still casts shadows!):
            const auto player_match = MatchHandLanternCarrier(
                kLanternAndTorchFlags, lantern_pos, player_pos, lantern_pos,
                kPlayerDispEnt, simon_arr, 1u);
            assert(player_match.matched && player_match.carrier_disp_entity == kPlayerDispEnt);
            assert(!IsCarrierSelfCasterAabbForHandLantern(
                kSimonDispEnt, player_match.carrier_disp_entity, false,
                player_match.has_carrier_pos, player_match.carrier_pos,
                simon_cloak_min, simon_cloak_max));
        }

        //    6e. Phase 2 GPU Hi-Z Point-Light Sphere Occlusion Culling policy:
        {
            // Conservative padded sphere radius: r_test = r * 1.05 + 0.35 m.
            assert(std::fabs(ComputeDynShadowHizTestRadius(0.0f) - 0.35f) < 1e-5f);
            assert(std::fabs(ComputeDynShadowHizTestRadius(6.0f) - 6.65f) < 1e-5f);
            assert(std::fabs(ComputeDynShadowHizTestRadius(10.0f) - 10.85f) < 1e-5f);

            // Fail-open bypass: player-held, d <= 4.0 m, or d <= radius + 1.5 m -> ALWAYS bypass.
            assert(ShouldBypassDynShadowHizCull(true, 12.0f, 4.0f));   // Torch/Lantern
            assert(ShouldBypassDynShadowHizCull(false, 4.0f, 1.5f));   // d <= 4.0 m
            assert(ShouldBypassDynShadowHizCull(false, 7.5f, 6.0f));   // d == r + 1.5 m
            assert(ShouldBypassDynShadowHizCull(false, 11.0f, 10.0f)); // d < r + 1.5 m
            assert(!ShouldBypassDynShadowHizCull(false, 7.6f, 6.0f));  // outside r + 1.5 m -> eligible
            assert(!ShouldBypassDynShadowHizCull(false, 12.0f, 6.0f)); // distant wall-occluded lamp -> eligible

            // Bootstrap & fail-open decoupling regression (Bug #1):
            // Even when `hiz_fail_open == true` (Frame 0 before first GPU readback, or sharp
            // camera turn), eligible lights MUST STILL submit queries to the GPU (`true`) while
            // never marking themselves occluded (`hiz_blocked == false`, counter reset to 0).
            const bool fail_open_frame0 = true;
            const bool submit_q = ShouldSubmitDynShadowHizQuery(
                /*hiz_cull_enabled=*/true, /*bypass_hiz=*/false, /*balanced_blocked=*/false);
            assert(submit_q);
            const std::uint8_t occ_frame0 =
                UpdateDynShadowHizOcclusionFrames(6u, /*visible=*/false, fail_open_frame0);
            const bool hiz_blocked_frame0 = !fail_open_frame0 && (occ_frame0 >= kDynShadowHizHideFrames);
            assert(occ_frame0 == 0u && !hiz_blocked_frame0);
            assert(!ShouldSubmitDynShadowHizQuery(false, false, false)); // disabled env -> no query
            assert(!ShouldSubmitDynShadowHizQuery(true, true, false));   // bypassed near/player -> no query
            assert(!ShouldSubmitDynShadowHizQuery(true, false, true));   // balanced-blocked NPC -> no query

            // Asymmetric hysteresis: 6 consecutive occluded frames to hide, 0 frames to re-appear!
            std::uint8_t occ = 0u;
            for (int f = 1; f <= 5; ++f) {
                occ = UpdateDynShadowHizOcclusionFrames(occ, /*visible=*/false, /*fail_open=*/false);
                assert(occ == static_cast<std::uint8_t>(f));
                assert(occ < kDynShadowHizHideFrames);
            }
            occ = UpdateDynShadowHizOcclusionFrames(occ, /*visible=*/false, /*fail_open=*/false);
            assert(occ == kDynShadowHizHideFrames); // 6th frame -> occluded!
            assert(UpdateDynShadowHizOcclusionFrames(255u, false, false) == 255u); // saturates cleanly
            // Instant 6 -> 0 reset on visibility (0-frame lag stepping around corner / opening door):
            assert(UpdateDynShadowHizOcclusionFrames(occ, /*visible=*/true, /*fail_open=*/false) == 0u);
            // Instant 6 -> 0 reset on fail-open (camera snap / stale readback / BB_DYN_SHADOW_HIZ_CULL=0):
            assert(UpdateDynShadowHizOcclusionFrames(occ, /*visible=*/false, /*fail_open=*/true) == 0u);

            // Rapid camera turn (`dot < 0.985`, > ~10 deg/frame) and camera teleport (`step > 1.5 m`) guards:
            assert(IsDynShadowHizCameraGuardTriggered(false, true, 1.0f, 0.0f));    // missing basis -> fail-open
            assert(!IsDynShadowHizCameraGuardTriggered(true, false, 0.0f, 100.0f)); // first frame -> no spurious trigger
            assert(!IsDynShadowHizCameraGuardTriggered(true, true, 0.995f, 0.25f)); // smooth walk/turn -> allow
            assert(IsDynShadowHizCameraGuardTriggered(true, true, 0.980f, 0.10f));  // sharp turn -> fail-open!
            assert(IsDynShadowHizCameraGuardTriggered(true, true, 0.999f, 1.60f));  // camera snap/teleport -> fail-open!

            // Env switch `BB_DYN_SHADOW_HIZ_CULL`: default ON, `"0"` disables.
            assert(ParseDynShadowHizCullEnv(nullptr));
            assert(ParseDynShadowHizCullEnv(""));
            assert(ParseDynShadowHizCullEnv("1"));
            assert(!ParseDynShadowHizCullEnv("0"));
        }
    }

    // 7. Issue #62 — Visual-only Moon Phase / Timezone Override schema, allowlist & INI persistence:
    {
        // 7a. Verified 3-bit flag encoding & decoding (eboot.bin 0x04925010 / 0x155f7f8):
        static_assert(BbMoonPhase::OverrideToFlagBits(BbSettings::MoonPhaseMorning) == 0x0u);
        static_assert(BbMoonPhase::OverrideToFlagBits(BbSettings::MoonPhaseEvening) == 0x4u);
        static_assert(BbMoonPhase::OverrideToFlagBits(BbSettings::MoonPhaseNight) == 0x6u);
        static_assert(BbMoonPhase::OverrideToFlagBits(BbSettings::MoonPhaseBloodMoon) == 0x7u);
        static_assert(BbMoonPhase::FlagBitsToVisualPhase(0x0u) == 0);
        static_assert(BbMoonPhase::FlagBitsToVisualPhase(0x4u) == 1);
        static_assert(BbMoonPhase::FlagBitsToVisualPhase(0x6u) == 2);
        static_assert(BbMoonPhase::FlagBitsToVisualPhase(0x7u) == 3);
        static_assert(BbMoonPhase::FlagBitsToVisualPhase(0x2u) == 0); // unknown bits -> Morning fallback

        // 7b. Visual-only return-VMA allowlist (strictly 8 visual sites; rejects EMEVD/TalkESD/debug):
        for (const std::uint64_t vma : BbMoonPhase::Vma::kVisualReturnVmas) {
            assert(BbMoonPhase::IsVisualMoonPhaseReturnVma(vma));
        }
        assert(!BbMoonPhase::IsVisualMoonPhaseReturnVma(0ull));
        assert(!BbMoonPhase::IsVisualMoonPhaseReturnVma(0x02042DB3ull)); // TalkESD AddTalkListData
        assert(!BbMoonPhase::IsVisualMoonPhaseReturnVma(0x014EBBDCull)); // Debug menu
        assert(!BbMoonPhase::IsVisualMoonPhaseReturnVma(0x01399BF0ull)); // IsEventFlag (EMEVD)
        assert(!BbMoonPhase::IsVisualMoonPhaseReturnVma(0x0155F7F3ull)); // call start, not return

        // 7c. Skybox MapPiece rules: Central Yharnam (m24_01) enables exactly 1 of 4 skyboxes per phase:
        for (int phase = 0; phase < 4; ++phase) {
            int cy_sky_on = 0;
            int cw_sky_on = 0;
            for (const auto& r : BbMoonPhase::kVisualSkyboxRules) {
                if (r.entity_id >= 2414010 && r.entity_id <= 2414013 &&
                    BbMoonPhase::ShouldEnableSkyboxRule(r, phase)) {
                    ++cy_sky_on;
                }
                if (r.entity_id >= 2404000 && r.entity_id <= 2404002 &&
                    BbMoonPhase::ShouldEnableSkyboxRule(r, phase)) {
                    ++cw_sky_on;
                }
            }
            assert(cy_sky_on == 1);
            assert(cw_sky_on == 1);
        }
        assert(!BbMoonPhase::ShouldEnableSkyboxRule(BbMoonPhase::kVisualSkyboxRules[0], -1));
        assert(!BbMoonPhase::ShouldEnableSkyboxRule(BbMoonPhase::kVisualSkyboxRules[0], 4));

        // 7d. Setting parsing, clamping & INI roundtrip:
        assert(BbSettings::ClampMoonPhaseOverride(-3) == BbSettings::MoonPhaseStoryDefault);
        assert(BbSettings::ClampMoonPhaseOverride(99) == BbSettings::MoonPhaseBloodMoon);
        assert(BbSettings::ParseMoonPhaseOverride("") == BbSettings::MoonPhaseStoryDefault);
        assert(BbSettings::ParseMoonPhaseOverride("default") == BbSettings::MoonPhaseStoryDefault);
        assert(BbSettings::ParseMoonPhaseOverride("story") == BbSettings::MoonPhaseStoryDefault);
        assert(BbSettings::ParseMoonPhaseOverride("0") == BbSettings::MoonPhaseStoryDefault);
        assert(BbSettings::ParseMoonPhaseOverride("morning") == BbSettings::MoonPhaseMorning);
        assert(BbSettings::ParseMoonPhaseOverride("1") == BbSettings::MoonPhaseMorning);
        assert(BbSettings::ParseMoonPhaseOverride("Evening") == BbSettings::MoonPhaseEvening);
        assert(BbSettings::ParseMoonPhaseOverride("sunset") == BbSettings::MoonPhaseEvening);
        assert(BbSettings::ParseMoonPhaseOverride("2") == BbSettings::MoonPhaseEvening);
        assert(BbSettings::ParseMoonPhaseOverride("NIGHT") == BbSettings::MoonPhaseNight);
        assert(BbSettings::ParseMoonPhaseOverride("3") == BbSettings::MoonPhaseNight);
        assert(BbSettings::ParseMoonPhaseOverride("blood_moon") == BbSettings::MoonPhaseBloodMoon);
        assert(BbSettings::ParseMoonPhaseOverride("bloodmoon") == BbSettings::MoonPhaseBloodMoon);
        assert(BbSettings::ParseMoonPhaseOverride("4") == BbSettings::MoonPhaseBloodMoon);
        assert(BbSettings::ParseMoonPhaseOverride("-10") == BbSettings::MoonPhaseStoryDefault);
        assert(BbSettings::ParseMoonPhaseOverride("42") == BbSettings::MoonPhaseBloodMoon);
        assert(BbSettings::ParseMoonPhaseOverride("invalid_val") == BbSettings::MoonPhaseStoryDefault);

        assert(std::string(BbSettings::MoonPhaseOverrideIniValue(0)) == "default");
        assert(std::string(BbSettings::MoonPhaseOverrideIniValue(1)) == "morning");
        assert(std::string(BbSettings::MoonPhaseOverrideIniValue(2)) == "evening");
        assert(std::string(BbSettings::MoonPhaseOverrideIniValue(3)) == "night");
        assert(std::string(BbSettings::MoonPhaseOverrideIniValue(4)) == "blood_moon");

        assert(s.moon_phase_override.load() == BbSettings::MoonPhaseStoryDefault);
        s.moon_phase_override.store(BbSettings::MoonPhaseBloodMoon);
        BbSettings::Save();
        const std::string saved_moon = Read(path);
        assert(saved_moon.find("moon_phase_override=blood_moon\n") != std::string::npos);
        s.moon_phase_override.store(BbSettings::MoonPhaseStoryDefault);
        BbSettings::Load();
        assert(s.moon_phase_override.load() == BbSettings::MoonPhaseBloodMoon);
        s.moon_phase_override.store(BbSettings::MoonPhaseStoryDefault);
        BbSettings::Save();

        // 7e. Verified native VMAs, loading-screen state, Sky Objects, Sky SFX & Hunter's Dream Fire (m21_00):
        static_assert(BbMoonPhase::Vma::SetEntityDisp == 0x013CA580ull);
        static_assert(BbMoonPhase::Vma::SetObjEnable == 0x013CABD0ull);
        static_assert(BbMoonPhase::Vma::DeleteMapSfx == 0x01315E50ull);
        static_assert(BbMoonPhase::Vma::CreateMapSfx == 0x01315FA0ull);
        // MenuMan+0x804 load_state stays 3 (closed) after first load; must NEVER read as loading:
        static_assert(!BbMoonPhase::IsLoadingScreenActive(true, 0u, true, 3u));
        static_assert(!BbMoonPhase::IsLoadingScreenActive(true, 1u, true, 3u));
        static_assert(BbMoonPhase::IsLoadingScreenActive(true, 0u, true, 1u));
        static_assert(BbMoonPhase::IsLoadingScreenActive(true, 0u, true, 2u));
        static_assert(!BbMoonPhase::IsLoadingScreenActive(true, 0u, true, 0u));
        static_assert(BbMoonPhase::IsLoadingScreenActive(true, 1u, true, 0u));
        static_assert(!BbMoonPhase::IsLoadingScreenActive(true, 0u, false, 0u));
        static_assert(BbMoonPhase::IsLoadingScreenActive(true, 1u, false, 0u));
        static_assert(!BbMoonPhase::IsLoadingScreenActive(false, 1u, false, 0u));
        // ComputeDesiredGparamHookPhase: m21_00 Dream Fire selects calm (0) vs burning (3) when moon==Default;
        // explicit moon_phase_override takes priority, and dream_fire never leaks outside m21_00:
        static_assert(BbMoonPhase::ComputeDesiredGparamHookPhase(0, 0, 0x15000000u) == -1);
        static_assert(BbMoonPhase::ComputeDesiredGparamHookPhase(0, 1, 0x15000000u) == 0);
        static_assert(BbMoonPhase::ComputeDesiredGparamHookPhase(0, 2, 0x15000000u) == 3);
        static_assert(BbMoonPhase::ComputeDesiredGparamHookPhase(0, 2, 0x18010000u) == -1);
        static_assert(BbMoonPhase::ComputeDesiredGparamHookPhase(1, 2, 0x15000000u) == 0);
        static_assert(BbMoonPhase::ComputeDesiredGparamHookPhase(4, 1, 0x15000000u) == 3);
        // m21_00 Sky Objects enable exactly 2 objects (1 moon + 1 sky) per phase, mutually exclusive:
        for (int phase = 0; phase < 4; ++phase) {
            int dream_obj_on = 0;
            for (const auto& r : BbMoonPhase::kVisualSkyObjectRules) {
                if (r.packed_map == BbMoonPhase::Vma::PackedMapHuntersDream &&
                    BbMoonPhase::ShouldEnableSkyboxRule(r, phase)) {
                    ++dream_obj_on;
                }
            }
            assert(dream_obj_on == 2);
        }
        // Yahar'gul Blood Moon object 2801000 is enabled strictly on phase 3 (Blood Moon):
        assert(!BbMoonPhase::ShouldEnableSkyboxRule(BbMoonPhase::kVisualSkyObjectRules[0], 0));
        assert(!BbMoonPhase::ShouldEnableSkyboxRule(BbMoonPhase::kVisualSkyObjectRules[0], 2));
        assert(BbMoonPhase::ShouldEnableSkyboxRule(BbMoonPhase::kVisualSkyObjectRules[0], 3));
        // Central Yharnam sky lightshaft SFX: 2413350 strictly Night (2), 2413380 strictly Blood Moon (3):
        for (const auto& r : BbMoonPhase::kVisualSkySfxRules) {
            if (r.entity_id == 2413350) {
                assert(!BbMoonPhase::ShouldEnableSkyboxRule(r, 0));
                assert(BbMoonPhase::ShouldEnableSkyboxRule(r, 2));
                assert(!BbMoonPhase::ShouldEnableSkyboxRule(r, 3));
            }
            if (r.entity_id == 2413380) {
                assert(!BbMoonPhase::ShouldEnableSkyboxRule(r, 2));
                assert(BbMoonPhase::ShouldEnableSkyboxRule(r, 3));
            }
        }
        // Hunter's Dream Fire setting parsing, clamping & INI roundtrip:
        assert(BbSettings::ClampDreamFireOverride(-2) == BbSettings::DreamFireStoryDefault);
        assert(BbSettings::ClampDreamFireOverride(9) == BbSettings::DreamFireOn);
        assert(BbSettings::ParseDreamFireOverride("") == BbSettings::DreamFireStoryDefault);
        assert(BbSettings::ParseDreamFireOverride("default") == BbSettings::DreamFireStoryDefault);
        assert(BbSettings::ParseDreamFireOverride("story") == BbSettings::DreamFireStoryDefault);
        assert(BbSettings::ParseDreamFireOverride("0") == BbSettings::DreamFireStoryDefault);
        assert(BbSettings::ParseDreamFireOverride("off") == BbSettings::DreamFireOff);
        assert(BbSettings::ParseDreamFireOverride("calm") == BbSettings::DreamFireOff);
        assert(BbSettings::ParseDreamFireOverride("1") == BbSettings::DreamFireOff);
        assert(BbSettings::ParseDreamFireOverride("on") == BbSettings::DreamFireOn);
        assert(BbSettings::ParseDreamFireOverride("burning") == BbSettings::DreamFireOn);
        assert(BbSettings::ParseDreamFireOverride("2") == BbSettings::DreamFireOn);
        assert(BbSettings::ParseDreamFireOverride("garbage") == BbSettings::DreamFireStoryDefault);
        assert(std::string(BbSettings::DreamFireOverrideIniValue(0)) == "default");
        assert(std::string(BbSettings::DreamFireOverrideIniValue(1)) == "off");
        assert(std::string(BbSettings::DreamFireOverrideIniValue(2)) == "on");

        assert(s.dream_fire_override.load() == BbSettings::DreamFireStoryDefault);
        s.dream_fire_override.store(BbSettings::DreamFireOn);
        BbSettings::Save();
        const std::string saved_fire = Read(path);
        assert(saved_fire.find("dream_fire_override=on\n") != std::string::npos);
        s.dream_fire_override.store(BbSettings::DreamFireStoryDefault);
        BbSettings::Load();
        assert(s.dream_fire_override.load() == BbSettings::DreamFireOn);
        s.dream_fire_override.store(BbSettings::DreamFireStoryDefault);
        BbSettings::Save();
    }

    // Unified Draw & MDI Bisector: kFilterAllEverything (7) first in combo + compute-skip auto-reset.
    {
        static_assert(BbUnifiedBisect::kFilterCount == 8);
        static_assert(BbUnifiedBisect::kFilterAllEverything == 7);
        static_assert(BbUnifiedBisect::ComboIndexToFilter(0) ==
                      BbUnifiedBisect::kFilterAllEverything);
        static_assert(BbUnifiedBisect::FilterToComboIndex(BbUnifiedBisect::kFilterAllEverything) ==
                      0);
        BbSettings::Values bcfg{};
        assert(!BbUnifiedBisect::IsAllDrawsFilterActive(bcfg));
        assert(!BbUnifiedBisect::IsAllEverythingActive(bcfg));
        // Default ALL DRAWS respects user's GPU-Driven toggles (does NOT force Legacy unless opted in).
        BbUnifiedBisect::ApplyMode(bcfg, true, BbUnifiedBisect::kFilterAllEverything, true);
        assert(BbUnifiedBisect::IsAllDrawsFilterActive(bcfg));
        assert(!BbUnifiedBisect::IsAllEverythingActive(bcfg));
        bcfg.dbg_bisect_all_force_legacy.store(true);
        assert(BbUnifiedBisect::IsAllEverythingActive(bcfg));
        bcfg.dbg_bisect_skip_static_gbuf_mdi.store(true);
        bcfg.dbg_bisect_skip_skin_gbuf_mdi.store(true);
        bcfg.dbg_bisect_skip_clustered_lights.store(true);
        bcfg.dbg_bisect_skip_shadow_mdi.store(true);
        bcfg.dbg_bisect_skip_native_ao.store(true);
        bcfg.dbg_bisect_skip_native_ssr.store(true);
        bcfg.dbg_bisect_skip_skin_vel.store(true);
        BbUnifiedBisect::ApplyMode(bcfg, true, BbUnifiedBisect::kFilterStaticGbufMdi, true);
        assert(!BbUnifiedBisect::IsAllDrawsFilterActive(bcfg));
        assert(!BbUnifiedBisect::IsAllEverythingActive(bcfg));
        assert(!bcfg.dbg_bisect_all_force_legacy.load() &&
               !bcfg.dbg_bisect_skip_static_gbuf_mdi.load() &&
               !bcfg.dbg_bisect_skip_skin_gbuf_mdi.load() &&
               !bcfg.dbg_bisect_skip_clustered_lights.load() &&
               !bcfg.dbg_bisect_skip_shadow_mdi.load() &&
               !bcfg.dbg_bisect_skip_native_ao.load() &&
               !bcfg.dbg_bisect_skip_native_ssr.load() &&
               !bcfg.dbg_bisect_skip_skin_vel.load());
        BbUnifiedBisect::ApplyMode(bcfg, false, BbUnifiedBisect::kFilterAllEverything, true);
        assert(!BbUnifiedBisect::IsMasterEnabled(bcfg));
        assert(!BbUnifiedBisect::IsAllEverythingActive(bcfg));
    }

    // Unified guest memory & world-state primitives (Phase 3: bb_guest_mem.h + bb_world_state.h).
    {
        // Single-argument MenuMan + 0x804 loading state invariant: strictly 1 or 2 (NEVER 3!).
        static_assert(!BbWorldState::IsLoadingScreenActive(0u));
        static_assert(BbWorldState::IsLoadingScreenActive(1u));
        static_assert(BbWorldState::IsLoadingScreenActive(2u));
        static_assert(!BbWorldState::IsLoadingScreenActive(3u));
        static_assert(!BbWorldState::IsLoadingScreenActive(4u));
        // Combined NowLoadingOpenFlag + MenuMan + 0x804 checks:
        static_assert(!BbWorldState::IsLoadingScreenActive(true, 0u, true, 0u));
        static_assert(BbWorldState::IsLoadingScreenActive(true, 0u, true, 1u));
        static_assert(BbWorldState::IsLoadingScreenActive(true, 0u, true, 2u));
        static_assert(!BbWorldState::IsLoadingScreenActive(true, 1u, true, 3u)); // 3 = closed stays 3 in gameplay
        static_assert(BbWorldState::IsLoadingScreenActive(true, 1u, true, 0u));
        static_assert(BbWorldState::IsLoadingScreenActive(true, 1u, false, 0u));
        static_assert(!BbWorldState::IsLoadingScreenActive(false, 1u, false, 0u));
        static_assert(BbWorldState::Vma::kMenuManPtrVma == 0x05562878ull);
        static_assert(BbWorldState::Vma::kMenuManLoadStateOff == 0x804ull);
        static_assert(BbWorldState::Vma::kWorldChrManVma == 0x0553E878ull);
        static_assert(BbWorldState::Vma::kFieldAreaVma == 0x0553B148ull);
        static_assert(BbWorldState::Vma::kSoloParamRepoVma == 0x05540340ull);

        // SafeRead / SafeReadBytes / SafeReadPtr / SafeReadAt / IsReadableRange on valid & invalid addrs:
        std::uint64_t val_src = 0x1122334455667788ull;
        std::uint64_t val_dst = 0u;
        assert(BbGuestMem::SafeRead(reinterpret_cast<std::uintptr_t>(&val_src), val_dst));
        assert(val_dst == val_src);

        std::uint8_t raw_buf[8]{};
        assert(BbGuestMem::SafeReadBytes(reinterpret_cast<std::uintptr_t>(&val_src), raw_buf,
                                         sizeof(raw_buf)));
        assert(std::memcmp(raw_buf, &val_src, sizeof(raw_buf)) == 0);
        assert(BbGuestMem::SafeReadBytes(0u, nullptr, 0u)); // zero-length no-op

        std::uintptr_t ptr_holder = reinterpret_cast<std::uintptr_t>(&val_src);
        std::uintptr_t ptr_out = 0u;
        assert(BbGuestMem::SafeReadPtr(reinterpret_cast<std::uintptr_t>(&ptr_holder), ptr_out));
        assert(ptr_out == ptr_holder);

        std::uintptr_t null_holder = 0u;
        ptr_out = 0x12345u;
        assert(!BbGuestMem::SafeReadPtr(reinterpret_cast<std::uintptr_t>(&null_holder), ptr_out));
        assert(ptr_out == 0u);

        struct Pair {
            std::uint32_t a;
            std::uint32_t b;
        } pair{0xCAFEBABEu, 0xDEADBEEFu};
        std::uint32_t out_b = 0u;
        assert(BbGuestMem::SafeReadAt(reinterpret_cast<std::uintptr_t>(&pair), offsetof(Pair, b),
                                      out_b));
        assert(out_b == 0xDEADBEEFu);

        // Null, low-page, non-canonical, and unmapped high addresses MUST fail cleanly without faulting:
        std::uint64_t bad_out = 0xABCDu;
        assert(!BbGuestMem::SafeRead(0u, bad_out));
        assert(!BbGuestMem::SafeRead(0x100u, bad_out));
        assert(!BbGuestMem::SafeRead(static_cast<std::uintptr_t>(0xFFFF800000000000ull), bad_out));
        assert(!BbGuestMem::SafeRead(static_cast<std::uintptr_t>(0x00007FFFDEAD0000ull), bad_out));
        assert(!BbGuestMem::IsReadableRange(0u, 8u));
        assert(!BbGuestMem::IsReadableRange(static_cast<std::uintptr_t>(0x00007FFFDEAD0000ull), 16u));
        assert(BbGuestMem::IsReadableRange(reinterpret_cast<std::uintptr_t>(&pair), sizeof(pair)));

        // SafeWrite / SafeWriteBytes / SafeWriteAt on valid writable memory & invalid addresses:
        std::uint64_t write_target = 0x1111222233334444ull;
        const std::uint64_t write_new = 0xAABBCCDDEEFF0011ull;
        assert(BbGuestMem::SafeWrite(reinterpret_cast<std::uintptr_t>(&write_target), write_new));
        assert(write_target == write_new);
        assert(BbGuestMem::SafeWriteBytes(0u, nullptr, 0u)); // zero-length no-op
        assert(!BbGuestMem::SafeWrite(0u, write_new));
        assert(!BbGuestMem::SafeWrite(0x100u, write_new));
        assert(!BbGuestMem::SafeWrite(static_cast<std::uintptr_t>(0xFFFF800000000000ull), write_new));
        assert(!BbGuestMem::SafeWrite(static_cast<std::uintptr_t>(0x00007FFFDEAD0000ull), write_new));
        const std::uint32_t new_b = 0x12345678u;
        assert(BbGuestMem::SafeWriteAt(reinterpret_cast<std::uintptr_t>(&pair), offsetof(Pair, b),
                                       new_b));
        assert(pair.b == new_b);

#ifndef _WIN32
        // Write-fault safety on read-only protected page & middle-page hole detection in IsReadableRange:
        const std::size_t page_sz = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
        void* ro_mem = ::mmap(nullptr, page_sz, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(ro_mem != MAP_FAILED);
        auto* ro_u64 = static_cast<std::uint64_t*>(ro_mem);
        *ro_u64 = 0x5566778899AABBCCull;
        assert(::mprotect(ro_mem, page_sz, PROT_READ) == 0);
        std::uint64_t ro_read = 0u;
        assert(BbGuestMem::SafeRead(reinterpret_cast<std::uintptr_t>(ro_u64), ro_read));
        assert(ro_read == 0x5566778899AABBCCull);
        const std::uint64_t ro_attempt = 0xDEADC0DEDEADC0DEull;
        assert(!BbGuestMem::SafeWrite(reinterpret_cast<std::uintptr_t>(ro_u64), ro_attempt));
        assert(*ro_u64 == 0x5566778899AABBCCull);
        assert(::munmap(ro_mem, page_sz) == 0);

        void* span_mem = ::mmap(nullptr, 3u * page_sz, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        assert(span_mem != MAP_FAILED);
        const auto span_base = reinterpret_cast<std::uintptr_t>(span_mem);
        assert(BbGuestMem::IsReadableRange(span_base, 3u * page_sz));
        assert(::mprotect(static_cast<std::uint8_t*>(span_mem) + page_sz, page_sz, PROT_NONE) == 0);
        assert(BbGuestMem::IsReadableRange(span_base, page_sz));
        assert(BbGuestMem::IsReadableRange(span_base + 2u * page_sz, page_sz));
        assert(!BbGuestMem::IsReadableRange(span_base, 3u * page_sz));
        assert(!BbGuestMem::IsReadableRange(span_base + page_sz - 4u, 8u));
        assert(!BbGuestMem::IsReadableRange(span_base + page_sz, page_sz));
        assert(::munmap(span_mem, 3u * page_sz) == 0);
#endif
    }

    // Engine correctness & loading cadence tests (bbport_engine_fixes + bbport_fast_load):
    {
        // 1. Loading map-parts budget & inter-area wait cadence (cutscene-safe).
        assert(BbFastLoad::MapParts::ComputeBudget(false, false) == 20);
        assert(BbFastLoad::MapParts::ComputeBudget(true, false) == 0x7fffffff);
        assert(BbFastLoad::MapParts::ComputeBudget(true, true) == 20);
        assert(BbFastLoad::AreaWait::ComputeFloor(false, false) == 0.0f);
        assert(std::fabs(BbFastLoad::AreaWait::ComputeFloor(true, false) - (1.0f / 30.0f)) < 1e-6f);
        assert(BbFastLoad::AreaWait::ComputeFloor(true, true) == 0.0f);

        // 2. Havok AI NavMesh changed-faces deferred-free queue.
        BbEngineFixes::NavFaces::OutgrownQueue q;
        assert(!q.HasPending());
        BbEngineFixes::NavFaces::Table t{0x10002000ull, 4, 8u};
        assert(BbEngineFixes::NavFaces::Owns(t));
        assert(q.Keep(0x10000000ull, t, 32u));
        assert(!BbEngineFixes::NavFaces::Owns(t));
        assert((t.capacity & BbEngineFixes::NavFaces::kNotOwn) != 0u);
        assert(!q.Keep(0x10000000ull, t, 32u)); // second keep on non-owned table is a no-op
        assert(q.HasPending());
        std::vector<BbEngineFixes::NavFaces::Block> freed;
        const std::size_t n = q.LetGo([&](const BbEngineFixes::NavFaces::Block& b) {
            freed.push_back(b);
        });
        assert(n == 1u && freed.size() == 1u);
        assert(freed[0].allocator == 0x10000000ull);
        assert(freed[0].data == 0x10002000ull);
        assert(freed[0].bytes == 256u);
        assert(!q.HasPending());
        assert(q.LetGo([](const BbEngineFixes::NavFaces::Block&) { assert(false); }) == 0u);

        // 3. Distant Characters Smooth animation rate & co-op automatic fallback.
        using namespace BbEngineFixes::DistantChr;
        assert(WantEveryFrame(true, 0u));
        assert(!WantEveryFrame(true, 1u));
        assert(!WantEveryFrame(false, 0u));
        assert(ComputeNearestCount(kGame, true) == kEvery);
        assert(ComputeNearestCount(kEvery, true) == kEvery);
        assert(ComputeNearestCount(kEvery, false) == kGame);
        assert(ComputeNearestCount(kGame, false) == kGame);
        assert(ComputeNearestCount(42, true) == 42);  // preserve custom/debug override
        assert(ComputeNearestCount(42, false) == 42);

        // 4. Area Light Angles stub & site pattern encoding (pure byte-level check, no PROT_EXEC).
        std::uint8_t site0[BbEngineFixes::LightAngles::kSiteBytes]{};
        BbEngineFixes::LightAngles::SiteExpectedBytes(0u, site0);
        assert(site0[0] == 0xc5 && site0[3] == 0xc0 && site0[12] == 0xc8);
        std::uint8_t site5[BbEngineFixes::LightAngles::kSiteBytes]{};
        BbEngineFixes::LightAngles::SiteExpectedBytes(5u, site5);
        assert(site5[3] == 0xe8);
        std::uint8_t stub_buf[BbEngineFixes::LightAngles::kStubBytes]{};
        std::uint32_t dummy_counter = 0u;
        const std::size_t emitted = BbEngineFixes::LightAngles::EmitStub(
            stub_buf, 0x801000000ull, 5u, 0x801000000ull - 16ull, 0x8022de419ull + 13ull,
            &dummy_counter);
        assert(emitted == BbEngineFixes::LightAngles::kStubBytes);
        assert(stub_buf[0] == 0xc5 && stub_buf[3] == 0xe8 && stub_buf[61] == 0xe9);
        std::uint8_t jmp_buf[BbEngineFixes::LightAngles::kSiteBytes]{};
        assert(BbEngineFixes::LightAngles::EmitJump(jmp_buf, 0x8022de419ull, 0x801000000ull));
        assert(jmp_buf[0] == 0xe9 && jmp_buf[5] == 0x0f);

        // 5. distant_characters_smooth INI save/load round-trip.
        BbSettings::Get().distant_characters_smooth = false;
        BbSettings::Save();
        assert(Read(path).find("distant_characters_smooth=0\n") != std::string::npos);
        BbSettings::Get().distant_characters_smooth = true;
        BbSettings::Load();
        assert(!BbSettings::Get().distant_characters_smooth.load());
        BbSettings::Get().distant_characters_smooth = true;
        BbSettings::Save();
        assert(Read(path).find("distant_characters_smooth=1\n") != std::string::npos);
    }

    // Stage 1 (v1.3.9-beta): Native Volumetric Froxel Fog settings persistence & Bisector reset.
    assert(s.volumetric_fog.load() == 0);
    assert(BbSettings::EffectiveVolumetricFogMode() == 0);
    assert(BbSettings::EffectiveVolumetricFogIntensityPercent() == 100);
    BbSettings::SetVolumetricFogMode(2);
    BbSettings::SetVolumetricFogIntensityPercent(270);
    BbSettings::Save();
    assert(Read(path).find("volumetric_fog=2\n") != std::string::npos);
    assert(Read(path).find("volumetric_fog_intensity=2.70\n") != std::string::npos);
    s.volumetric_fog = 0;
    s.volumetric_fog_intensity = 1.00f;
    BbSettings::Load();
    assert(s.volumetric_fog.load() == 2);
    assert(BbSettings::EffectiveVolumetricFogMode() == 2);
    assert(BbSettings::EffectiveVolumetricFogIntensityPercent() == 270);
    BbSettings::SetVolumetricFogIntensityPercent(0);
    assert(BbSettings::EffectiveVolumetricFogIntensityPercent() == 0);
    BbSettings::SetVolumetricFogIntensityPercent(350);
    assert(BbSettings::EffectiveVolumetricFogIntensityPercent() == 300);
    setenv("BB_VOLUMETRIC_FOG", "subtle", 1);
    BbSettings::Load();
    assert(s.volumetric_fog.load() == 1);
    unsetenv("BB_VOLUMETRIC_FOG");
    BbSettings::SetVolumetricFogMode(0);
    BbSettings::SetVolumetricFogIntensityPercent(100);
    BbSettings::Save();
    assert(Read(path).find("volumetric_fog=0\n") != std::string::npos);
    s.dbg_bisect_skip_volumetric_fog = true;
    BbUnifiedBisect::ResetAllDrawsTempToggles(s);
    assert(!s.dbg_bisect_skip_volumetric_fog.load());

    // Stage 3C+3D (v1.3.9-beta): Separated Hardware RTAO, unified Reflections/GI UI & standardized Debug Views.
    s.hw_rt_available.store(true, std::memory_order_release);
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetOff);
    BbSettings::SetAoMode(2);
    BbSettings::SetAoAlgorithm(3); // Auto-promotes Off -> Custom
    assert(BbSettings::EffectiveRtPreset() == BbSettings::Values::RtPresetCustom);
    assert(BbSettings::EffectiveAoAlgorithm() == 3);
    assert(BbSettings::EffectiveRtaoEnabled());
    BbSettings::Save();
    assert(Read(path).find("ao_algo=rtao\n") != std::string::npos);
    assert(Read(path).find("rt_preset=custom\n") != std::string::npos);
    s.ao_algo.store(1, std::memory_order_relaxed);
    BbSettings::Load();
    assert(s.ao_algo.load() == 3);
    assert(BbSettings::EffectiveRtPreset() == BbSettings::Values::RtPresetCustom);
    // Graceful non-RT fallback: RTAO falls back to VBAO and preset falls back to Off when hw_rt_available is false.
    s.hw_rt_available.store(false, std::memory_order_release);
    assert(BbSettings::EffectiveRtPreset() == BbSettings::Values::RtPresetOff);
    assert(!BbSettings::IsRtPresetManaged());
    assert(BbSettings::EffectiveAoAlgorithm() == 1);
    assert(!BbSettings::EffectiveRtaoEnabled());
    s.hw_rt_available.store(true, std::memory_order_release);

    // Master Ray Tracing preset & locking contract (PT-1A):
    // 1) Start from custom raster preferences; toggling Off -> Hybrid Low/Med/High -> Off MUST restore them untouched.
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetOff);
    BbSettings::SetAoMode(2);
    BbSettings::SetAoAlgorithm(2); // XeGTAO saved raster AO
    BbSettings::SetDynamicShadowsMode(3); // Enhanced (Balanced) saved raster DynSh
    BbSettings::SetReflectionsUiIndex(1); // SSR Standard saved raster Reflections
    BbSettings::SetGiUiIndex(1);          // SSGI saved raster GI
    s.shadow_quality.store(2, std::memory_order_relaxed);
    assert(BbSettings::EffectiveRtPreset() == BbSettings::Values::RtPresetOff);
    assert(!BbSettings::IsRtPresetManaged());
    assert(BbSettings::EffectiveRtShadowsMode() == 0);
    assert(BbSettings::EffectiveRtReflectionsMode() == 0);
    assert(BbSettings::EffectiveRtGiMode() == 0);
    assert(BbSettings::EffectiveAoAlgorithm() == 2);
    assert(BbSettings::EffectiveDynamicShadowsMode() == 3);
    assert(BbSettings::EffectiveSsrMode() == 1);
    assert(BbSettings::EffectiveSsgiPercent() > 0);

    // 2) Hybrid: Low (0.25x) -> RT Shadows Low, RT Reflections Low, RT-GI Low, XeGTAO, DynSh auto
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetHybridLow);
    assert(BbSettings::EffectiveRtPreset() == BbSettings::Values::RtPresetHybridLow);
    assert(BbSettings::IsRtPresetManaged());
    assert(std::strcmp(BbSettings::RtPresetAutoLabel(BbSettings::Values::RtPresetHybridLow), "Auto: RT (Low)") == 0);
    assert(BbSettings::EffectiveRtShadowsMode() == 1);
    assert(BbSettings::EffectiveRtReflectionsMode() == 1);
    assert(BbSettings::EffectiveReflectionsUiIndex() == 3);
    assert(BbSettings::EffectiveSsrMode() == 0);
    assert(BbSettings::EffectiveAoMode() == 2);
    assert(BbSettings::EffectiveAoAlgorithm() == 2);
    assert(!BbSettings::EffectiveRtaoEnabled());
    assert(BbSettings::EffectiveRtGiMode() == 1);
    assert(BbSettings::EffectiveSsgiPercent() == 0);
    assert(BbSettings::EffectiveGiUiIndex() == 2);
    assert(BbSettings::EffectiveDynamicShadowsMode() == 1);

    // 3) Hybrid: Medium (0.50x) -> RT Shadows Med, RT Reflections Med, RTAO Fused, RT-GI Med
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetHybridMedium);
    assert(BbSettings::IsRtPresetManaged());
    assert(std::strcmp(BbSettings::RtPresetAutoLabel(BbSettings::Values::RtPresetHybridMedium), "Auto: RT (Medium)") == 0);
    assert(BbSettings::EffectiveRtShadowsMode() == 2);
    assert(BbSettings::EffectiveRtReflectionsMode() == 2);
    assert(BbSettings::EffectiveReflectionsUiIndex() == 4);
    assert(BbSettings::EffectiveAoAlgorithm() == 3);
    assert(BbSettings::EffectiveRtaoEnabled());
    assert(BbSettings::EffectiveRtGiMode() == 2);
    assert(BbSettings::EffectiveGiUiIndex() == 3);

    // 4) Hybrid: High (1.00x) -> RT Shadows High, RT Reflections High, RTAO Fused, RT-GI High
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetHybridHigh);
    assert(BbSettings::IsRtPresetManaged());
    assert(std::strcmp(BbSettings::RtPresetAutoLabel(BbSettings::Values::RtPresetHybridHigh), "Auto: RT (High)") == 0);
    assert(BbSettings::EffectiveRtShadowsMode() == 3);
    assert(BbSettings::EffectiveRtReflectionsMode() == 3);
    assert(BbSettings::EffectiveReflectionsUiIndex() == 5);
    assert(BbSettings::EffectiveAoAlgorithm() == 3);
    assert(BbSettings::EffectiveRtGiMode() == 3);
    assert(BbSettings::EffectiveGiUiIndex() == 4);
    // Shadow Quality = Off must still suppress RT Shadows & Dynamic Shadows cleanly under managed presets.
    s.shadow_quality.store(0, std::memory_order_relaxed);
    assert(BbSettings::EffectiveRtShadowsMode() == 0);
    assert(BbSettings::EffectiveDynamicShadowsMode() == 0);
    assert(BbSettings::EffectiveRtReflectionsMode() == 3);
    s.shadow_quality.store(2, std::memory_order_relaxed);

    // 5) Persistence round-trip for Hybrid: High
    BbSettings::Save();
    assert(Read(path).find("rt_preset=hybrid_high\n") != std::string::npos);
    s.rt_preset.store(BbSettings::Values::RtPresetOff, std::memory_order_relaxed);
    BbSettings::Load();
    assert(BbSettings::EffectiveRtPreset() == BbSettings::Values::RtPresetHybridHigh);

    // 6) Returning Hybrid: High -> Off restores original saved raster settings untouched!
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetOff);
    assert(!BbSettings::IsRtPresetManaged());
    assert(BbSettings::EffectiveRtShadowsMode() == 0);
    assert(BbSettings::EffectiveRtReflectionsMode() == 0);
    assert(BbSettings::EffectiveRtGiMode() == 0);
    assert(BbSettings::EffectiveAoAlgorithm() == 2);
    assert(BbSettings::EffectiveDynamicShadowsMode() == 3);
    assert(BbSettings::EffectiveSsrMode() == 1);
    assert(BbSettings::EffectiveSsgiPercent() > 0);

    // 7) Transitioning Managed (Hybrid: High) -> Custom seeds individual RT fields from Hybrid: High
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetHybridHigh);
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetCustom);
    assert(!BbSettings::IsRtPresetManaged());
    assert(BbSettings::EffectiveRtPreset() == BbSettings::Values::RtPresetCustom);
    assert(BbSettings::EffectiveRtShadowsMode() == 3);
    assert(BbSettings::EffectiveRtReflectionsMode() == 3);
    assert(BbSettings::EffectiveAoAlgorithm() == 3);
    assert(BbSettings::EffectiveRtGiMode() == 3);
    // Turning Off from Custom guarantees 0 RT (including RTAO falling back cleanly to VBAO)
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetOff);
    assert(BbSettings::EffectiveRtShadowsMode() == 0);
    assert(BbSettings::EffectiveRtReflectionsMode() == 0);
    assert(BbSettings::EffectiveRtGiMode() == 0);
    assert(!BbSettings::EffectiveRtaoEnabled());
    assert(BbSettings::EffectiveAoAlgorithm() == 1);

    // 8) Stage PT-3C: Path Tracing presets (Low / Medium / High) lock dependent raster/hybrid passes,
    //    auto-enable Align Sun/Moon + 0% Baked Lightmaps + Full ReSTIR DI, persist via bbport.ini,
    //    restore saved raster settings on -> Off, and seed Hybrid fields on -> Custom.
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetOff);
    BbSettings::SetAoMode(2);
    BbSettings::SetAoAlgorithm(2);        // XeGTAO saved raster AO
    BbSettings::SetDynamicShadowsMode(3); // Enhanced (Balanced) saved raster DynSh
    BbSettings::SetReflectionsUiIndex(1); // SSR Standard saved raster Reflections
    BbSettings::SetGiUiIndex(1);          // SSGI saved raster GI
    s.pcss_shadows.store(true, std::memory_order_relaxed);
    s.contact_shadows.store(true, std::memory_order_relaxed);
    s.shadow_quality.store(2, std::memory_order_relaxed);

    BbSettings::SetRtPreset(BbSettings::Values::RtPresetPathLow);
    assert(BbSettings::EffectiveRtPreset() == BbSettings::Values::RtPresetPathLow);
    assert(BbSettings::IsRtPresetManaged());
    assert(BbSettings::IsPathTracingPreset());
    assert(std::strcmp(BbSettings::RtPresetName(BbSettings::Values::RtPresetPathLow), "path_low") == 0);
    assert(std::strcmp(BbSettings::RtPresetAutoLabel(BbSettings::Values::RtPresetPathLow), "Auto: PT (Low)") == 0);
    assert(BbSettings::EffectiveRtPathTracerMode() == 1);
    assert(BbSettings::EffectiveRtShadowsMode() == 1);
    assert(BbSettings::EffectiveDynamicShadowsMode() == 1);
    assert(BbSettings::EffectiveAoMode() == 0 && BbSettings::EffectiveAoAlgorithm() == 0 &&
           !BbSettings::EffectiveRtaoEnabled());
    assert(BbSettings::EffectiveRtReflectionsMode() == 0 && BbSettings::EffectiveSsrMode() == 0);
    assert(BbSettings::EffectiveRtGiMode() == 0 && BbSettings::EffectiveSsgiPercent() == 0);
    assert(!BbSettings::EffectivePcssShadows() && !BbSettings::EffectiveContactShadows());
    assert(BbSettings::EffectiveAlignSunMoon());
    assert(BbSettings::EffectiveBakedLightmapScale() == 0.0f);
    assert(BbSettings::EffectiveRtRestirDiMode() == 2);

    BbSettings::SetRtPreset(BbSettings::Values::RtPresetPathMedium);
    assert(BbSettings::IsPathTracingPreset());
    assert(std::strcmp(BbSettings::RtPresetAutoLabel(BbSettings::Values::RtPresetPathMedium), "Auto: PT (Medium)") == 0);
    assert(BbSettings::EffectiveRtPathTracerMode() == 2);
    assert(BbSettings::EffectiveRtShadowsMode() == 2);

    BbSettings::SetRtPreset(BbSettings::Values::RtPresetPathHigh);
    assert(BbSettings::IsPathTracingPreset());
    assert(std::strcmp(BbSettings::RtPresetAutoLabel(BbSettings::Values::RtPresetPathHigh), "Auto: PT (High)") == 0);
    assert(BbSettings::EffectiveRtPathTracerMode() == 3);
    assert(BbSettings::EffectiveRtShadowsMode() == 3);
    // P1-08: Path Tracing strips 100% of baked lightmaps, so Shadow Quality = Off is automatically
    // elevated to Default (2) to keep Moon RT Shadows active and prevent indoor light flooding.
    s.shadow_quality.store(0, std::memory_order_relaxed);
    assert(BbSettings::EffectiveRtPathTracerMode() == 3);
    assert(BbSettings::EffectiveShadowQuality() == 2);
    assert(BbSettings::EffectiveRtShadowsMode() == 3);
    s.shadow_quality.store(2, std::memory_order_relaxed);

    // Persistence round-trip for Path Tracing: High
    BbSettings::Save();
    assert(Read(path).find("rt_preset=path_high\n") != std::string::npos);
    s.rt_preset.store(BbSettings::Values::RtPresetOff, std::memory_order_relaxed);
    BbSettings::Load();
    assert(BbSettings::EffectiveRtPreset() == BbSettings::Values::RtPresetPathHigh);
    assert(BbSettings::EffectiveRtPathTracerMode() == 3);

    // Path Tracing: High -> Off restores saved raster settings untouched!
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetOff);
    assert(!BbSettings::IsRtPresetManaged());
    assert(!BbSettings::IsPathTracingPreset());
    assert(BbSettings::EffectiveRtPathTracerMode() == 0);
    assert(BbSettings::EffectiveAoAlgorithm() == 2);
    assert(BbSettings::EffectiveDynamicShadowsMode() == 3);
    assert(BbSettings::EffectiveSsrMode() == 1);
    assert(BbSettings::EffectiveSsgiPercent() > 0);
    assert(BbSettings::EffectivePcssShadows() && BbSettings::EffectiveContactShadows());

    // Path Tracing: High -> Custom seeds Hybrid High fields & disables Path Tracing cleanly
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetPathHigh);
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetCustom);
    assert(!BbSettings::IsPathTracingPreset());
    assert(BbSettings::EffectiveRtPathTracerMode() == 0);
    assert(BbSettings::EffectiveRtShadowsMode() == 3);
    assert(BbSettings::EffectiveRtReflectionsMode() == 3);
    assert(BbSettings::EffectiveRtGiMode() == 3);
    assert(BbSettings::EffectiveAoAlgorithm() == 3);
    s.pcss_shadows.store(false, std::memory_order_relaxed);
    s.contact_shadows.store(false, std::memory_order_relaxed);
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetOff);

    // 9) Legacy bbport.ini without `rt_preset` key auto-migrates to Custom when any RT key is enabled
    {
        std::ofstream legacy_ini(path, std::ios::trunc);
        legacy_ini << "rt_shadows=high\nrt_reflections=low\nrt_gi=medium\n";
    }
    BbSettings::Load();
    assert(BbSettings::EffectiveRtPreset() == BbSettings::Values::RtPresetCustom);
    assert(BbSettings::EffectiveRtShadowsMode() == 3);
    assert(BbSettings::EffectiveRtReflectionsMode() == 1);
    assert(BbSettings::EffectiveRtGiMode() == 2);

    // Reset back to Off before testing individual Unified Reflections/GI auto-promotion
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetOff);
    BbSettings::SetRtShadowsMode(0);
    BbSettings::SetRtReflectionsMode(0);
    BbSettings::SetRtGiMode(0);
    BbSettings::SetAoMode(1);
    BbSettings::SetAoAlgorithm(1);

    // Unified Dynamic Shadows UI index: 0=Off, 1=Default, 2=Enhanced(Bal), 3=Enhanced(Full),
    // 4=RT Low, 5=RT Medium, 6=RT High; plus PCSS/Contact auto-disable under RT Shadows.
    s.shadow_quality = 2;
    s.pcss_shadows = true;
    s.contact_shadows = true;
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetOff);
    BbSettings::SetDynamicShadowsUiIndex(2); // Enhanced (Balanced)
    assert(BbSettings::EffectiveDynamicShadowsUiIndex() == 2);
    assert(BbSettings::EffectiveDynamicShadowsMode() == 3);
    assert(BbSettings::EffectiveRtShadowsMode() == 0);
    assert(BbSettings::EffectivePcssShadows() && BbSettings::EffectiveContactShadows());
    BbSettings::SetDynamicShadowsUiIndex(4); // RT Low -> auto-promotes Off -> Custom
    assert(BbSettings::EffectiveRtPreset() == BbSettings::Values::RtPresetCustom);
    assert(BbSettings::EffectiveDynamicShadowsUiIndex() == 4);
    assert(BbSettings::EffectiveRtShadowsMode() == 1);
    assert(BbSettings::EffectiveDynamicShadowsMode() == 1); // Keeps guest light loop active (Default)
    assert(!BbSettings::EffectivePcssShadows() && !BbSettings::EffectiveContactShadows());
    BbSettings::SetDynamicShadowsUiIndex(6); // RT High
    assert(BbSettings::EffectiveDynamicShadowsUiIndex() == 6);
    assert(BbSettings::EffectiveRtShadowsMode() == 3);
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetOff); // Restores saved raster PCSS/Contact & Enhanced
    assert(BbSettings::EffectiveDynamicShadowsUiIndex() == 2);
    assert(BbSettings::EffectivePcssShadows() && BbSettings::EffectiveContactShadows());
    s.pcss_shadows = false;
    s.contact_shadows = false;
    BbSettings::SetDynamicShadowsUiIndex(1);

    // Unified Reflections UI index: 0=Off, 1=SSR Std, 2=SSR Ultra, 3=RT Low, 4=RT Med, 5=RT High
    BbSettings::SetReflectionsUiIndex(3);
    assert(BbSettings::EffectiveRtPreset() == BbSettings::Values::RtPresetCustom);
    assert(BbSettings::EffectiveReflectionsUiIndex() == 3);
    assert(BbSettings::EffectiveRtReflectionsMode() == 1);
    assert(BbSettings::EffectiveSsrMode() == 0);
    BbSettings::SetReflectionsUiIndex(5);
    assert(BbSettings::EffectiveReflectionsUiIndex() == 5);
    assert(BbSettings::EffectiveRtReflectionsMode() == 3);
    BbSettings::SetReflectionsUiIndex(2);
    assert(BbSettings::EffectiveReflectionsUiIndex() == 2);
    assert(BbSettings::EffectiveRtReflectionsMode() == 0);
    assert(BbSettings::EffectiveSsrMode() == 2);
    BbSettings::SetReflectionsUiIndex(0);
    assert(BbSettings::EffectiveReflectionsUiIndex() == 0);

    // Unified Global Illumination UI index: 0=Off, 1=SSGI, 2=RT-GI Low, 3=RT-GI Med, 4=RT-GI High
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetOff);
    BbSettings::SetGiUiIndex(1);
    assert(BbSettings::EffectiveGiUiIndex() == 1);
    assert(s.ssgi_enabled.load());
    assert(BbSettings::EffectiveRtGiMode() == 0);
    BbSettings::SetUnifiedGiIntensityPercent(150);
    assert(BbSettings::EffectiveUnifiedGiIntensityPercent() == 150);
    BbSettings::SetGiUiIndex(2);
    assert(BbSettings::EffectiveRtPreset() == BbSettings::Values::RtPresetCustom);
    assert(BbSettings::EffectiveGiUiIndex() == 2);
    assert(!s.ssgi_enabled.load());
    assert(BbSettings::EffectiveRtGiMode() == 1);
    BbSettings::SetGiUiIndex(4);
    assert(BbSettings::EffectiveGiUiIndex() == 4);
    assert(BbSettings::EffectiveRtGiMode() == 3);
    BbSettings::SetUnifiedGiIntensityPercent(135);
    assert(BbSettings::EffectiveUnifiedGiIntensityPercent() == 135);
    BbSettings::SetGiUiIndex(0);
    assert(BbSettings::EffectiveGiUiIndex() == 0);
    BbSettings::SetRtPreset(BbSettings::Values::RtPresetOff);

    // Standardized Debug View clamps: Shadows 0..4, RTAO 0..3, Reflections 0..4, RT-GI 0..4
    assert(BbSettings::ClampRtShadowsDebugMode(-1) == 0);
    assert(BbSettings::ClampRtShadowsDebugMode(4) == 4);
    assert(BbSettings::ClampRtShadowsDebugMode(9) == 4);
    assert(BbSettings::ClampRtaoDebugMode(-1) == 0);
    assert(BbSettings::ClampRtaoDebugMode(3) == 3);
    assert(BbSettings::ClampRtaoDebugMode(4) == 3);
    assert(BbSettings::ClampRtReflectionsDebugMode(-1) == 0);
    assert(BbSettings::ClampRtReflectionsDebugMode(4) == 4);
    assert(BbSettings::ClampRtReflectionsDebugMode(5) == 4);
    assert(BbSettings::ClampRtGiDebugMode(-1) == 0);
    assert(BbSettings::ClampRtGiDebugMode(4) == 4);
    assert(BbSettings::ClampRtGiDebugMode(5) == 4);

    // Keyboard Turn Speed & Instant Sprint round-trip persistence
    s.kb_turn_mode = BbSettings::KbTurnSmooth;
    s.instant_sprint = true;
    BbSettings::Save();
    s.kb_turn_mode = BbSettings::KbTurnSnappy;
    s.instant_sprint = false;
    BbSettings::Load();
    assert(s.kb_turn_mode.load() == BbSettings::KbTurnSmooth);
    assert(s.instant_sprint.load() == true);

    // Upstream Sun/Moon alignment math & table verification (developer test toggle)
    {
        assert(BbMoonAlign::PackedMapToAreaId(0x18000000u) == 2400u); // m24_00 Cathedral Ward
        assert(BbMoonAlign::PackedMapToAreaId(0x18010000u) == 2401u); // m24_01 Central Yharnam
        assert(BbMoonAlign::PackedMapToAreaId(0x22000000u) == 3400u); // m34_00 Hunter's Nightmare

        float v[3]{};
        float az = 0.0f, el = 0.0f;
        BbMoonAlign::AnglesToVector(-35.0f, 41.0f, v);
        BbMoonAlign::VectorToAngles(v, az, el);
        assert(std::fabs(az - (-35.0f)) < 1e-3f && std::fabs(el - 41.0f) < 1e-3f);

        // Cathedral Ward Night (m24_00): both id0 (-35,+41) & id30/phase2 (-45,+41) align with 3D parallax
        const float eye_cw[3] = {-19.60f, -11.12f, 123.10f};
        const auto res_cw = BbMoonAlign::ResolveAlignedDirection(2400u, v, true, eye_cw);
        assert(res_cw.matched && res_cw.used_parallax);
        assert(res_cw.aligned_az_deg < -55.0f && res_cw.aligned_az_deg > -72.0f);
        assert(res_cw.aligned_el_deg > 18.0f && res_cw.aligned_el_deg < 30.0f);

        float v_cw2[3]{};
        BbMoonAlign::AnglesToVector(-45.0f, 41.0f, v_cw2);
        const auto res_cw2 = BbMoonAlign::ResolveAlignedDirection(2400u, v_cw2, true, eye_cw);
        assert(res_cw2.matched && res_cw2.used_parallax);
        assert(std::fabs(res_cw2.aligned_az_deg - (-62.9f)) < 1.0f);
        assert(std::fabs(res_cw2.aligned_el_deg - 24.1f) < 1.0f);

        // Cathedral Ward courtyard sub-zone blended (-54.4,+28.6) near id11 (-53,+26) also aligns!
        float v_cw3[3]{};
        BbMoonAlign::AnglesToVector(-54.4f, 28.6f, v_cw3);
        const auto res_cw3 = BbMoonAlign::ResolveAlignedDirection(2400u, v_cw3, true, eye_cw);
        assert(res_cw3.matched && res_cw3.used_parallax);
        assert(std::fabs(res_cw3.aligned_az_deg - (-62.9f)) < 1.0f);
        assert(std::fabs(res_cw3.aligned_el_deg - 24.1f) < 1.0f);

        // Cathedral Ward without eye falls back to fixed visual azimuth/elevation
        const auto res_cw_fixed = BbMoonAlign::ResolveAlignedDirection(2400u, v, false, nullptr);
        assert(res_cw_fixed.matched && !res_cw_fixed.used_parallax);
        assert(std::fabs(res_cw_fixed.aligned_az_deg - (-70.2831f)) < 0.05f);
        assert(std::fabs(res_cw_fixed.aligned_el_deg - 19.9803f) < 0.05f);

        // Central Yharnam Sunset (m24_01): vanilla (+107, +32) aligns toward Morning Sun disc
        BbMoonAlign::AnglesToVector(107.0f, 32.0f, v);
        const float eye_cy[3] = {-204.0f, -42.0f, 83.0f};
        const auto res_cy_sun = BbMoonAlign::ResolveAlignedDirection(2401u, v, true, eye_cy, 0.0f, 0.0f, 0);
        assert(res_cy_sun.matched && res_cy_sun.used_parallax);
        assert(std::fabs(res_cy_sun.aligned_az_deg - 74.0f) < 4.0f);
        assert(res_cy_sun.aligned_el_deg > 10.0f && res_cy_sun.aligned_el_deg < 22.0f);

        // PT-2A Phase Disambiguation Tests (same vanilla LightSet angle -> different skybox discs!)
        // 1) Central Yharnam (-20,+40) across Morning(0)/Evening(1) Sun vs Night(2)/BloodMoon(3) Moon
        BbMoonAlign::AnglesToVector(-20.0f, 40.0f, v);
        const auto cy_eve = BbMoonAlign::ResolveAlignedDirection(2401u, v, true, eye_cy, 0.0f, 0.0f, 1);
        const auto cy_ngt = BbMoonAlign::ResolveAlignedDirection(2401u, v, true, eye_cy, 0.0f, 0.0f, 2);
        const auto cy_bld = BbMoonAlign::ResolveAlignedDirection(2401u, v, true, eye_cy, 0.0f, 0.0f, 3);
        assert(cy_eve.matched && cy_eve.used_parallax && cy_eve.aligned_az_deg > 60.0f);
        assert(cy_ngt.matched && cy_ngt.used_parallax && cy_ngt.aligned_az_deg < -10.0f && cy_ngt.aligned_az_deg > -35.0f);
        assert(cy_bld.matched && cy_bld.used_parallax && cy_bld.aligned_az_deg < -10.0f && cy_bld.aligned_az_deg > -35.0f);
        assert(std::fabs(cy_ngt.aligned_el_deg - cy_bld.aligned_el_deg) > 0.3f);

        // 2) Cathedral Ward (-53,+26) across Evening(1) Sun (+176° clamped to >=6°), Night(2) Moon, BloodMoon(3) Red Moon
        BbMoonAlign::AnglesToVector(-53.0f, 26.0f, v);
        const auto cw_eve = BbMoonAlign::ResolveAlignedDirection(2400u, v, true, eye_cw, 0.0f, 0.0f, 1);
        const auto cw_ngt = BbMoonAlign::ResolveAlignedDirection(2400u, v, true, eye_cw, 0.0f, 0.0f, 2);
        const auto cw_bld = BbMoonAlign::ResolveAlignedDirection(2400u, v, true, eye_cw, 0.0f, 0.0f, 3);
        assert(cw_eve.matched && cw_eve.used_parallax && std::fabs(BbMoonAlign::AngleDiffDeg(cw_eve.aligned_az_deg, -176.0f)) < 12.0f);
        assert(cw_eve.aligned_el_deg >= BbMoonAlign::kMinElevationDeg);
        assert(cw_ngt.matched && cw_ngt.used_parallax && std::fabs(cw_ngt.aligned_el_deg - 24.1f) < 1.0f);
        assert(cw_bld.matched && cw_bld.used_parallax && std::fabs(cw_bld.aligned_el_deg - 20.6f) < 1.0f);

        // 3) Abandoned Old Workshop (m21_01): Day/Evening overcast (unmatched), Night(+88°), BloodMoon(-24°)
        const float eye_aow[3] = {105.0f, -22.7f, 140.4f};
        BbMoonAlign::AnglesToVector(-30.0f, 36.0f, v);
        const auto aow_day = BbMoonAlign::ResolveAlignedDirection(2101u, v, true, eye_aow, 0.0f, 0.0f, 0);
        const auto aow_ngt = BbMoonAlign::ResolveAlignedDirection(2101u, v, true, eye_aow, 0.0f, 0.0f, 2);
        const auto aow_bld = BbMoonAlign::ResolveAlignedDirection(2101u, v, true, eye_aow, 0.0f, 0.0f, 3);
        assert(!aow_day.matched);
        assert(aow_ngt.matched && aow_ngt.used_parallax && aow_ngt.aligned_az_deg > 70.0f);
        assert(aow_bld.matched && aow_bld.used_parallax && aow_bld.aligned_az_deg < -10.0f);

        // 4) Hemwick Charnel Lane (m22_00): Day (-126,+21 -> Sun) vs Night (-126,+21 -> Moon)
        const float eye_hem[3] = {-216.1f, -10.2f, 502.6f};
        BbMoonAlign::AnglesToVector(-126.0f, 21.0f, v);
        const auto hem_day = BbMoonAlign::ResolveAlignedDirection(2200u, v, true, eye_hem, 0.0f, 0.0f, 1);
        const auto hem_ngt = BbMoonAlign::ResolveAlignedDirection(2200u, v, true, eye_hem, 0.0f, 0.0f, 2);
        assert(hem_day.matched && hem_day.used_parallax && hem_day.aligned_az_deg < -110.0f);
        assert(hem_ngt.matched && hem_ngt.used_parallax && hem_ngt.aligned_az_deg > 15.0f && hem_ngt.aligned_az_deg < 45.0f);

        // 5) Old Yharnam (m23_00): Day (+150,+22 -> Sun +152°) vs Night (+47,+43 & +150,+22 -> Moon +58°)
        const float eye_oy[3] = {21.1f, -58.2f, -16.2f};
        BbMoonAlign::AnglesToVector(150.0f, 22.0f, v);
        const auto oy_day = BbMoonAlign::ResolveAlignedDirection(2300u, v, true, eye_oy, 0.0f, 0.0f, 0);
        const auto oy_ngt = BbMoonAlign::ResolveAlignedDirection(2300u, v, true, eye_oy, 0.0f, 0.0f, 2);
        assert(oy_day.matched && oy_day.used_parallax && oy_day.aligned_az_deg > 140.0f);
        assert(oy_ngt.matched && oy_ngt.used_parallax && oy_ngt.aligned_az_deg > 45.0f && oy_ngt.aligned_az_deg < 70.0f);

        // 6) Upper Cathedral Ward (m24_02): Night (-23°) vs BloodMoon (-84°) on shared (-135,+48)
        const float eye_ucw[3] = {-2.1f, -0.4f, 14.8f};
        BbMoonAlign::AnglesToVector(-135.0f, 48.0f, v);
        const auto ucw_ngt = BbMoonAlign::ResolveAlignedDirection(2402u, v, true, eye_ucw, 0.0f, 0.0f, 2);
        const auto ucw_bld = BbMoonAlign::ResolveAlignedDirection(2402u, v, true, eye_ucw, 0.0f, 0.0f, 3);
        assert(ucw_ngt.matched && ucw_ngt.used_parallax && std::fabs(ucw_ngt.aligned_az_deg - (-23.0f)) < 3.0f);
        assert(ucw_bld.matched && ucw_bld.used_parallax && std::fabs(ucw_bld.aligned_az_deg - (-84.5f)) < 3.0f);

        // 7) Yahar'gul (m28_00): Day overcast (unmatched), Night Hypogean Gaol (m009010), BloodMoon (o280021)
        const float eye_yh[3] = {306.5f, -83.4f, -44.8f};
        BbMoonAlign::AnglesToVector(-108.0f, 32.0f, v);
        const auto yh_day = BbMoonAlign::ResolveAlignedDirection(2800u, v, true, eye_yh, 0.0f, 0.0f, 1);
        const auto yh_ngt = BbMoonAlign::ResolveAlignedDirection(2800u, v, true, eye_yh, 0.0f, 0.0f, 2);
        const auto yh_bld = BbMoonAlign::ResolveAlignedDirection(2800u, v, true, eye_yh, 0.0f, 0.0f, 3);
        assert(!yh_day.matched);
        assert(yh_ngt.matched && yh_ngt.used_parallax && yh_ngt.aligned_el_deg < 22.0f);
        assert(yh_bld.matched && yh_bld.used_parallax && yh_bld.aligned_el_deg > 24.0f);

        // 8) Remaining 16-map full world coverage check (m21_00, m25_00, m26_00, m27_00, m32_00, m33_00, m34_00, m35_00, m36_00)
        struct MapProbe { std::uint32_t map; float gaz; float gel; float ex; float ey; float ez; bool expect_3d; };
        const MapProbe kWorldProbes[] = {
            {2100u,  111.0f, 24.0f,   -5.6f,   -5.6f,  -14.3f, true},
            {2100u,  101.0f, 23.0f,   -5.6f,   -5.6f,  -14.3f, true},
            {2500u,  -43.0f, 24.0f,    9.9f,    6.5f,  -15.2f, true},
            {2600u,   34.0f, 33.0f,   85.8f, 1041.6f,  -17.2f, true},
            {2700u,  -43.0f, 53.0f, -189.3f, -186.2f,  310.7f, true},
            {3200u, -126.0f, 30.0f, -439.7f, -184.5f,  507.5f, true},
            {3300u,  -53.0f, 14.0f,    0.4f, 1481.6f,  -36.3f, false},
            {3300u,  -43.0f,  5.0f,    0.4f, 1481.6f,  -36.3f, false},
            {3400u, -151.0f, 29.0f, -477.0f, 1490.5f, -500.6f, true},
            {3400u, -167.0f, 29.0f, -470.4f, 1525.8f, -327.0f, true},
            {3500u, -132.0f, 34.0f, -372.8f, 1582.8f, -823.9f, false},
            {3600u, -155.0f, 30.0f, -609.2f, 1597.8f, -843.4f, true},
            {3600u,  -90.0f, 38.0f, -695.0f, 1594.0f, -750.0f, true},
            {3600u,  174.0f, 10.0f, -695.0f, 1594.0f, -750.0f, true},
        };
        for (const auto& p : kWorldProbes) {
            float pv[3]{};
            BbMoonAlign::AnglesToVector(p.gaz, p.gel, pv);
            const float pe[3] = {p.ex, p.ey, p.ez};
            const int ph = (p.map == 2100u && p.gaz < 105.0f) ? 3 : 2;
            const auto r = BbMoonAlign::ResolveAlignedDirection(p.map, pv, true, pe, 0.0f, 0.0f, ph);
            assert(r.matched);
            assert(r.used_parallax == p.expect_3d);
            assert(std::isfinite(r.aligned_dir[0]) && std::isfinite(r.aligned_dir[1]) && std::isfinite(r.aligned_dir[2]));
            assert(r.aligned_el_deg >= BbMoonAlign::kMinElevationDeg - 1e-3f &&
                   r.aligned_el_deg <= BbMoonAlign::kMaxElevationDeg + 1e-3f);
        }

        // Custom indoor LightSet vector (straight down / unrelated angle) must stay untouched
        BbMoonAlign::AnglesToVector(12.0f, 82.0f, v);
        const auto res_indoor = BbMoonAlign::ResolveAlignedDirection(2400u, v, true, eye_cw);
        assert(!res_indoor.matched);

        // Toggle defaults OFF and switches cleanly without persisting
        assert(!BbSettings::EffectiveAlignSunMoon());
        BbSettings::SetAlignSunMoon(true);
        assert(BbSettings::EffectiveAlignSunMoon());
        BbSettings::SetAlignSunMoon(false);
        assert(!BbSettings::EffectiveAlignSunMoon());

        // Batch 2 regression: dlss_rr_preset persists 0 cleanly after non-zero save (P2-12),
        // and EffectiveDlssRrActive() yields during Split-Screen debug views (P2-13).
        s.dlss_rr_preset = 4;
        BbSettings::Save();
        assert(Read(path).find("dlss_rr_preset=4\n") != std::string::npos);
        s.dlss_rr_preset = 0;
        BbSettings::Load();
        assert(s.dlss_rr_preset.load() == 4);
        s.dlss_rr_preset = 0;
        BbSettings::Save();
        assert(Read(path).find("dlss_rr_preset=0\n") != std::string::npos);
        s.dlss_rr_preset = 5;
        BbSettings::Load();
        assert(s.dlss_rr_preset.load() == 0);

        s.dlss_supported = true;
        s.dlss_rr_supported = true;
        s.dlss_ray_reconstruction = true;
        s.upscaler = BbSettings::UpscalerDlss;
        s.hw_rt_available = true;
        BbSettings::SetRtPreset(BbSettings::Values::RtPresetPathHigh);
        BbSettings::SetRtPathTracerDebugMode(0);
        assert(BbSettings::EffectiveDlssRrActive());
        BbSettings::SetRtPathTracerDebugMode(1); // Split-Screen must disable RR
        assert(!BbSettings::EffectiveDlssRrActive());
        BbSettings::SetRtPathTracerDebugMode(0);
        BbSettings::SetRtPreset(BbSettings::Values::RtPresetOff);
        BbSettings::SetRtRestirDiMode(2);
        BbSettings::SetRtRestirDiDebugMode(0);
        assert(BbSettings::EffectiveDlssRrActive());
        BbSettings::SetRtRestirDiDebugMode(1); // Split-Screen must disable RR
        assert(!BbSettings::EffectiveDlssRrActive());
        BbSettings::SetRtRestirDiDebugMode(0);
        BbSettings::SetRtRestirDiMode(0);
        BbSettings::SetRtReflectionsMode(2);
        BbSettings::SetRtReflectionsDebugMode(1); // Final (No DoF) keeps RR
        assert(BbSettings::EffectiveDlssRrActive());
        BbSettings::SetRtReflectionsDebugMode(2); // Split-Screen must disable RR
        assert(!BbSettings::EffectiveDlssRrActive());
        BbSettings::SetRtReflectionsDebugMode(0);
        BbSettings::SetRtReflectionsMode(0);

        // Batch 4 regression (P1-08): ShadowQuality=Off must NOT kill Moon RT Shadows under Path
        // Tracing (0% baked lightmaps), while Hybrid RT still honors explicit ShadowQuality=Off.
        s.shadow_quality = 0;
        BbSettings::SetRtPreset(BbSettings::Values::RtPresetPathHigh);
        assert(BbSettings::EffectiveShadowQuality() == 2);
        assert(BbSettings::EffectiveRtShadowsMode() == 3);
        BbSettings::SetRtPreset(BbSettings::Values::RtPresetHybridMedium);
        assert(BbSettings::EffectiveShadowQuality() == 0);
        assert(BbSettings::EffectiveRtShadowsMode() == 0);
        BbSettings::SetRtPreset(BbSettings::Values::RtPresetOff);
        assert(BbSettings::EffectiveShadowQuality() == 0);
        assert(BbSettings::EffectiveRtShadowsMode() == 0);
        s.shadow_quality = 2;

        // Offline cheat toggle persistence round-trip (`cheats.saved_toggles`, strips fly/noclip).
        using namespace BbSettings::CheatToggleBit;
        const uint32_t cheat_mask = GodMode | FreezeAi | Stealth | NoEnemyAttack | UnlockAllLamps;
        assert(BbSettings::ParseSavedCheatToggles("god_mode, freeze_ai, fly, no_map_hit, stealth") ==
               (GodMode | FreezeAi | Stealth));
        assert(BbSettings::ParseSavedCheatToggles("None") == 0u);
        s.saved_cheat_toggles_mask.store(cheat_mask, std::memory_order_relaxed);
        BbSettings::Save();
        assert(Read(path).find("cheats.saved_toggles=god_mode,stealth,freeze_ai,no_enemy_attack,unlock_all_lamps\n") !=
               std::string::npos);
        s.saved_cheat_toggles_mask.store(0u, std::memory_order_relaxed);
        BbSettings::Load();
        assert(s.saved_cheat_toggles_mask.load(std::memory_order_relaxed) == cheat_mask);
        s.saved_cheat_toggles_mask.store(0u, std::memory_order_relaxed);
        BbSettings::Save();
        assert(Read(path).find("cheats.saved_toggles=None\n") != std::string::npos);
    }

    unlink(path);
    std::puts("PASS: settings save keeps other keys, menu position, menu language, controls, HDR10, camera FOV/distance, and native CSOptionsData");
}

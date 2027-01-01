// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include "../shader/bb_shader_ids.h"

namespace Vulkan::UiComposition {

enum class Background { None, Copy, Temporal };

// UI composition must not require scene depth/camera or an active FSR context.
constexpr Background Choose(bool scaled, bool ui_draw, bool scene_ready, bool fsr_active) {
    if (!scaled || !ui_draw) {
        return Background::None;
    }
    return scene_ready && fsr_active ? Background::Temporal : Background::Copy;
}

inline bool NativeViewport(float width, float height) {
    return std::abs(std::abs(width) - 1920.0f) < 0.5f &&
           std::abs(std::abs(height) - 1080.0f) < 0.5f;
}

// Scaleform draws, including the first stencil/movie pass. A native-size viewport
// alone also matches every fullscreen post pass when guest targets stay at 1080p.
constexpr bool MovieShader(uint64_t hash) {
    return hash == Shader::Ids::kVsGxSimple.hash ||
           hash == Shader::Ids::kVsUiScaleformA.hash ||
           hash == Shader::Ids::kVsUiScaleformB.hash ||
           hash == 0x24042a9b || hash == 0xa400228b ||
           // The title menu while it animates (its highlight): without these its frames were
           // shown at the game's 1080p between output-size ones, a flicker (BB_UI_TRACE=1).
           hash == 0xbb4d5f8c || hash == 0xe94b5b06 || hash == 0x9951d199 ||
           hash == 0x44072322 || hash == 0xa334a845;
}

// Where a pass drawn into the output-size image goes: it fills the output. The game's UI is drawn
// for the output's aspect ratio already: its Scaleform movies show their wider (taller) view
// squeezed into the 1920x1080 frame (BbGuestHooks: their viewport has the output's pixel aspect
// ratio), which the output stretches back.
inline std::array<float, 2> Scale(uint32_t guest_width, uint32_t guest_height, uint32_t output_width,
                                  uint32_t output_height, bool native_coordinates) {
    return {float(output_width) / float(native_coordinates ? 1920 : guest_width),
            float(output_height) / float(native_coordinates ? 1080 : guest_height)};
}

// Where the game's 16:9 screen ends in such a frame (normalized, at most 1): x on a wider output,
// y on a taller one.
inline std::array<float, 2> ScreenEdges(uint32_t output_width, uint32_t output_height) {
    const float k = float(output_width) * 1080.0f / (float(output_height) * 1920.0f);
    return {std::min(1.0f, 1.0f / k), std::min(1.0f, k)};
}

// The UI's full-screen fills and backgrounds (the menus' dimming, fades, subtitle/banner shadows)
// reach the output's edges: their vertices in the corners of the game's screen, or past them,
// are moved to the output's corners by the vertex shader (push constant motion_param:
//   bits 16..31: edge_x (16-bit normalized 0..1)
//   bits  2..15: edge_y (14-bit normalized 0..1, ~0.06 px at 1080p)
//   bit       1: full_width_band (1 strictly for 1D gradient LUT textures like 256x1 used by
//                subtitle shadows and upper/centered PREY SLAUGHTERED / BLOOD ECHOES RETRIEVED /
//                YOU DIED banners — extends vertical edge-stretch threshold up to y_ndc > -0.95
//                across the entire screen height without ever affecting HUD bars or icons)
//   bit       0: y_down (set when clip space +y is the bottom of the screen, viewport yscale > 0)
// EmitUiEdgeStretch). 0: none.
inline uint32_t EdgeParam(float edge_x, float edge_y, bool y_down, bool full_width_band = false) {
    const auto q = [](float f, float max) { return uint32_t(std::lround(std::clamp(f, 0.0f, 1.0f) * max)); };
    return std::max(4u, (q(edge_x, 65535.0f) << 16) | (q(edge_y, 16383.0f) << 2)) |
           (full_width_band ? 2u : 0u) | (y_down ? 1u : 0u);
}

// Scaleform 1D gradient LUT textures (e.g. 256x1 used for subtitle shadows and boss/death banner
// backdrops) are screen-wide gradient bands, never HUD sprites or glyph sheets.
constexpr bool IsUiBackdropGradientTexture(uint32_t width, uint32_t height) noexcept {
    return height <= 4u && width >= 16u;
}

// Textures that must keep their native 16:9 proportions inside Scaleform UI rather than snapping
// to ultrawide/non-16:9 output edges (EmitUiEdgeStretch):
// - Full-screen static artwork (title/loading screens: 2048x1024) and font glyph sheets (2048x2048).
// - Pre-rendered video cutscenes (1920x1080 / 1280x720 via CSMovieIns -> menu/movie.gfx).
// Solid fills, menu dimming/fade curtains, and UI spritesheets bind either no texture or <= 1024px
// textures, so they continue stretching cleanly to the output edges.
constexpr bool SkipEdgeStretchForTexture(uint32_t width, uint32_t height) noexcept {
    return width >= 2048u || height >= 2048u || (width >= 1280u && height >= 720u);
}

// Snapshot of the actual allocated off-screen UI Vulkan resources.
// Intentionally omits cached ui_width/ui_height fields: zero-copy `ui_in_place` updates cached
// target dimensions without reallocating off-screen images, so recreation decisions MUST compare
// against actual allocated extents.
struct UiResourceState {
    bool has_color_image = false;
    uint32_t color_extent_w = 0;
    uint32_t color_extent_h = 0;
    int32_t color_format = 0;
    bool has_color_views = false;

    bool has_depth_image = false;
    uint32_t depth_extent_w = 0;
    uint32_t depth_extent_h = 0;
    int32_t depth_format = 0;
    bool has_depth_view = false;
};

struct UiResourceDecision {
    bool recreate_color = false;
    bool recreate_depth = false;
    bool needs_sync_finish = false;
    bool bump_generation = false;
};

constexpr UiResourceDecision DecideUiResources(const UiResourceState& cur, uint32_t req_w,
                                               uint32_t req_h, int32_t req_color_fmt,
                                               int32_t req_depth_fmt) {
    const bool color_size_mismatch =
        !cur.has_color_image || cur.color_extent_w != req_w || cur.color_extent_h != req_h;
    const bool depth_size_mismatch =
        !cur.has_depth_image || cur.depth_extent_w != req_w || cur.depth_extent_h != req_h;
    const bool new_color = color_size_mismatch || req_color_fmt != cur.color_format;
    const bool new_depth = depth_size_mismatch || req_depth_fmt != cur.depth_format;
    if (!new_color && !new_depth) {
        return {};
    }
    const bool replacing_existing =
        (new_color && (cur.has_color_image || cur.has_color_views)) ||
        (new_depth && (cur.has_depth_image || cur.has_depth_view));
    return UiResourceDecision{
        .recreate_color = new_color,
        .recreate_depth = new_depth,
        .needs_sync_finish = replacing_existing,
        .bump_generation = true,
    };
}

constexpr bool ShouldReleaseLowVramUi(bool active_upscaler, bool fg_wanted, bool display_redirect,
                                      uint32_t in_place_streak, bool has_any_ui_image,
                                      bool is_low_vram) {
    return !active_upscaler && !fg_wanted && !display_redirect && in_place_streak >= 60u &&
           has_any_ui_image && is_low_vram;
}

// Direct zero-copy FXAA/SMAA -> RCAS into `ui_image` inside RunUiOnly (skips both the 1:1
// fullscreen blit and ExtraSharpen's scratch copy across every native output resolution).
constexpr bool CanDirectLdrRcasToUi(bool has_smoothed, bool sharpen_active, bool proxy_scene,
                                    bool screen_only, uint32_t color_w, uint32_t color_h,
                                    uint32_t ui_w, uint32_t ui_h,
                                    bool has_smaa_output_view) noexcept {
    return has_smoothed && sharpen_active && !proxy_scene && !screen_only && color_w > 0u &&
           color_h > 0u && color_w == ui_w && color_h == ui_h && has_smaa_output_view;
}

// Retail Bloodborne menu/fe.gfx (1920x1080 stage) initial anchor coordinates:
//   PlayerHUD:      stage (185.2, 149.4)
//   PlayerHUD.HP:   local (-73.0, -79.0)  -> stage (112.2, 70.4)
//   PlayerHUD.Soul: local (1357.2, -43.6) -> stage (1542.4, 105.8)
//   BossTop:        stage (965.4, 980.2)
// Ultrawide HUD mods (e.g. NexusMods "Ultrawide UI Fixes" for shadPS4) bake a 21:9/32:9 edge
// offset directly into menu/fe.gfx (either on PlayerHUD or on its HP/Soul children). Detect
// pre-shifted modded fe.gfx layouts on first load so HudFrame does not apply hud_dx twice.
struct HudPreShiftProbe {
    bool preshifted_x = false;
    bool preshifted_y = false;
    double left_shift = 0.0;
    double right_shift = 0.0;
};

constexpr HudPreShiftProbe DetectPreShiftedHud(double player_x, double player_y, bool has_hp,
                                               double hp_local_x, bool has_soul,
                                               double soul_local_x, bool has_boss,
                                               double boss_y) noexcept {
    constexpr double kVanillaPlayerX = 185.2;
    constexpr double kVanillaPlayerY = 149.4;
    constexpr double kVanillaHpLocalX = -73.0;
    constexpr double kVanillaSoulLocalX = 1357.2;
    constexpr double kVanillaHpStageX = kVanillaPlayerX + kVanillaHpLocalX;
    constexpr double kVanillaSoulStageX = kVanillaPlayerX + kVanillaSoulLocalX;
    constexpr double kVanillaBossY = 980.2;
    constexpr double kShiftThreshold = 40.0;

    const double hp_stage_x = has_hp ? (player_x + hp_local_x) : (player_x + kVanillaHpLocalX);
    const double soul_stage_x =
        has_soul ? (player_x + soul_local_x) : (player_x + kVanillaSoulLocalX);
    const double left_shift = kVanillaHpStageX - hp_stage_x;
    const double right_shift = soul_stage_x - kVanillaSoulStageX;

    const bool pre_x = has_soul ? (left_shift > kShiftThreshold && right_shift > kShiftThreshold)
                                : (left_shift > 80.0);
    const bool pre_y = has_boss ? ((kVanillaPlayerY - player_y) > kShiftThreshold &&
                                   (boss_y - kVanillaBossY) > kShiftThreshold)
                                : false;
    return HudPreShiftProbe{
        .preshifted_x = pre_x,
        .preshifted_y = pre_y,
        .left_shift = left_shift,
        .right_shift = right_shift,
    };
}

} // namespace Vulkan::UiComposition

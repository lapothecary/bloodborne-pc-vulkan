// SPDX-License-Identifier: GPL-2.0-or-later
#include <cassert>
#include <cstdio>
#include "gpu/upscale/ui_composition.h"

int main() {
    using namespace Vulkan::UiComposition;
    // Title/loading menus have no depth/camera. UI must still go to the native target.
    assert(Choose(true, true, false, true) == Background::Copy);
    assert(Choose(true, true, false, false) == Background::Copy);
    // In-game HUD: first reconstruct the scene, then draw the native UI over it.
    assert(Choose(true, true, true, true) == Background::Temporal);
    // Runtime FSR disable/failure must not change UI resolution.
    assert(Choose(true, true, true, false) == Background::Copy);
    assert(Choose(true, false, true, true) == Background::None);
    assert(Choose(false, true, true, true) == Background::None);
    assert(NativeViewport(1920, -1080));
    assert(!NativeViewport(960, -540));
    assert(MovieShader(0x34e8a281) && MovieShader(0x24042a9b));
    assert(!MovieShader(0x0b0acf50)); // fullscreen post/tonemap also has a native viewport
    assert(!MovieShader(0x6c62a79f)); // shadow geometry
    const auto display = Scale(960, 540, 1920, 1080, false);
    assert(display[0] == 2 && display[1] == 2);
    const auto ui = Scale(960, 540, 1920, 1080, true);
    assert(ui[0] == 1 && ui[1] == 1); // don't double an already native UI viewport
    const auto larger = Scale(960, 540, 3840, 2160, true);
    assert(larger[0] == 2 && larger[1] == 2);

    // Pre-shifted ultrawide fe.gfx auto-detection (Issue #41: prevents double edge offset with
    // shadPS4 Ultrawide UI Fixes mods while leaving vanilla retail fe.gfx 100% untouched).
    {
        // Vanilla retail fe.gfx: PlayerHUD=(185.2, 149.4), HP=-73.0, Soul=1357.2, BossTop.y=980.2.
        const auto vanilla = DetectPreShiftedHud(185.2, 149.4, true, -73.0, true, 1357.2, true, 980.2);
        assert(!vanilla.preshifted_x && !vanilla.preshifted_y);

        // Mod Way 1 (21:9): PlayerHUD shifted -330, Soul shifted +660 inside PlayerHUD.
        const auto mod21_parent = DetectPreShiftedHud(-144.8, 149.4, true, -73.0, true, 2017.2, true, 980.2);
        assert(mod21_parent.preshifted_x && !mod21_parent.preshifted_y);

        // Mod Way 2 (21:9): PlayerHUD stays at 185.2, HP shifted -330 and Soul shifted +330.
        const auto mod21_child = DetectPreShiftedHud(185.2, 149.4, true, -403.0, true, 1687.2, true, 980.2);
        assert(mod21_child.preshifted_x && !mod21_child.preshifted_y);

        // Mod (32:9): PlayerHUD shifted -960, Soul shifted +1920.
        const auto mod32 = DetectPreShiftedHud(-774.8, 149.4, true, -73.0, true, 3277.2, true, 980.2);
        assert(mod32.preshifted_x && !mod32.preshifted_y);

        // Tall aspect mod (4:3): PlayerHUD shifted up -180, BossTop shifted down +180.
        const auto mod43 = DetectPreShiftedHud(185.2, -30.6, true, -73.0, true, 1357.2, true, 1160.2);
        assert(!mod43.preshifted_x && mod43.preshifted_y);

        // Minor cosmetic tweak (< 40 px) must NOT suppress native anchoring.
        const auto tweak = DetectPreShiftedHud(170.0, 149.4, true, -73.0, true, 1380.0, true, 980.2);
        assert(!tweak.preshifted_x && !tweak.preshifted_y);
    }

    // Ultrawide UiEdgeStretch exclusion (Issue #73): pre-rendered 16:9 MP4 cutscenes
    // (1920x1080 / 1280x720 via CSMovieIns -> movie.gfx), fullscreen title/loading art (2048x1024),
    // and font sheets (2048x2048) must preserve 16:9 aspect; dimming/fades & <=1024px UI atlases
    // keep stretching cleanly to ultrawide edges.
    assert(SkipEdgeStretchForTexture(1920, 1080));
    assert(SkipEdgeStretchForTexture(1280, 720));
    assert(SkipEdgeStretchForTexture(2048, 1024));
    assert(SkipEdgeStretchForTexture(2048, 2048));
    assert(!SkipEdgeStretchForTexture(1024, 1024));
    assert(!SkipEdgeStretchForTexture(1024, 512));
    assert(!SkipEdgeStretchForTexture(256, 1));
    assert(!SkipEdgeStretchForTexture(0, 0));

    // Ultrawide message/subtitle backdrop gradient detection & EdgeParam bit packing (Issue #101).
    assert(IsUiBackdropGradientTexture(256, 1));
    assert(IsUiBackdropGradientTexture(512, 2));
    assert(!IsUiBackdropGradientTexture(1024, 1024));
    assert(!IsUiBackdropGradientTexture(8, 1));
    {
        const uint32_t p_band = EdgeParam(0.75f, 1.0f, true, true);
        const uint32_t p_norm = EdgeParam(0.75f, 1.0f, true, false);
        assert((p_band & 1u) == 1u && (p_band & 2u) == 2u);
        assert((p_norm & 1u) == 1u && (p_norm & 2u) == 0u);
        assert(((p_band >> 16) & 0xFFFFu) == ((p_norm >> 16) & 0xFFFFu));
        assert(((p_band & 65532u) >> 2) == 16383u);
    }

    // Direct zero-copy FXAA/SMAA -> RCAS into ui_image at all native output resolutions (1440p,
    // 4K, ultrawide, 1280x800 Deck), rejecting proxy/letterbox/size-mismatch/missing-view cases.
    assert(CanDirectLdrRcasToUi(true, true, false, false, 2560, 1440, 2560, 1440, true));
    assert(CanDirectLdrRcasToUi(true, true, false, false, 3840, 2160, 3840, 2160, true));
    assert(CanDirectLdrRcasToUi(true, true, false, false, 3440, 1440, 3440, 1440, true));
    assert(CanDirectLdrRcasToUi(true, true, false, false, 1280, 800, 1280, 800, true));
    assert(!CanDirectLdrRcasToUi(false, true, false, false, 2560, 1440, 2560, 1440, true));
    assert(!CanDirectLdrRcasToUi(true, false, false, false, 2560, 1440, 2560, 1440, true));
    assert(!CanDirectLdrRcasToUi(true, true, true, false, 2560, 1440, 2560, 1440, true));
    assert(!CanDirectLdrRcasToUi(true, true, false, true, 2560, 1440, 2560, 1440, true));
    assert(!CanDirectLdrRcasToUi(true, true, false, false, 1920, 1080, 2560, 1440, true));
    assert(!CanDirectLdrRcasToUi(true, true, false, false, 2560, 1440, 2560, 1440, false));
    assert(!CanDirectLdrRcasToUi(true, true, false, false, 0, 1440, 0, 1440, true));

    std::puts("UI composition: PASS (menu without camera, HUD, FSR off, viewport scaling, ultrawide fe.gfx probe, video edge stretch, direct RCAS)");
}

// SPDX-License-Identifier: GPL-2.0-or-later
// Unit tests for exact PS4 Yebis2 BloomLuminanceGamma (DrawRectGPU_MadLumGammaTn /
// PS_MadLumGammaTn) and Bright-Pass hyperbolic RemapFactor (ps_4eb5a42f) parity.

#include "render/yebis_bloom_math.h"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>

namespace {

bool Near(float a, float b, float eps = 1e-4f) noexcept {
    return std::abs(a - b) <= eps;
}

void TestInvBloomLuminanceGamma() {
    // Normal Bloodborne maps (gamma == 1.0): identity skip.
    assert(Near(Vulkan::ComputeYebisInvBloomLuminanceGamma(1.0f), 1.0f));
    assert(Near(Vulkan::ComputeYebisInvBloomLuminanceGamma(1.00005f), 1.0f));

    // Cutscene s26_00_0010 id=2 (gamma == 0.0): PS4 eboot.bin 0xc26d20 skips MadLumGammaTn.
    assert(Near(Vulkan::ComputeYebisInvBloomLuminanceGamma(0.0f), 1.0f));
    assert(Near(Vulkan::ComputeYebisInvBloomLuminanceGamma(-0.5f), 1.0f));
    assert(Near(Vulkan::ComputeYebisInvBloomLuminanceGamma(std::numeric_limits<float>::quiet_NaN()),
                1.0f));

    // Gehrman cutscene s21_00_0040 cut0050 (Bloom 305): gamma = 0.43 -> inv = 1/0.43 (~2.3256).
    const float inv_gehrman = Vulkan::ComputeYebisInvBloomLuminanceGamma(0.43f);
    assert(Near(inv_gehrman, 1.0f / 0.43f, 1e-4f));
    assert(inv_gehrman > 2.3f && inv_gehrman < 2.35f);

    // Cutscene s21_00_0010 id=308: gamma = 1.81 -> inv = 1/1.81 (~0.5525).
    const float inv_high = Vulkan::ComputeYebisInvBloomLuminanceGamma(1.81f);
    assert(Near(inv_high, 1.0f / 1.81f, 1e-4f));

    // Extreme garbage values stay safely clamped.
    assert(Near(Vulkan::ComputeYebisInvBloomLuminanceGamma(0.001f), 10.0f));
    assert(Near(Vulkan::ComputeYebisInvBloomLuminanceGamma(100.0f), 0.1f));
}

void TestBrightPassRemapFactor() {
    // Zero/negative excess -> zero gain.
    assert(Vulkan::EvalYebisBrightPassGain(0.0f, 0.23f) == 0.0f);
    assert(Vulkan::EvalYebisBrightPassGain(-1.0f, 0.23f) == 0.0f);

    // remap == 1.0 -> exact identity.
    assert(Near(Vulkan::EvalYebisBrightPassGain(0.42f, 1.0f), 0.42f));

    // Gehrman cut0050 (remap = 0.23): compresses bright fire while keeping shadows soft.
    const float g_fire = Vulkan::EvalYebisBrightPassGain(1.0f, 0.23f);
    assert(Near(g_fire, 0.23f, 1e-3f)); // Exact algebraic identity: at ex=1, gain == remap!
    const float g_dark = Vulkan::EvalYebisBrightPassGain(0.02f, 0.23f);
    assert(g_dark > 0.01f && g_dark < 0.02f);

    // Cutscene s21_00_0010 id=316 (remap = 6.00) & id=306 (remap = 3.04):
    // For remap > 1.0, ex*(k0+ex)+1 drops below 1.0 (down to 1/remap^2 at ex = 1 - 2/remap^2).
    // Must match exact ps_4eb5a42f identity gain(ex=1.0, remap) == remap without clamping sqrt!
    assert(Near(Vulkan::EvalYebisBrightPassGain(1.0f, 3.04f), 3.04f, 1e-3f));
    assert(Near(Vulkan::EvalYebisBrightPassGain(1.0f, 6.00f), 6.00f, 1e-3f));

    // Minimum radicand point for remap = 6.0 (ex = 1 - 2/36 = 0.94444): strictly finite & positive.
    const float g_min_rad = Vulkan::EvalYebisBrightPassGain(17.0f / 18.0f, 6.00f);
    assert(std::isfinite(g_min_rad) && g_min_rad > 4.5f && g_min_rad < 6.0f);
}

void TestMadLumGammaCut0050Parity() {
    // Gehrman cutscene s21_00_0040 cut0050 (Bloom 305):
    //   GlareLuminance = 36.98, GlareThreshold = 0.00, RemapFactor = 0.23,
    //   BloomLuminanceGamma = 0.43, GlareNumLevels = 8, GlareShape = 1 (scale = 1.0).
    // Per-level weight = 0.035 * 36.98 = 1.2943; total 8-level sum = 10.3544 * avg_bp.
    const float inv_gamma = Vulkan::ComputeYebisInvBloomLuminanceGamma(0.43f);

    // 1. Dark cloak pixel (exposed HDR = 0.02) with modest ambient fire bleed:
    //    sum_lum ~ 0.35 -> pow(0.35, 2.3256) = 0.087 (crisp dark cloak, NO blinding white blowout!).
    float r = 0.42f, g = 0.35f, b = 0.28f; // avg RGB lum = 0.35
    Vulkan::ApplyYebisMadLumGamma(r, g, b, inv_gamma);
    const float dark_lum = (r + g + b) / 3.0f;
    assert(Near(dark_lum, std::pow(0.35f, 1.0f / 0.43f), 1e-3f));
    assert(dark_lum < 0.10f);
    // Hue ratios strictly preserved:
    assert(Near(r / g, 0.42f / 0.35f, 1e-4f));
    assert(Near(b / g, 0.28f / 0.35f, 1e-4f));

    // 2. Burning workshop fire behind Gehrman (exposed HDR = 1.0 -> bp = 0.23 -> sum ~ 1.5):
    //    pow(1.5, 2.3256) = 2.57 (intense golden fire glow, saturating to 1.0 at fire core).
    float fr = 2.1f, fg = 1.5f, fb = 0.9f; // avg RGB lum = 1.5
    Vulkan::ApplyYebisMadLumGamma(fr, fg, fb, inv_gamma);
    const float fire_lum = (fr + fg + fb) / 3.0f;
    assert(Near(fire_lum, std::pow(1.5f, 1.0f / 0.43f), 2e-3f));
    assert(fire_lum > 2.4f);

    // 3. gamma > 1.0 (s21_00_0010 id=308, gamma = 1.81 -> inv = 0.5525): boosts soft mid-glow.
    const float inv_high = Vulkan::ComputeYebisInvBloomLuminanceGamma(1.81f);
    float hr = 0.25f, hg = 0.25f, hb = 0.25f;
    Vulkan::ApplyYebisMadLumGamma(hr, hg, hb, inv_high);
    assert(Near(hr, std::pow(0.25f, 1.0f / 1.81f), 1e-3f));
    assert(hr > 0.45f);

    // 4. gamma == 1.0 (all regular Bloodborne maps): bit-for-bit identity.
    float nr = 0.12345f, ng = 0.67890f, nb = 0.24680f;
    Vulkan::ApplyYebisMadLumGamma(nr, ng, nb, 1.0f);
    assert(nr == 0.12345f && ng == 0.67890f && nb == 0.24680f);

    // 5. Zero bloom remains strictly zero (no NaN from log2(0)).
    float zr = 0.0f, zg = 0.0f, zb = 0.0f;
    Vulkan::ApplyYebisMadLumGamma(zr, zg, zb, inv_gamma);
    assert(zr == 0.0f && zg == 0.0f && zb == 0.0f);
}

} // namespace

int main() {
    TestInvBloomLuminanceGamma();
    TestBrightPassRemapFactor();
    TestMadLumGammaCut0050Parity();
    std::printf("yebis-bloom-math-test: ALL PASSED\n");
    return 0;
}

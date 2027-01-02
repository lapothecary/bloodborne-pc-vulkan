// SPDX-License-Identifier: GPL-2.0-or-later
// Saved FSR 4 choices must be safe before the first rendered frame on older GPUs.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <string>
#include <string_view>
#include <unistd.h>
#include "dantelion_gx/include/gx_runtime_flags.h"
#include "gpu/common/thread.h"
#include "bbport_settings.h"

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

int main() {
    using namespace BbSettings;
    char path[] = "/tmp/bbport-upscaler-test-XXXXXX";
    const int fd = mkstemp(path);
    assert(fd >= 0);
    close(fd);
    setenv("BB_CONFIG", path, 1);
    unsetenv("BB_UPSCALER");
    unsetenv("BB_UPSCALE_PRESET");
    unsetenv("BB_RENDER_RES");
    auto& s = Get();
    s.aa_mode = AaTaa;
    s.upscaler = UpscalerOff;
    s.preset = Performance;
    assert(EffectiveUpscaler() == UpscalerTaa && RenderPreset() == NativeAA && s.preset == Performance);
    Save();
    s.aa_mode = AaOff;
    s.upscaler = UpscalerFsr3;
    Load();
    assert(s.aa_mode == AaTaa && s.upscaler == UpscalerOff && EffectiveUpscaler() == UpscalerTaa &&
           s.preset == Performance);
    assert(RenderPreset() == NativeAA && !ResolutionNeedsRestart());
    s.upscaler = UpscalerFsr3;
    assert(RenderPreset() == Performance);
    for (bool fsr4 : {false, true}) {
        for (bool fsr411 : {false, true}) {
            for (int requested = 0; requested < UpscalerCount; ++requested) {
                FILE* config = std::fopen(path, "w");
                assert(config);
                std::fprintf(config, "upscaler=%s\npreset=3\noutput_res=2560x1440\n",
                             UpscalerName(requested));
                std::fclose(config);
                s.aa_mode_chosen = false;
                s.fsr4_problem = nullptr;
                Load();
                const int expected_loaded = (requested == UpscalerTaa) ? UpscalerOff : requested;
                assert(s.upscaler == expected_loaded);
                if (requested == UpscalerTaa) {
                    assert(s.aa_mode == AaTaa && EffectiveUpscaler() == UpscalerTaa);
                }
                ConfigureUpscalerSupport(fsr4, fsr411);
                const bool unsupported = (expected_loaded == UpscalerFsr4 && !fsr4) ||
                    (expected_loaded == UpscalerFsr411 && !(fsr4 && fsr411));
                const int expected_active =
                    (expected_loaded == UpscalerFsr411 && fsr4 && !fsr411)
                        ? UpscalerFsr4
                        : (unsupported ? UpscalerFsr3 : expected_loaded);
                assert(s.upscaler == expected_active);
                assert(s.fsr4_supported == fsr4);
                assert(s.fsr411_supported == (fsr4 && fsr411));
                assert(bool(s.fsr4_problem.load()) == unsupported);
                assert(s.preset == Performance && CurrentOutput() == (OutputSize{2560, 1440}));
                // Startup patch settings still describe the already applied guest patches.
                assert(s.startup_upscaler == expected_loaded);
                ConfigureUpscalerSupport(fsr4, fsr411);
                assert(s.upscaler == expected_active);
            }
        }
    }
    s.startup_preset = Quality;
    s.startup_upscaler = UpscalerFsr3;
    s.upscaler = UpscalerFsr3;
    s.preset = Performance;
    assert(RenderPreset() == Performance && !ResolutionNeedsRestart());
    setenv("BB_RENDER_RES", "1706x960", 1);
    s.output_res_auto = false;
    s.output_res = PackSize({2560, 1440});
    s.startup_output = CurrentOutput(); // Load with BB_OUTPUT_RES
    // Preset and provider changes are live via SceneTargets; only output_res changes under
    // FixedRenderSession() require a restart.
    assert(RenderPreset() == Performance && !ResolutionNeedsRestart());
    s.preset = Quality;
    assert(RenderPreset() == Quality && !ResolutionNeedsRestart());
    s.upscaler = UpscalerOff;
    assert(RenderPreset() == NativeAA && !ResolutionNeedsRestart());
    s.upscaler = UpscalerFsr4;
    assert(!ResolutionNeedsRestart());
    s.output_res = PackSize({3840, 2160});
    assert(ResolutionNeedsRestart());
    s.output_res = PackSize(s.startup_output);
    assert(!ResolutionNeedsRestart());
    s.aspect = Aspect21x9; // the same height in another aspect ratio: 3440x1440
    assert(CurrentOutput() == (OutputSize{3440, 1440}) && ResolutionNeedsRestart());
    s.aspect = AspectAuto;
    setenv("BB_RENDER_RES", "", 1);
    assert(!FixedRenderSession() && !ResolutionNeedsRestart());
    unsetenv("BB_RENDER_RES");
    // Auto: the monitor's group with its own size among them; the chosen height is kept.
    s.output_res = PackSize({1920, 1080});
    SetMonitor(2560, 1080);
    assert(ResolvedAspect(AspectAuto) == Aspect21x9 && CurrentOutput() == (OutputSize{2560, 1080}));
    SetMonitor(1366, 768);
    assert(ResolvedAspect(AspectAuto) == Aspect16x9 && Outputs(AspectAuto).IndexOf({1366, 768}) == 4);
    assert(CurrentOutput() == (OutputSize{1920, 1080}));
    assert(NearestOutput(Aspect32x9, {1920, 1080}) == (OutputSize{3840, 1080}));
    assert(NearestOutput(Aspect16x10, {1280, 720}) == (OutputSize{1280, 800}));
    assert(NearestOutput(Aspect4x3, {2560, 1080}) == (OutputSize{1440, 1080}));
    assert(NearestOutput(Aspect4x3, {2560, 1440}) == (OutputSize{1920, 1440}));
    SetMonitor(1024, 768);
    assert(ResolvedAspect(AspectAuto) == Aspect4x3);

    // Guest AA (Yebis2 / Pass 0x34/9 sub_e58c50) must NEVER execute when a temporal upscaler
    // (DLSS/DLAA/FSR/TAA) is active or when NativePostFX replaces guest FXAA with Vulkan FXAA 3.11.
    s.dlss_supported = true;
    s.effects[4] = true;
    s.aa_mode = AaFxaa;
    s.upscaler = UpscalerDlss;
    s.native_postfx = true;
    assert(!GuestGameAaWanted());
    s.native_postfx = false;
    assert(!GuestGameAaWanted()); // Still off while DLSS is active!
    s.upscaler = UpscalerFsr3;
    assert(!GuestGameAaWanted()); // Still off while FSR 3.1 is active!
    s.upscaler = UpscalerOff;
    s.aa_mode = AaDlaa;
    assert(!GuestGameAaWanted()); // Still off while DLAA is active!
    s.aa_mode = AaTaa;
    assert(!GuestGameAaWanted()); // Still off while TAA is active!
    s.aa_mode = AaSmaa;
    assert(!GuestGameAaWanted()); // Still off while SMAA is active!
    s.aa_mode = AaFxaa;
    s.native_postfx = true;
    assert(!GuestGameAaWanted()); // NativePostFX uses single-pass Vulkan FXAA 3.11 (no double FXAA)
    s.native_postfx = false;
    assert(GuestGameAaWanted());  // Legacy Yebis2 + FXAA + Upscaler Off => guest FXAA active
    s.effects[4] = false;
    assert(!GuestGameAaWanted());

    std::remove(path);
    std::puts("Upscaler support: saved choices, guest AA gating, and FSR 3.1 fallback PASS");
}

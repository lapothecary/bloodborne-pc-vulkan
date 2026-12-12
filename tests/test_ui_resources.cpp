// SPDX-License-Identifier: GPL-2.0-or-later
// Pure-function regression tests for EnsureUiResources live-resize allocation & low-VRAM release.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include "gpu/upscale/ui_composition.h"

namespace {

constexpr int32_t kFmtRgba8 = 37;       // VK_FORMAT_R8G8B8A8_UNORM
constexpr int32_t kFmtRgb10A2 = 64;     // VK_FORMAT_A2B10G10R10_UNORM_PACK32
constexpr int32_t kFmtD32 = 126;        // VK_FORMAT_D32_SFLOAT
constexpr int32_t kFmtD32S8 = 130;      // VK_FORMAT_D32_SFLOAT_S8_UINT

Vulkan::UiComposition::UiResourceState AllocatedState(uint32_t w, uint32_t h, int32_t cfmt,
                                                        int32_t dfmt) {
    return {
        .has_color_image = true,
        .color_extent_w = w,
        .color_extent_h = h,
        .color_format = cfmt,
        .has_color_views = true,
        .has_depth_image = true,
        .depth_extent_w = w,
        .depth_extent_h = h,
        .depth_format = dfmt,
        .has_depth_view = true,
    };
}

} // namespace

int main() {
    using namespace Vulkan::UiComposition;

    // 1. Cold allocation: neither image exists yet -> allocate both without GPU waitIdle.
    {
        const UiResourceState empty{};
        const auto d = DecideUiResources(empty, 2560, 1440, kFmtRgba8, kFmtD32S8);
        assert(d.recreate_color && d.recreate_depth);
        assert(!d.needs_sync_finish);
        assert(d.bump_generation);
    }

    // 2. Steady state: exact match on both extents and formats -> pure no-op.
    {
        const auto cur = AllocatedState(2560, 1440, kFmtRgba8, kFmtD32S8);
        const auto d = DecideUiResources(cur, 2560, 1440, kFmtRgba8, kFmtD32S8);
        assert(!d.recreate_color && !d.recreate_depth);
        assert(!d.needs_sync_finish && !d.bump_generation);
    }

    // 3. Downsize after zero-copy ui_in_place (5120x2880 -> 2560x1440):
    //    Allocated images are still 5120x2880 even though ui_width/ui_height were updated in-place.
    //    Must recreate both targets + sync + bump generation (prevents 25% top-left quadrant bug).
    {
        const auto oversized = AllocatedState(5120, 2880, kFmtRgba8, kFmtD32S8);
        const auto d = DecideUiResources(oversized, 2560, 1440, kFmtRgba8, kFmtD32S8);
        assert(d.recreate_color && d.recreate_depth);
        assert(d.needs_sync_finish && d.bump_generation);
    }

    // 4. Upsize after zero-copy ui_in_place (1920x1080 -> 2560x1440):
    //    Allocated images are still 1920x1080 while new output is 2560x1440.
    //    Must recreate both targets + sync + bump generation (prevents OOB ROP / NVRM Xid 31).
    {
        const auto undersized = AllocatedState(1920, 1080, kFmtRgba8, kFmtD32S8);
        const auto d = DecideUiResources(undersized, 2560, 1440, kFmtRgba8, kFmtD32S8);
        assert(d.recreate_color && d.recreate_depth);
        assert(d.needs_sync_finish && d.bump_generation);
    }

    // 5. Same width, different aspect height (2560x1440 -> 2560x1080 ultrawide switch):
    //    Must detect height-only mismatch.
    {
        const auto cur = AllocatedState(2560, 1440, kFmtRgba8, kFmtD32S8);
        const auto d = DecideUiResources(cur, 2560, 1080, kFmtRgba8, kFmtD32S8);
        assert(d.recreate_color && d.recreate_depth);
        assert(d.needs_sync_finish && d.bump_generation);
    }

    // 6. Color format change only (SDR RGBA8 -> HDR10 RGB10A2):
    //    Recreates color image, preserves depth image, syncs & bumps generation.
    {
        const auto cur = AllocatedState(2560, 1440, kFmtRgba8, kFmtD32S8);
        const auto d = DecideUiResources(cur, 2560, 1440, kFmtRgb10A2, kFmtD32S8);
        assert(d.recreate_color && !d.recreate_depth);
        assert(d.needs_sync_finish && d.bump_generation);
    }

    // 7. Depth format change only (D32 -> D32S8):
    //    Recreates depth image, preserves color image, syncs & bumps generation.
    {
        const auto cur = AllocatedState(2560, 1440, kFmtRgba8, kFmtD32);
        const auto d = DecideUiResources(cur, 2560, 1440, kFmtRgba8, kFmtD32S8);
        assert(!d.recreate_color && d.recreate_depth);
        assert(d.needs_sync_finish && d.bump_generation);
    }

    // 8. Orphan view left over with released image still requires GPU sync before destruction.
    {
        UiResourceState orphan{};
        orphan.has_color_views = true;
        const auto d = DecideUiResources(orphan, 1920, 1080, kFmtRgba8, kFmtD32S8);
        assert(d.recreate_color && d.recreate_depth);
        assert(d.needs_sync_finish && d.bump_generation);
    }

    // 9. Low-VRAM release transitions and subsequent cold re-allocation:
    {
        // High-VRAM GPU never releases on in-place streak.
        assert(!ShouldReleaseLowVramUi(false, false, false, 120, true, false));
        // Low-VRAM GPU waits until 60 consecutive in-place frames with upscaler/FG/redirect idle.
        assert(!ShouldReleaseLowVramUi(false, false, false, 59, true, true));
        assert(!ShouldReleaseLowVramUi(true, false, false, 60, true, true));
        assert(!ShouldReleaseLowVramUi(false, true, false, 60, true, true));
        assert(!ShouldReleaseLowVramUi(false, false, true, 60, true, true));
        assert(!ShouldReleaseLowVramUi(false, false, false, 60, false, true));
        assert(ShouldReleaseLowVramUi(false, false, false, 60, true, true));

        // After ReleaseUiResources() clears both images & views, the next off-screen UI frame
        // reallocates cleanly without an unnecessary scheduler.Finish().
        const UiResourceState released{};
        const auto d = DecideUiResources(released, 1920, 1200, kFmtRgba8, kFmtD32S8);
        assert(d.recreate_color && d.recreate_depth);
        assert(!d.needs_sync_finish && d.bump_generation);
    }

    std::puts("UI resources: PASS (cold alloc, steady, 5120->2560 downsize, 1920->2560 upsize, format switch, low-VRAM release)");
    return 0;
}

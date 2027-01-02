// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <cmath>

namespace Vulkan::SceneResolution {
struct Size {
    uint32_t width = 1920, height = 1080;
    bool operator==(const Size&) const = default;
};
inline Size ForPreset(int preset, Size output = {}) {
    // Even dimensions for half-resolution effects; match the preset labels exactly.
    constexpr std::array<double, 5> scales{1.0, 1.5, 1.7, 2.0, 3.0};
    const double scale = scales[std::clamp(preset, 0, 4)];
    return {uint32_t(std::max(1l, std::lround(output.width / scale / 2)) * 2),
            uint32_t(std::max(1l, std::lround(output.height / scale / 2)) * 2)};
}
/// Uniformly fits `desired` inside `limit` while preserving `desired`'s aspect ratio and even
/// dimensions. Prevents tall aspect switches (e.g. 4:3 2048x1536 or 16:10 2560x1600 on a
/// 5120x1440/2560x1440 startup canvas) from snapping to `limit` with `render_width > output_width`.
inline Size FitInside(Size desired, Size limit) {
    if (desired.width == 0 || desired.height == 0 || limit.width < 2 || limit.height < 2) {
        return desired;
    }
    if (desired.width <= limit.width && desired.height <= limit.height) {
        return desired;
    }
    const double scale = std::min(double(limit.width) / double(desired.width),
                                  double(limit.height) / double(desired.height));
    const uint32_t max_w = std::min(desired.width, limit.width & ~1u);
    const uint32_t max_h = std::min(desired.height, limit.height & ~1u);
    const uint32_t w = std::clamp<uint32_t>(
        uint32_t(std::max(1l, std::lround(desired.width * scale / 2.0)) * 2), 2u, max_w);
    const uint32_t h = std::clamp<uint32_t>(
        uint32_t(std::max(1l, std::lround(desired.height * scale / 2.0)) * 2), 2u, max_h);
    return {w, h};
}
constexpr uint32_t Pack(Size size) { return size.width | (size.height << 16); }
constexpr Size Unpack(uint32_t packed) {
    return packed ? Size{packed & 65535u, packed >> 16} : Size{};
}
// A proxy and the guest-size image hold the same logical surface. Native shader reads
// need a resolve after proxy writes; native writes invalidate the cached proxy.
struct Coherence {
    bool valid = false, dirty = false;
    void ProxyWrite() { valid = dirty = true; }
    void CopiedToProxy() { valid = true; dirty = false; }
    void Resolved() { dirty = false; }
    void NativeWrite() { valid = dirty = false; }
};
} // namespace Vulkan::SceneResolution

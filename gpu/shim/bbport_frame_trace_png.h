// SPDX-License-Identifier: GPL-2.0-or-later
// Self-contained CapFrameX-style frametime chart PNG renderer (pure C++20 + zlib).
// Runs asynchronously on the FrameTrace writer thread so gameplay/present threads never stall.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <zlib.h>

#include "bbport_frame_trace_font.h"

namespace BbFrameTracePng {

struct Stats {
    double avg = 0.0;
    double p50 = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
    double max_v = 0.0;
    double lt2_pct = 0.0;
    double lt4_pct = 0.0;
    double lt8_pct = 0.0;
    double lt12_pct = 0.0;
    double gt12_pct = 0.0;
    std::uint32_t count = 0;
    std::uint32_t over_20 = 0;
    std::uint32_t diff_gt12_count = 0;
    double max_diff_ms = 0.0;
};

enum class SmoothnessTier : std::uint8_t {
    Smooth = 0,
    SlightStuttering = 1,
    Stuttering = 2,
    HeavyStuttering = 3,
};

struct SmoothnessVerdict {
    SmoothnessTier tier = SmoothnessTier::Smooth;
    const char* label = "Smooth";
};

/// 4-tier frame-pacing verdict for the PNG summary badge:
///   >= 95% (<2ms) -> Smooth (demoted to Slight Stuttering if a severe >=25 ms hitch delta or
///                    >=0.25% >12 ms spikes occurred so single big freezes don't read as green Smooth)
///   85%..95%      -> Slight Stuttering
///   65%..85%      -> Stuttering
///   < 65%         -> Heavy Stuttering
inline constexpr SmoothnessVerdict ClassifySmoothness(const Stats& s) noexcept {
    if (s.lt2_pct < 65.0) {
        return {SmoothnessTier::HeavyStuttering, "Heavy Stuttering"};
    }
    if (s.lt2_pct < 85.0) {
        return {SmoothnessTier::Stuttering, "Stuttering"};
    }
    if (s.lt2_pct < 95.0) {
        return {SmoothnessTier::SlightStuttering, "Slight Stuttering"};
    }
    if (s.max_diff_ms >= 25.0 || s.gt12_pct >= 0.25) {
        return {SmoothnessTier::SlightStuttering, "Slight Stuttering"};
    }
    return {SmoothnessTier::Smooth, "Smooth"};
}

inline constexpr int kCanvasWidth = 1600;
inline constexpr int kCanvasHeight = 834;

struct ChartInput {
    std::string timestamp_iso;
    std::string gpu_name;
    std::string cpu_name;
    std::string present_mode;
    std::string present_queue_tag;
    std::string upscaler_label;
    std::string low_latency;
    std::string location;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    int display_hz = 0;
    int fps_cap = 0;
    double duration_s = 0.0;

    Stats pres_stats{};
    Stats disp_stats{};
    double gpu_p50_ms = 0.0;
    double until_disp_p50_ms = 0.0;

    // Privacy-safe aggregate background (other apps) vs system resource averages (-1 = unavailable).
    double bg_cpu_pct = -1.0;
    double sys_cpu_pct = -1.0;
    double bg_gpu_pct = -1.0;
    double gpu_drv_util_pct = -1.0;
    double bg_vram_gb = -1.0;
    double vram_sys_gb = 0.0;
    double vram_total_gb = 0.0;
    double bg_ram_gb = -1.0;
    double ram_sys_gb = 0.0;
    double ram_total_gb = 0.0;

    // Parallel per-frame arrays (same length >= 2).
    std::vector<double> time_s;
    std::vector<double> pres_ms;
    std::vector<double> gpu_busy_ms;
};

namespace detail {

struct Color {
    std::uint8_t r, g, b;
};

inline constexpr Color kBgCanvas{0xF4, 0xF6, 0xF9};
inline constexpr Color kCardFill{0xFF, 0xFF, 0xFF};
inline constexpr Color kCardBorder{0xD8, 0xDF, 0xE8};
inline constexpr Color kGridLine{0xE8, 0xED, 0xF4};
inline constexpr Color kAxisLine{0xB8, 0xC2, 0xD0};
inline constexpr Color kTextPrimary{0x1B, 0x22, 0x30};
inline constexpr Color kTextMuted{0x5A, 0x65, 0x78};
inline constexpr Color kLinePresent{0x58, 0xB3, 0x18};
inline constexpr Color kLineGpu{0x3B, 0x82, 0xF6};
inline constexpr Color kLineCap{0x94, 0xA3, 0xB8};
inline constexpr Color kClipRed{0xDC, 0x26, 0x26};
inline constexpr Color kGoodGreen{0x16, 0x8A, 0x3E};
inline constexpr Color kWarnAmber{0xC9, 0x70, 0x06};
inline constexpr Color kStutterOrange{0xD9, 0x5B, 0x12};

// Exact CapFrameX 5-bucket consecutive-delta palette.
inline constexpr std::array<Color, 5> kBucketColors{{
    {0x1E, 0x96, 0xFC}, // < 2ms
    {0x0A, 0x6E, 0xA8}, // < 4ms
    {0xF5, 0xA6, 0x23}, // < 8ms
    {0xE6, 0x7E, 0x22}, // < 12ms
    {0xC0, 0x39, 0x2B}, // > 12ms
}};

struct Canvas {
    int w = 0;
    int h = 0;
    std::vector<std::uint8_t> rgb;

    Canvas(int width, int height, Color bg) : w(width), h(height), rgb(std::size_t(width) * height * 3) {
        for (int i = 0; i < width * height; ++i) {
            rgb[std::size_t(i) * 3 + 0] = bg.r;
            rgb[std::size_t(i) * 3 + 1] = bg.g;
            rgb[std::size_t(i) * 3 + 2] = bg.b;
        }
    }

    void SetPixel(int x, int y, Color c) noexcept {
        if (x < 0 || x >= w || y < 0 || y >= h) return;
        const std::size_t off = (std::size_t(y) * w + std::size_t(x)) * 3;
        rgb[off + 0] = c.r;
        rgb[off + 1] = c.g;
        rgb[off + 2] = c.b;
    }

    void BlendPixel(int x, int y, Color c, int alpha255) noexcept {
        if (x < 0 || x >= w || y < 0 || y >= h || alpha255 <= 0) return;
        if (alpha255 >= 255) {
            SetPixel(x, y, c);
            return;
        }
        const std::size_t off = (std::size_t(y) * w + std::size_t(x)) * 3;
        const int inv = 255 - alpha255;
        rgb[off + 0] = static_cast<std::uint8_t>((int(c.r) * alpha255 + int(rgb[off + 0]) * inv + 127) / 255);
        rgb[off + 1] = static_cast<std::uint8_t>((int(c.g) * alpha255 + int(rgb[off + 1]) * inv + 127) / 255);
        rgb[off + 2] = static_cast<std::uint8_t>((int(c.b) * alpha255 + int(rgb[off + 2]) * inv + 127) / 255);
    }

    void FillRect(int x0, int y0, int x1, int y1, Color c) noexcept {
        x0 = std::clamp(x0, 0, w);
        y0 = std::clamp(y0, 0, h);
        x1 = std::clamp(x1, 0, w);
        y1 = std::clamp(y1, 0, h);
        for (int y = y0; y < y1; ++y) {
            std::uint8_t* row = rgb.data() + (std::size_t(y) * w + std::size_t(x0)) * 3;
            for (int x = x0; x < x1; ++x) {
                row[0] = c.r;
                row[1] = c.g;
                row[2] = c.b;
                row += 3;
            }
        }
    }

    void DrawRectBorder(int x0, int y0, int x1, int y1, Color c) noexcept {
        FillRect(x0, y0, x1, y0 + 1, c);
        FillRect(x0, y1 - 1, x1, y1, c);
        FillRect(x0, y0, x0 + 1, y1, c);
        FillRect(x1 - 1, y0, x1, y1, c);
    }

    void DrawRoundedSwatch(int x, int y, int size, Color c) noexcept {
        FillRect(x + 1, y, x + size - 1, y + size, c);
        FillRect(x, y + 1, x + size, y + size - 1, c);
    }

    void DrawHLineDashed(int x0, int x1, int y, Color c, int dash = 6, int gap = 4) noexcept {
        if (y < 0 || y >= h) return;
        const int period = dash + gap;
        for (int x = std::max(0, x0); x < std::min(w, x1); ++x) {
            if (((x - x0) % period) < dash) {
                SetPixel(x, y, c);
            }
        }
    }

    void DrawVSpan(int x, int y0, int y1, Color c, int alpha255 = 255, int thickness = 1) noexcept {
        if (y0 > y1) std::swap(y0, y1);
        for (int dx = 0; dx < thickness; ++dx) {
            for (int y = y0; y <= y1; ++y) {
                BlendPixel(x + dx, y, c, alpha255);
            }
        }
    }

    void DrawLine(int x0, int y0, int x1, int y1, Color c, int alpha255 = 255, int thickness = 1) noexcept {
        int dx = std::abs(x1 - x0);
        int dy = std::abs(y1 - y0);
        const int sx = x0 < x1 ? 1 : -1;
        const int sy = y0 < y1 ? 1 : -1;
        int err = dx - dy;
        for (;;) {
            for (int ty = 0; ty < thickness; ++ty) {
                for (int tx = 0; tx < thickness; ++tx) {
                    BlendPixel(x0 + tx, y0 + ty, c, alpha255);
                }
            }
            if (x0 == x1 && y0 == y1) break;
            const int e2 = err * 2;
            if (e2 > -dy) {
                err -= dy;
                x0 += sx;
            }
            if (e2 < dx) {
                err += dx;
                y0 += sy;
            }
        }
    }

    static int MeasureText(const BbFrameTracePngFont::BitmapFont& f, std::string_view text) noexcept {
        int total = 0;
        for (char ch : text) {
            const unsigned char uc = static_cast<unsigned char>(ch);
            const int idx = (uc >= 32 && uc <= 126) ? int(uc - 32) : int('?' - 32);
            total += f.glyphs[idx].advance;
        }
        return total;
    }

    void DrawText(const BbFrameTracePngFont::BitmapFont& f, int x, int y, std::string_view text,
                  Color c) noexcept {
        int pen_x = x;
        for (char ch : text) {
            const unsigned char uc = static_cast<unsigned char>(ch);
            const int idx = (uc >= 32 && uc <= 126) ? int(uc - 32) : int('?' - 32);
            const auto& g = f.glyphs[idx];
            const int gx0 = pen_x + g.xoff;
            const int gy0 = y + g.yoff;
            const std::uint8_t* ptr = f.alpha4 + g.offset;
            const int total = int(g.width) * int(g.height);
            for (int i = 0; i < total; ++i) {
                const std::uint8_t packed = ptr[i >> 1];
                const int nib = (i & 1) == 0 ? (packed >> 4) : (packed & 0x0F);
                if (nib > 0) {
                    const int px = gx0 + (i % g.width);
                    const int py = gy0 + (i / g.width);
                    BlendPixel(px, py, c, nib * 17);
                }
            }
            pen_x += g.advance;
        }
    }

    // Draws text rotated 90 degrees counter-clockwise, centered vertically around (cx, cy).
    void DrawTextVerticalCCW(const BbFrameTracePngFont::BitmapFont& f, int cx, int cy,
                             std::string_view text, Color c) noexcept {
        const int tw = MeasureText(f, text);
        const int start_y = cy + tw / 2;
        const int start_x = cx - f.line_height / 2;
        int pen = 0;
        for (char ch : text) {
            const unsigned char uc = static_cast<unsigned char>(ch);
            const int idx = (uc >= 32 && uc <= 126) ? int(uc - 32) : int('?' - 32);
            const auto& g = f.glyphs[idx];
            const std::uint8_t* ptr = f.alpha4 + g.offset;
            const int total = int(g.width) * int(g.height);
            for (int i = 0; i < total; ++i) {
                const std::uint8_t packed = ptr[i >> 1];
                const int nib = (i & 1) == 0 ? (packed >> 4) : (packed & 0x0F);
                if (nib > 0) {
                    const int lx = pen + g.xoff + (i % g.width);
                    const int ly = g.yoff + (i / g.width);
                    BlendPixel(start_x + ly, start_y - lx, c, nib * 17);
                }
            }
            pen += g.advance;
        }
    }
};

inline std::string Ellipsize(const BbFrameTracePngFont::BitmapFont& f, std::string_view text,
                             int max_w) {
    if (Canvas::MeasureText(f, text) <= max_w) {
        return std::string(text);
    }
    const int dots_w = Canvas::MeasureText(f, "...");
    std::string out;
    int cur_w = 0;
    for (char ch : text) {
        const unsigned char uc = static_cast<unsigned char>(ch);
        const int idx = (uc >= 32 && uc <= 126) ? int(uc - 32) : int('?' - 32);
        const int adv = f.glyphs[idx].advance;
        if (cur_w + adv + dots_w > max_w) break;
        out.push_back(ch);
        cur_w += adv;
    }
    out += "...";
    return out;
}

inline std::string ShortenHwName(std::string s, std::size_t max_chars) {
    auto erase_prefix = [&](std::string_view pfx) {
        if (s.rfind(pfx, 0) == 0) {
            s.erase(0, pfx.size());
        }
    };
    erase_prefix("NVIDIA GeForce ");
    erase_prefix("AMD Radeon ");
    erase_prefix("Intel(R) Core(TM) ");
    erase_prefix("13th Gen Intel(R) Core(TM) ");
    erase_prefix("12th Gen Intel(R) Core(TM) ");
    erase_prefix("14th Gen Intel(R) Core(TM) ");
    if (const auto p = s.find(" Processor"); p != std::string::npos) {
        s.erase(p);
    }
    if (s.size() > max_chars && max_chars > 3) {
        s.resize(max_chars - 3);
        s += "...";
    }
    return s;
}

inline void AppendBE32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<std::uint8_t>(v & 0xFF));
}

inline void AppendPngChunk(std::vector<std::uint8_t>& out, const char type[4],
                           const std::uint8_t* data, std::size_t len) {
    AppendBE32(out, static_cast<std::uint32_t>(len));
    out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(type),
               reinterpret_cast<const std::uint8_t*>(type) + 4);
    if (len > 0) {
        out.insert(out.end(), data, data + len);
    }
    uLong crc = crc32(0L, Z_NULL, 0);
    crc = crc32(crc, reinterpret_cast<const Bytef*>(type), 4);
    if (len > 0) {
        crc = crc32(crc, reinterpret_cast<const Bytef*>(data), static_cast<uInt>(len));
    }
    AppendBE32(out, static_cast<std::uint32_t>(crc));
}

inline bool EncodeCanvasToPng(const Canvas& canvas, std::vector<std::uint8_t>& png_out) {
    if (canvas.w <= 0 || canvas.h <= 0) return false;
    const std::size_t row_bytes = std::size_t(canvas.w) * 3;
    std::vector<std::uint8_t> raw;
    raw.resize(std::size_t(canvas.h) * (1 + row_bytes));
    // PNG Sub filter (type 1) compresses flat UI/chart regions ~4-6x smaller than None (type 0).
    for (int y = 0; y < canvas.h; ++y) {
        const std::uint8_t* src = canvas.rgb.data() + std::size_t(y) * row_bytes;
        std::uint8_t* dst = raw.data() + std::size_t(y) * (1 + row_bytes);
        dst[0] = 1;
        for (std::size_t i = 0; i < row_bytes; ++i) {
            const std::uint8_t left = (i >= 3) ? src[i - 3] : 0;
            dst[1 + i] = static_cast<std::uint8_t>(src[i] - left);
        }
    }

    uLongf comp_cap = compressBound(static_cast<uLong>(raw.size()));
    std::vector<std::uint8_t> comp(comp_cap);
    if (compress2(comp.data(), &comp_cap, raw.data(), static_cast<uLong>(raw.size()), 6) != Z_OK) {
        return false;
    }
    comp.resize(comp_cap);

    png_out.clear();
    png_out.reserve(comp.size() + 128);
    static constexpr std::uint8_t kSig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    png_out.insert(png_out.end(), std::begin(kSig), std::end(kSig));

    std::uint8_t ihdr[13]{};
    ihdr[0] = static_cast<std::uint8_t>((canvas.w >> 24) & 0xFF);
    ihdr[1] = static_cast<std::uint8_t>((canvas.w >> 16) & 0xFF);
    ihdr[2] = static_cast<std::uint8_t>((canvas.w >> 8) & 0xFF);
    ihdr[3] = static_cast<std::uint8_t>(canvas.w & 0xFF);
    ihdr[4] = static_cast<std::uint8_t>((canvas.h >> 24) & 0xFF);
    ihdr[5] = static_cast<std::uint8_t>((canvas.h >> 16) & 0xFF);
    ihdr[6] = static_cast<std::uint8_t>((canvas.h >> 8) & 0xFF);
    ihdr[7] = static_cast<std::uint8_t>(canvas.h & 0xFF);
    ihdr[8] = 8; // bit depth
    ihdr[9] = 2; // RGB
    AppendPngChunk(png_out, "IHDR", ihdr, sizeof(ihdr));
    AppendPngChunk(png_out, "IDAT", comp.data(), comp.size());
    AppendPngChunk(png_out, "IEND", nullptr, 0);
    return true;
}

inline double ChooseYMax(const Stats& st) noexcept {
    const double want = std::max({20.0, st.p99 * 1.35, std::min(st.max_v * 1.12, 100.0)});
    static constexpr double kCeilings[] = {20.0, 25.0, 30.0, 40.0, 50.0, 60.0, 80.0, 100.0};
    for (double c : kCeilings) {
        if (want <= c) return c;
    }
    return 100.0;
}

inline double ChooseTimeStep(double duration_s) noexcept {
    if (duration_s <= 6.0) return 1.0;
    if (duration_s <= 15.0) return 2.0;
    if (duration_s <= 40.0) return 5.0;
    if (duration_s <= 80.0) return 10.0;
    return 15.0;
}

} // namespace detail

inline bool RenderFrametimePngBytes(const ChartInput& in, std::vector<std::uint8_t>& png_out) {
    if (in.pres_ms.size() < 2 || in.time_s.size() != in.pres_ms.size()) {
        return false;
    }
    using namespace detail;
    const auto& f_reg = BbFrameTracePngFont::kRegular14;
    const auto& f_bold = BbFrameTracePngFont::kBold18;

    constexpr int kW = kCanvasWidth;
    constexpr int kH = kCanvasHeight;
    Canvas c(kW, kH, kBgCanvas);

    // =========================================================================
    // 1. Header Card (Title, Location, Hardware/Mode, BG Load, Summary Metrics)
    // =========================================================================
    c.FillRect(24, 14, kW - 24, 126, kCardFill);
    c.DrawRectBorder(24, 14, kW - 24, 126, kCardBorder);

    c.DrawText(f_bold, 40, 21, "Bloodborne PC Vulkan  -  Frametime Analysis", kTextPrimary);

    std::string right_hdr;
    if (!in.location.empty()) {
        right_hdr += "Location: " + in.location;
    }
    if (!in.timestamp_iso.empty()) {
        if (!right_hdr.empty()) right_hdr += "   |   ";
        right_hdr += in.timestamp_iso;
    }
    if (!right_hdr.empty()) {
        const std::string fit = Ellipsize(f_reg, right_hdr, 840);
        const int rw = Canvas::MeasureText(f_reg, fit);
        c.DrawText(f_reg, kW - 40 - rw, 25, fit, kTextMuted);
    }

    char hw_buf[448]{};
    const std::string cap_str = in.fps_cap > 0 ? ("Cap " + std::to_string(in.fps_cap)) : "Uncapped";
    std::string pmode_str = in.present_mode.empty() ? "Present" : in.present_mode;
    if (!in.present_queue_tag.empty()) {
        pmode_str += " (" + in.present_queue_tag + ")";
    }
    std::snprintf(
        hw_buf, sizeof(hw_buf), "%s  |  %s  |  %ux%u @ %dHz %s  |  %s  |  %s  |  %s",
        in.gpu_name.empty() ? "GPU" : in.gpu_name.c_str(),
        in.cpu_name.empty() ? "CPU" : ShortenHwName(in.cpu_name, 38).c_str(),
        in.width, in.height, in.display_hz, pmode_str.c_str(), cap_str.c_str(),
        in.upscaler_label.empty() ? "Native" : in.upscaler_label.c_str(),
        in.low_latency.empty() ? "LL Off" : in.low_latency.c_str());
    c.DrawText(f_reg, 40, 49, Ellipsize(f_reg, hw_buf, kW - 80), kTextMuted);

    // Privacy-safe aggregate background (other apps) load row (zero foreign process names).
    std::string bg_line = "BG Load (other apps): ";
    int bg_parts = 0;
    auto append_bg = [&](const char* part) {
        if (bg_parts++ > 0) bg_line += "   |   ";
        bg_line += part;
    };
    char bg_tmp[96]{};
    if (in.bg_cpu_pct >= 0.0) {
        if (in.sys_cpu_pct >= 0.0) {
            std::snprintf(bg_tmp, sizeof(bg_tmp), "CPU %.0f%% (Sys %.0f%%)", in.bg_cpu_pct,
                          in.sys_cpu_pct);
        } else {
            std::snprintf(bg_tmp, sizeof(bg_tmp), "CPU %.0f%%", in.bg_cpu_pct);
        }
        append_bg(bg_tmp);
    } else if (in.sys_cpu_pct >= 0.0) {
        std::snprintf(bg_tmp, sizeof(bg_tmp), "Sys CPU %.0f%%", in.sys_cpu_pct);
        append_bg(bg_tmp);
    }
    if (in.bg_gpu_pct >= 0.0 && in.gpu_drv_util_pct >= 0.0) {
        std::snprintf(bg_tmp, sizeof(bg_tmp), "GPU ~%.0f%% (Sys %.0f%%)", in.bg_gpu_pct,
                      in.gpu_drv_util_pct);
        append_bg(bg_tmp);
    } else if (in.gpu_drv_util_pct >= 0.0) {
        std::snprintf(bg_tmp, sizeof(bg_tmp), "Sys GPU %.0f%%", in.gpu_drv_util_pct);
        append_bg(bg_tmp);
    }
    if (in.bg_vram_gb >= 0.0) {
        if (in.vram_total_gb > 0.1) {
            std::snprintf(bg_tmp, sizeof(bg_tmp), "VRAM %.1f GB (Sys %.1f/%.1f GB)", in.bg_vram_gb,
                          in.vram_sys_gb, in.vram_total_gb);
        } else {
            std::snprintf(bg_tmp, sizeof(bg_tmp), "VRAM %.1f GB", in.bg_vram_gb);
        }
        append_bg(bg_tmp);
    } else if (in.vram_total_gb > 0.1 && in.vram_sys_gb > 0.01) {
        std::snprintf(bg_tmp, sizeof(bg_tmp), "Sys VRAM %.1f/%.1f GB", in.vram_sys_gb,
                      in.vram_total_gb);
        append_bg(bg_tmp);
    }
    if (in.bg_ram_gb >= 0.0) {
        if (in.ram_total_gb > 0.1) {
            std::snprintf(bg_tmp, sizeof(bg_tmp), "RAM %.1f GB (Sys %.1f/%.1f GB)", in.bg_ram_gb,
                          in.ram_sys_gb, in.ram_total_gb);
        } else {
            std::snprintf(bg_tmp, sizeof(bg_tmp), "RAM %.1f GB", in.bg_ram_gb);
        }
        append_bg(bg_tmp);
    } else if (in.ram_total_gb > 0.1 && in.ram_sys_gb > 0.01) {
        std::snprintf(bg_tmp, sizeof(bg_tmp), "Sys RAM %.1f/%.1f GB", in.ram_sys_gb,
                      in.ram_total_gb);
        append_bg(bg_tmp);
    }
    if (bg_parts == 0) {
        bg_line += "sensors unavailable";
    }
    const bool bg_elevated =
        (in.bg_cpu_pct >= 25.0) || (in.bg_gpu_pct >= 20.0) ||
        (in.vram_total_gb > 0.1 && (in.vram_sys_gb / in.vram_total_gb) >= 0.92);
    c.DrawText(f_reg, 40, 72, Ellipsize(f_reg, bg_line, kW - 80),
               bg_elevated ? kWarnAmber : kTextMuted);

    const SmoothnessVerdict verdict = ClassifySmoothness(in.pres_stats);
    Color badge_col = kGoodGreen;
    switch (verdict.tier) {
    case SmoothnessTier::Smooth:
        badge_col = kGoodGreen;
        break;
    case SmoothnessTier::SlightStuttering:
        badge_col = kWarnAmber;
        break;
    case SmoothnessTier::Stuttering:
        badge_col = kStutterOrange;
        break;
    case SmoothnessTier::HeavyStuttering:
        badge_col = kClipRed;
        break;
    }
    char badge[80]{};
    std::snprintf(badge, sizeof(badge), "%s (<2ms: %.2f%%)", verdict.label, in.pres_stats.lt2_pct);
    const int bw = Canvas::MeasureText(f_reg, badge);
    const int badge_x0 = kW - 56 - bw;
    c.FillRect(badge_x0, 95, kW - 36, 119, Color{0xF0, 0xF3, 0xF7});
    c.DrawRectBorder(badge_x0, 95, kW - 36, 119, badge_col);
    c.DrawText(f_reg, kW - 46 - bw, 100, badge, badge_col);

    const double avg_fps = in.pres_stats.avg > 0.01 ? (1000.0 / in.pres_stats.avg) : 0.0;
    char m_left[360]{};
    if (in.gpu_p50_ms > 0.01) {
        std::snprintf(
            m_left, sizeof(m_left),
            "Avg %.1f FPS (%.2f ms)  |  p50 %.2f ms  |  p95 %.2f ms  |  p99 %.2f ms  |  "
            "max %.2f ms  |  GPU p50 %.2f ms  |  Spikes(>12ms): %u  |  %zu frames (%.1fs)",
            avg_fps, in.pres_stats.avg, in.pres_stats.p50, in.pres_stats.p95, in.pres_stats.p99,
            in.pres_stats.max_v, in.gpu_p50_ms, in.pres_stats.diff_gt12_count, in.pres_ms.size(),
            in.duration_s);
    } else {
        std::snprintf(
            m_left, sizeof(m_left),
            "Avg %.1f FPS (%.2f ms)  |  p50 %.2f ms  |  p95 %.2f ms  |  p99 %.2f ms  |  "
            "max %.2f ms  |  Spikes(>12ms): %u  |  %zu frames (%.1fs)",
            avg_fps, in.pres_stats.avg, in.pres_stats.p50, in.pres_stats.p95, in.pres_stats.p99,
            in.pres_stats.max_v, in.pres_stats.diff_gt12_count, in.pres_ms.size(), in.duration_s);
    }
    c.DrawText(f_reg, 40, 100, Ellipsize(f_reg, m_left, std::max(200, badge_x0 - 54)), kTextPrimary);

    // =========================================================================
    // 2. Top Card: Present Frametime [ms] & GPU Busy [ms] Time-Series Plot
    // =========================================================================
    constexpr int kTopY0 = 138;
    constexpr int kTopY1 = 522;
    c.FillRect(24, kTopY0, kW - 24, kTopY1, kCardFill);
    c.DrawRectBorder(24, kTopY0, kW - 24, kTopY1, kCardBorder);

    constexpr int px0 = 102;
    constexpr int py0 = kTopY0 + 38;
    constexpr int px1 = kW - 44;
    constexpr int py1 = kTopY1 - 36;
    constexpr int pw = px1 - px0;
    constexpr int ph = py1 - py0;

    const double y_max = ChooseYMax(in.pres_stats);
    const double t_end = std::max(in.duration_s, in.time_s.back() > 0.01 ? in.time_s.back() : 1.0);
    bool has_gpu_series = false;
    if (in.gpu_busy_ms.size() == in.pres_ms.size()) {
        for (double v : in.gpu_busy_ms) {
            if (v > 0.01) {
                has_gpu_series = true;
                break;
            }
        }
    }

    // Vertical Y-axis label (CapFrameX style).
    c.DrawTextVerticalCCW(f_reg, 44, (py0 + py1) / 2, "Present frametime [ms]", kTextPrimary);

    // Top-right legend inside the chart card.
    {
        int lx = px1;
        auto draw_legend_item = [&](std::string_view label, Color col, bool dashed) {
            const int tw = Canvas::MeasureText(f_reg, label);
            lx -= tw;
            c.DrawText(f_reg, lx, kTopY0 + 13, label, kTextPrimary);
            lx -= 24;
            if (dashed) {
                c.DrawHLineDashed(lx, lx + 18, kTopY0 + 20, col, 4, 3);
                c.DrawHLineDashed(lx, lx + 18, kTopY0 + 21, col, 4, 3);
            } else {
                c.FillRect(lx, kTopY0 + 19, lx + 18, kTopY0 + 23, col);
            }
            lx -= 22;
        };
        if (in.fps_cap > 0) {
            char cap_lbl[48]{};
            std::snprintf(cap_lbl, sizeof(cap_lbl), "Cap %d (%.2f ms)", in.fps_cap,
                          1000.0 / double(in.fps_cap));
            draw_legend_item(cap_lbl, kLineCap, true);
        }
        if (has_gpu_series) {
            draw_legend_item("GPU busy [ms]", kLineGpu, false);
        }
        draw_legend_item("Present frametime [ms]", kLinePresent, false);
    }

    if (in.pres_stats.max_v > y_max) {
        char clip_lbl[64]{};
        std::snprintf(clip_lbl, sizeof(clip_lbl), "Y-axis capped at %.0f ms (peak %.1f ms)", y_max,
                      in.pres_stats.max_v);
        c.DrawText(f_reg, px0 + 4, kTopY0 + 13, clip_lbl, kClipRed);
    }

    // Horizontal Y gridlines & ticks (5 intervals).
    constexpr int kYTicks = 5;
    for (int i = 0; i <= kYTicks; ++i) {
        const double val = y_max * double(i) / double(kYTicks);
        const int gy = py1 - int(std::llround(double(ph) * (val / y_max)));
        c.FillRect(px0, gy, px1, gy + 1, i == 0 ? kAxisLine : kGridLine);
        char lbl[24]{};
        std::snprintf(lbl, sizeof(lbl), "%.0f", val);
        const int lw = Canvas::MeasureText(f_reg, lbl);
        c.DrawText(f_reg, px0 - 10 - lw, gy - 7, lbl, kTextMuted);
    }

    // Vertical X gridlines & time ticks.
    const double t_step = ChooseTimeStep(t_end);
    for (double t = 0.0; t <= t_end + 0.25; t += t_step) {
        const int gx = px0 + int(std::llround(double(pw) * std::clamp(t / t_end, 0.0, 1.0)));
        c.FillRect(gx, py0, gx + 1, py1, t == 0.0 ? kAxisLine : kGridLine);
        char lbl[24]{};
        std::snprintf(lbl, sizeof(lbl), "%.0fs", t);
        const int lw = Canvas::MeasureText(f_reg, lbl);
        c.DrawText(f_reg, std::clamp(gx - lw / 2, px0, px1 - lw), py1 + 8, lbl, kTextMuted);
    }
    c.DrawRectBorder(px0, py0, px1 + 1, py1 + 1, kCardBorder);

    // Target FPS-cap dashed reference line.
    if (in.fps_cap > 0) {
        const double cap_ms = 1000.0 / double(in.fps_cap);
        if (cap_ms > 0.0 && cap_ms < y_max) {
            const int cy = py1 - int(std::llround(double(ph) * (cap_ms / y_max)));
            c.DrawHLineDashed(px0 + 1, px1, cy, kLineCap, 7, 5);
        }
    }

    // Helper: per-pixel-column min/max envelope preserves every sawtooth & 1-frame spike.
    auto draw_series = [&](const std::vector<double>& vals, Color col, int alpha255, int thick,
                           bool mark_clipped) {
        std::vector<int> col_min(std::size_t(pw + 1), 1 << 20);
        std::vector<int> col_max(std::size_t(pw + 1), -(1 << 20));
        std::vector<int> col_first(std::size_t(pw + 1), 0);
        std::vector<int> col_last(std::size_t(pw + 1), 0);
        std::vector<bool> col_has(std::size_t(pw + 1), false);
        std::vector<bool> col_clip(std::size_t(pw + 1), false);

        for (std::size_t i = 0; i < vals.size(); ++i) {
            const double v = vals[i];
            if (v <= 0.0) continue;
            const int xi = std::clamp(int(std::llround(double(pw) * (in.time_s[i] / t_end))), 0, pw);
            const bool clipped = v > y_max;
            const double vc = std::clamp(v, 0.0, y_max);
            const int yi = py1 - int(std::llround(double(ph) * (vc / y_max)));
            if (!col_has[std::size_t(xi)]) {
                col_has[std::size_t(xi)] = true;
                col_min[std::size_t(xi)] = yi;
                col_max[std::size_t(xi)] = yi;
                col_first[std::size_t(xi)] = yi;
            } else {
                col_min[std::size_t(xi)] = std::min(col_min[std::size_t(xi)], yi);
                col_max[std::size_t(xi)] = std::max(col_max[std::size_t(xi)], yi);
            }
            col_last[std::size_t(xi)] = yi;
            if (clipped) col_clip[std::size_t(xi)] = true;
        }

        int prev_x = -1;
        int prev_y = -1;
        for (int xi = 0; xi <= pw; ++xi) {
            if (!col_has[std::size_t(xi)]) continue;
            const int x = px0 + xi;
            if (prev_x >= 0) {
                c.DrawLine(prev_x, prev_y, x, col_first[std::size_t(xi)], col, alpha255, thick);
            }
            c.DrawVSpan(x, col_min[std::size_t(xi)], col_max[std::size_t(xi)], col, alpha255, thick);
            if (mark_clipped && col_clip[std::size_t(xi)]) {
                c.FillRect(x - 1, py0 + 1, x + 3, py0 + 7, kClipRed);
            }
            prev_x = x;
            prev_y = col_last[std::size_t(xi)];
        }
    };

    draw_series(in.pres_ms, kLinePresent, 255, 2, true);
    if (has_gpu_series) {
        draw_series(in.gpu_busy_ms, kLineGpu, 185, 1, false);
    }

    // =========================================================================
    // 3. Bottom Card: CapFrameX Consecutive Frametime Delta Buckets
    // =========================================================================
    constexpr int kBotY0 = 536;
    constexpr int kBotY1 = kH - 16;
    c.FillRect(24, kBotY0, kW - 24, kBotY1, kCardFill);
    c.DrawRectBorder(24, kBotY0, kW - 24, kBotY1, kCardBorder);

    const std::string_view bot_title = "Time differences between two consecutive frametime values";
    c.DrawText(f_bold, (kW - Canvas::MeasureText(f_bold, bot_title)) / 2, kBotY0 + 14, bot_title,
               kTextPrimary);

    static constexpr std::array<std::string_view, 5> kBucketNames{
        {"< 2ms", "< 4ms", "< 8ms", "< 12ms", "> 12ms"}};
    {
        int total_w = 0;
        for (int i = 0; i < 5; ++i) {
            total_w += 18 + 6 + Canvas::MeasureText(f_reg, kBucketNames[i]) + (i < 4 ? 22 : 0);
        }
        int lx = (kW - total_w) / 2;
        const int ly = kBotY0 + 46;
        for (int i = 0; i < 5; ++i) {
            c.DrawRoundedSwatch(lx, ly + 1, 14, kBucketColors[i]);
            lx += 20;
            c.DrawText(f_reg, lx, ly, kBucketNames[i], kTextPrimary);
            lx += Canvas::MeasureText(f_reg, kBucketNames[i]) + 22;
        }
    }

    const bool has_disp = in.disp_stats.count >= 10;
    const double min_lt2 =
        has_disp ? std::min(in.pres_stats.lt2_pct, in.disp_stats.lt2_pct) : in.pres_stats.lt2_pct;

    double axis_min = 0.0;
    int axis_ticks = 5;
    if (min_lt2 >= 98.0) {
        axis_min = 96.0;
        axis_ticks = 8; // 0.5% steps
    } else if (min_lt2 >= 94.0) {
        axis_min = 90.0;
        axis_ticks = 5; // 2.0% steps
    } else if (min_lt2 >= 84.0) {
        axis_min = 80.0;
        axis_ticks = 4; // 5.0% steps
    } else {
        axis_min = 0.0;
        axis_ticks = 5; // 20.0% steps
    }
    const double axis_span = 100.0 - axis_min;

    constexpr int bx0 = 228;
    constexpr int bx1 = kW - 56;
    constexpr int bw_bar = bx1 - bx0;
    const int bar_zone_top = kBotY0 + 96;
    const int bar_zone_bot = has_disp ? (kBotY0 + 216) : (kBotY0 + 186);

    // Axis ticks & vertical guides across bar zone.
    for (int i = 0; i <= axis_ticks; ++i) {
        const double pct = axis_min + axis_span * double(i) / double(axis_ticks);
        const int gx = bx0 + int(std::llround(double(bw_bar) * double(i) / double(axis_ticks)));
        c.FillRect(gx, bar_zone_top - 4, gx + 1, bar_zone_bot + 4, kGridLine);
        char lbl[24]{};
        std::snprintf(lbl, sizeof(lbl), axis_min >= 90.0 ? "%.2f%%" : "%.0f%%", pct);
        const int lw = Canvas::MeasureText(f_reg, lbl);
        c.DrawText(f_reg, std::clamp(gx - lw / 2, bx0 - 16, kW - 32 - lw), bar_zone_top - 22, lbl,
                   kTextMuted);
    }

    auto draw_stacked_bar = [&](int y0, int bar_h, std::string_view row_title,
                                std::string_view row_sub, const Stats& st) {
        c.DrawText(f_reg, 42, y0 + (bar_h >= 48 ? 10 : 6), row_title, kTextPrimary);
        c.DrawText(f_reg, 42, y0 + (bar_h >= 48 ? 29 : 24), Ellipsize(f_reg, row_sub, bx0 - 54),
                   kTextMuted);

        const std::array<double, 5> vals{
            st.lt2_pct, st.lt4_pct, st.lt8_pct, st.lt12_pct, st.gt12_pct};
        double acc = 0.0;
        for (int b = 0; b < 5; ++b) {
            const double p0 = acc;
            const double p1 = (b == 4) ? 100.0 : std::min(100.0, acc + vals[b]);
            acc = p1;
            if (p1 <= axis_min || p0 >= 100.0) continue;
            const double c0 = std::max(p0, axis_min);
            const double c1 = std::min(p1, 100.0);
            const int sx0 = bx0 + int(std::llround(double(bw_bar) * ((c0 - axis_min) / axis_span)));
            const int sx1 = bx0 + int(std::llround(double(bw_bar) * ((c1 - axis_min) / axis_span)));
            if (sx1 <= sx0) continue;
            c.FillRect(sx0, y0, sx1, y0 + bar_h, kBucketColors[b]);
            if (sx1 - sx0 >= 58 && vals[b] >= 0.05) {
                char seg_lbl[24]{};
                std::snprintf(seg_lbl, sizeof(seg_lbl), "%.1f%%", vals[b]);
                const int slw = Canvas::MeasureText(f_reg, seg_lbl);
                if (slw + 10 <= sx1 - sx0) {
                    const Color txt_c = (b == 2) ? kTextPrimary : Color{0xFF, 0xFF, 0xFF};
                    c.DrawText(f_reg, (sx0 + sx1 - slw) / 2, y0 + (bar_h - 14) / 2, seg_lbl, txt_c);
                }
            }
        }
        c.DrawRectBorder(bx0, y0, bx1, y0 + bar_h, kCardBorder);
    };

    const std::string gpu_short = ShortenHwName(in.gpu_name, 22);
    if (has_disp) {
        draw_stacked_bar(bar_zone_top + 4, 46, "Present", gpu_short, in.pres_stats);
        draw_stacked_bar(bar_zone_top + 62, 46, "HW Scanout", "VK_EXT_present_timing",
                         in.disp_stats);
    } else {
        draw_stacked_bar(bar_zone_top + 12, 60, "Present", gpu_short, in.pres_stats);
    }

    // Bottom exact numeric bucket strip (always readable even when tiny buckets are < 1px wide).
    char strip1[256]{};
    std::snprintf(
        strip1, sizeof(strip1),
        "Present delta:   <2ms %.2f%%   |   <4ms %.2f%%   |   <8ms %.2f%%   |   <12ms %.2f%%   |   "
        ">12ms %.2f%%",
        in.pres_stats.lt2_pct, in.pres_stats.lt4_pct, in.pres_stats.lt8_pct, in.pres_stats.lt12_pct,
        in.pres_stats.gt12_pct);
    const int s1y = has_disp ? (kBotY0 + 230) : (kBotY0 + 214);
    c.DrawText(f_reg, (kW - Canvas::MeasureText(f_reg, strip1)) / 2, s1y, strip1, kTextPrimary);

    if (has_disp) {
        char strip2[256]{};
        if (in.until_disp_p50_ms > 0.01) {
            std::snprintf(
                strip2, sizeof(strip2),
                "HW Scanout:   p50 %.2f ms  p99 %.2f ms  UntilDisp %.2f ms   |   <2ms %.2f%%   <4ms "
                "%.2f%%   <8ms %.2f%%   <12ms %.2f%%   >12ms %.2f%%",
                in.disp_stats.p50, in.disp_stats.p99, in.until_disp_p50_ms, in.disp_stats.lt2_pct,
                in.disp_stats.lt4_pct, in.disp_stats.lt8_pct, in.disp_stats.lt12_pct,
                in.disp_stats.gt12_pct);
        } else {
            std::snprintf(
                strip2, sizeof(strip2),
                "HW Scanout:   p50 %.2f ms  p99 %.2f ms   |   <2ms %.2f%%   <4ms "
                "%.2f%%   <8ms %.2f%%   <12ms %.2f%%   >12ms %.2f%%",
                in.disp_stats.p50, in.disp_stats.p99, in.disp_stats.lt2_pct,
                in.disp_stats.lt4_pct, in.disp_stats.lt8_pct, in.disp_stats.lt12_pct,
                in.disp_stats.gt12_pct);
        }
        c.DrawText(f_reg, (kW - Canvas::MeasureText(f_reg, strip2)) / 2, kBotY0 + 252, strip2,
                   kTextMuted);
    }

    return EncodeCanvasToPng(c, png_out);
}

inline bool WriteFrametimePngFile(const ChartInput& in, const std::string& path) {
    std::vector<std::uint8_t> bytes;
    if (!RenderFrametimePngBytes(in, bytes) || bytes.empty()) {
        return false;
    }
    std::FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) {
        return false;
    }
    const std::size_t wrote = std::fwrite(bytes.data(), 1, bytes.size(), fp);
    std::fclose(fp);
    return wrote == bytes.size();
}

} // namespace BbFrameTracePng

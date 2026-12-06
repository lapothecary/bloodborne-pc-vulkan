// SPDX-License-Identifier: GPL-2.0-or-later
// Native Bloodborne Open Grimoire UI asset extractor & drawing primitives (bbport_grimoire_art.h).
#include "bbport_grimoire_art.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "../bbport_game_art.h"
#include "imgui_internal.h"

namespace BbGrimoireArt {
namespace {

enum class AlphaMode : uint8_t {
    Opaque,
    LumaAlpha,
    LumaBookLeft,   // Un-premultiplied luminance-alpha + smooth right-edge feather (64 px)
    LumaRimBridge,  // Un-premultiplied luminance-alpha + smooth left/right end feather (28 px)
};

struct PieceSource {
    const char* texture;
    BbGameArt::PixelRect rect;
    AlphaMode mode;
    float boost;
};

constexpr PieceSource kSources[int(Piece::Count)] = {
    // Wall & Open Grimoire Book (MENU_Common_00001)
    {"MENU_Common_00001", {0, 0, 1920, 1080}, AlphaMode::Opaque, 1.0f},
    {"MENU_Common_00001", {0, 1084, 450, 2022}, AlphaMode::LumaBookLeft, 1.0f},
    {"MENU_Common_00001", {300, 1084, 430, 1126}, AlphaMode::LumaRimBridge, 0.94f},
    {"MENU_Common_00001", {300, 1980, 430, 2022}, AlphaMode::LumaRimBridge, 0.94f},
    {"MENU_Common_00001", {1936, 1084, 1992, 1172}, AlphaMode::LumaAlpha, 1.15f},
    {"MENU_Common_00001", {480, 1212, 545, 1228}, AlphaMode::LumaAlpha, 1.15f},
    {"MENU_Common_00001", {480, 1364, 614, 1508}, AlphaMode::LumaAlpha, 1.35f},
    {"MENU_Common_00001", {988, 1532, 1562, 1580}, AlphaMode::Opaque, 1.0f},
    {"MENU_Common_00001", {1156, 1228, 1958, 1326}, AlphaMode::Opaque, 1.0f},
    {"MENU_Common_00001", {482, 1230, 610, 1358}, AlphaMode::Opaque, 1.0f},
    {"MENU_Common_00001", {626, 1230, 760, 1364}, AlphaMode::Opaque, 1.0f},
    {"MENU_Common_00001", {482, 1525, 955, 1615}, AlphaMode::LumaAlpha, 1.15f},
    // Ornaments, Glows & Parchment
    {"MENU_Common_00003", {12, 14, 368, 46}, AlphaMode::LumaAlpha, 1.25f},
    {"MENU_Common_00003", {304, 314, 404, 412}, AlphaMode::LumaAlpha, 1.15f},
    {"MENU_Common_00092", {8, 690, 130, 814}, AlphaMode::LumaAlpha, 1.25f},
    {"MENU_Common_00005", {0, 0, 588, 676}, AlphaMode::Opaque, 1.0f},
    // 1..5 Bath Messengers clusters (MENU_Common_00002)
    {"MENU_Common_00002", {1571, 44, 1633, 110}, AlphaMode::Opaque, 1.0f},
    {"MENU_Common_00002", {1642, 44, 1736, 110}, AlphaMode::Opaque, 1.0f},
    {"MENU_Common_00002", {1746, 44, 1866, 110}, AlphaMode::Opaque, 1.0f},
    {"MENU_Common_00002", {1571, 112, 1714, 179}, AlphaMode::Opaque, 1.0f},
    {"MENU_Common_00002", {1733, 113, 1902, 179}, AlphaMode::Opaque, 1.0f},
    // 12 Grid-Verified Authentic Bloodborne Multiplayer Icons (80x80 cells)
    {"MENU_Icon_00001", {240, 0, 320, 80}, AlphaMode::Opaque, 1.0f},   // [3,0] Beckoning Bell
    {"MENU_Icon_00001", {400, 0, 480, 80}, AlphaMode::Opaque, 1.0f},   // [5,0] Small Resonant Bell
    {"MENU_Icon_00001", {560, 0, 640, 80}, AlphaMode::Opaque, 1.0f},   // [7,0] Sinister Bell
    {"MENU_Icon_00001", {720, 0, 800, 80}, AlphaMode::Opaque, 1.0f},   // [9,0] Silencing Blank
    {"MENU_Icon_00001", {800, 0, 880, 80}, AlphaMode::Opaque, 1.0f},   // [10,0] Notebook
    {"MENU_Icon_00001", {880, 0, 960, 80}, AlphaMode::Opaque, 1.0f},   // [11,0] Hunter's Mark
    {"MENU_Icon_00001", {400, 720, 480, 800}, AlphaMode::Opaque, 1.0f}, // [5,9] Cainhurst Summons
    {"MENU_Icon_00001", {720, 160, 800, 240}, AlphaMode::Opaque, 1.0f}, // [9,2] Lit Lantern
    {"MENU_Icon_00001", {640, 160, 720, 240}, AlphaMode::Opaque, 1.0f}, // [8,2] Unlit Lantern
    {"MENU_Icon_00001", {80, 240, 160, 320}, AlphaMode::Opaque, 1.0f},  // [1,3] Old Hunter Bell
    {"MENU_Icon_00001", {480, 400, 560, 480}, AlphaMode::Opaque, 1.0f}, // [6,5] Top-Hat Messenger
    {"MENU_Common_00100", {0, 240, 80, 320}, AlphaMode::Opaque, 1.0f},  // [0,3] Clockwork Gear
    // Authentic in-game HUD art decoded from player's common.tpf.dcx (pixel-verified bounds)
    {"MENU_Common_00091", {759, 112, 807, 160}, AlphaMode::Opaque, 1.0f},    // HUD Blood Vial tile (48x48)
    {"MENU_Common_00091", {817, 111, 865, 159}, AlphaMode::Opaque, 1.0f},    // HUD Quicksilver Bullet tile (48x48)
    {"MENU_Common_00100", {880, 80, 960, 160}, AlphaMode::Opaque, 1.0f},     // [11,1] Tricorne Hunter Cloak
    {"MENU_Common_00100", {240, 0, 320, 80}, AlphaMode::Opaque, 1.0f},       // [3,0] Hunter Weapon Strike
    {"MENU_Common_00091", {835, 241, 878, 287}, AlphaMode::Opaque, 1.0f},    // Crimson Diamond Blood Skull (Downed)
    {"MENU_Common_00091", {784, 241, 827, 287}, AlphaMode::Opaque, 1.0f},    // Dark Diamond Skull (Give Up)
    {"MENU_Icon_00001", {400, 240, 480, 320}, AlphaMode::Opaque, 1.0f},      // [5,3] Messenger-on-Skull (Fallen)
    {"MENU_Icon_00001", {0, 240, 80, 320}, AlphaMode::Opaque, 1.0f},         // [0,3] Blood Dreg (Bloodstain)
    {"MENU_Common_00091", {608, 60, 632, 84}, AlphaMode::LumaAlpha, 1.50f},  // Clean Metallic Ring (24x24)
    {"MENU_Common_00003", {30, 59, 448, 106}, AlphaMode::LumaAlpha, 1.30f},  // Gothic Filigree Arch (Compass)
    {"MENU_Common_00003", {198, 111, 209, 132}, AlphaMode::Opaque, 1.0f},    // Native HUD Chevron Arrow (11x21)
};

std::array<ImTextureData*, int(Piece::Count)> g_tex{};
bool g_loaded = false;
bool g_ready = false;
float g_master_alpha = 1.0f;

ImU32 ApplyAlpha(ImU32 tint, float alpha) {
    // ImGui::GetColorU32(ImVec4) automatically multiplies by ImGui::GetStyle().Alpha!
    const ImVec4 c = ImGui::ColorConvertU32ToFloat4(tint);
    return ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, c.w * std::clamp(alpha, 0.0f, 1.0f) * g_master_alpha));
}

void ApplyLumaAlpha(BbGameArt::Image& img, AlphaMode mode, float boost) {
    const int w = img.width;
    const int h = img.height;
    for (int y = 0; y < h; ++y) {
        uint8_t* row = img.rgba.data() + static_cast<size_t>(y) * static_cast<size_t>(w) * 4;
        for (int x = 0; x < w; ++x) {
            uint8_t* px = row + static_cast<size_t>(x) * 4;
            const uint8_t m = std::max({px[0], px[1], px[2]});
            // Noise-gate BC1 black floor (<= 3) to 0 for zero-seam blending against stone/book pages.
            float mf = m <= 3 ? 0.0f : (float(m - 3) / 252.0f);
            float edge = 1.0f;
            if (mode == AlphaMode::LumaBookLeft) {
                constexpr int kFade = 64;
                if (x >= w - kFade) {
                    edge = float(w - 1 - x) / float(kFade);
                }
            } else if (mode == AlphaMode::LumaRimBridge) {
                constexpr int kFade = 28;
                if (x < kFade) {
                    edge = float(x) / float(kFade);
                } else if (x >= w - kFade) {
                    edge = float(w - 1 - x) / float(kFade);
                }
            }
            const float a = std::clamp(mf * boost * edge, 0.0f, 1.0f);
            if (a <= 0.001f || m == 0) {
                px[0] = px[1] = px[2] = px[3] = 0;
            } else {
                // Un-premultiply RGB so standard alpha blending closely matches Screen blend on dark bases.
                const float inv = 255.0f / float(m);
                px[0] = static_cast<uint8_t>(std::min(255.0f, float(px[0]) * inv));
                px[1] = static_cast<uint8_t>(std::min(255.0f, float(px[1]) * inv));
                px[2] = static_cast<uint8_t>(std::min(255.0f, float(px[2]) * inv));
                px[3] = static_cast<uint8_t>(std::clamp(a * 255.0f, 0.0f, 255.0f));
            }
        }
    }
}

float FontRatio(float layout_scale) {
    const float main_scale = std::max(ImGui::GetStyle().FontScaleMain, 0.5f);
    return layout_scale / main_scale;
}

} // namespace

GrimoireLayout ComputeLayout(ImVec2 display, float offset_y) {
    GrimoireLayout l{};
    l.display = display;
    l.scale = std::clamp(std::min(display.x / 1920.0f, display.y / 1080.0f), 0.45f, 2.5f);

    const float bw = std::min(display.x - 24.0f * l.scale, 1848.0f * l.scale);
    const float bh = std::min(display.y - 72.0f * l.scale, 968.0f * l.scale);
    const float bx0 = std::floor((display.x - bw) * 0.5f);
    const float by0 = std::floor((display.y - bh) * 0.5f - 8.0f * l.scale + offset_y);

    l.book_p0 = ImVec2(bx0, by0);
    l.book_p1 = ImVec2(bx0 + bw, by0 + bh);

    const float pad_x = std::min(116.0f * l.scale, bw * 0.085f);
    l.inner_x0 = l.book_p0.x + pad_x;
    l.inner_x1 = l.book_p1.x - pad_x;

    const float gutter = 72.0f * l.scale;
    const float page_w = (l.inner_x1 - l.inner_x0 - gutter) * 0.5f;
    l.left_x0 = l.inner_x0;
    l.left_x1 = l.left_x0 + page_w;
    l.right_x0 = l.left_x1 + gutter;
    l.right_x1 = l.inner_x1;

    l.header_y = l.book_p0.y + 36.0f * l.scale;
    l.header_rule_y = l.book_p0.y + 106.0f * l.scale;
    l.content_top = l.header_rule_y + 22.0f * l.scale;
    l.footer_y = l.book_p1.y - 116.0f * l.scale;
    l.hint_y = std::min(display.y - 24.0f * l.scale, l.book_p1.y + 22.0f * l.scale);
    return l;
}

void SetMasterAlpha(float alpha) {
    g_master_alpha = std::clamp(alpha, 0.0f, 1.0f);
}

float MasterAlpha() {
    return g_master_alpha;
}

ImU32 ColRgba(int r, int g, int b, int a) {
    const float mul = std::clamp(ImGui::GetStyle().Alpha * g_master_alpha, 0.0f, 1.0f);
    const int ma = std::clamp(int(std::lround(float(a) * mul)), 0, 255);
    return IM_COL32(r, g, b, ma);
}

void LoadFromCommonTpf(const BbGameArt::TpfFile& common_tpf) {
    if (g_loaded) {
        return;
    }
    g_loaded = true;
    int count = 0;
    for (int i = 0; i < int(Piece::Count); ++i) {
        const PieceSource& src = kSources[i];
        auto img = common_tpf.Piece(src.texture, src.rect);
        if (!img || img->width <= 0 || img->height <= 0) {
            continue;
        }
        if (src.mode != AlphaMode::Opaque) {
            ApplyLumaAlpha(*img, src.mode, src.boost);
        }
        ImTextureData* td = IM_NEW(ImTextureData)();
        td->Create(ImTextureFormat_RGBA32, img->width, img->height);
        std::memcpy(td->GetPixels(), img->rgba.data(), img->rgba.size());
        ImGui::RegisterUserTexture(td);
        g_tex[i] = td;
        ++count;
    }
    g_ready = g_tex[int(Piece::BookHalf)] != nullptr && g_tex[int(Piece::RowSelected)] != nullptr;
    std::printf("[GrimoireUI] Decoded %d/%d authentic Bloodborne UI textures from common.tpf.dcx\n",
                count, int(Piece::Count));
}

bool IsReady() {
    return g_ready;
}

bool Has(Piece piece) {
    const int i = int(piece);
    return i >= 0 && i < int(Piece::Count) && g_tex[i] != nullptr;
}

ImVec2 SizeOf(Piece piece) {
    if (!Has(piece)) {
        return ImVec2(0.0f, 0.0f);
    }
    const ImTextureData* td = g_tex[int(piece)];
    return ImVec2(float(td->Width), float(td->Height));
}

ImU32 ColGold(float alpha) {
    return ImGui::GetColorU32(ImVec4(0.855f, 0.753f, 0.549f, alpha));
}
ImU32 ColBright(float alpha) {
    return ImGui::GetColorU32(ImVec4(0.973f, 0.918f, 0.776f, alpha));
}
ImU32 ColPlain(float alpha) {
    return ImGui::GetColorU32(ImVec4(0.902f, 0.875f, 0.820f, alpha));
}
ImU32 ColDim(float alpha) {
    return ImGui::GetColorU32(ImVec4(0.604f, 0.580f, 0.541f, alpha));
}
ImU32 ColReady(float alpha) {
    return ImGui::GetColorU32(ImVec4(0.714f, 0.784f, 0.659f, alpha));
}
ImU32 ColWarn(float alpha) {
    return ImGui::GetColorU32(ImVec4(0.863f, 0.588f, 0.431f, alpha));
}
ImU32 ColCrimson(float alpha) {
    return ImGui::GetColorU32(ImVec4(0.847f, 0.569f, 0.525f, alpha));
}
ImU32 ColOnlineDot(float alpha) {
    return ImGui::GetColorU32(ImVec4(0.455f, 0.808f, 0.525f, alpha));
}

std::string FitText(const char* text, float max_width) {
    if (!text || text[0] == '\0' || max_width <= 8.0f) {
        return text ? std::string(text) : std::string();
    }
    if (ImGui::CalcTextSize(text).x <= max_width) {
        return std::string(text);
    }
    std::string out(text);
    const char* dots = "...";
    const float dots_w = ImGui::CalcTextSize(dots).x;
    while (!out.empty()) {
        // Step back one full UTF-8 codepoint.
        do {
            out.pop_back();
        } while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80);
        if (ImGui::CalcTextSize(out.c_str()).x + dots_w <= max_width) {
            break;
        }
    }
    return out + dots;
}

bool DrawPiece(ImDrawList* draw, Piece piece, ImVec2 p0, ImVec2 p1, float alpha, ImU32 tint,
               bool flip_x) {
    if (!Has(piece)) {
        return false;
    }
    const ImVec2 uv0(flip_x ? 1.0f : 0.0f, 0.0f);
    const ImVec2 uv1(flip_x ? 0.0f : 1.0f, 1.0f);
    draw->AddImage(g_tex[int(piece)]->GetTexRef(), p0, p1, uv0, uv1, ApplyAlpha(tint, alpha));
    return true;
}

bool DrawNineSlice(ImDrawList* draw, Piece piece, ImVec2 p0, ImVec2 p1, float src_border,
                   float dst_border, float alpha, ImU32 tint) {
    if (!Has(piece)) {
        return false;
    }
    const ImVec2 sz = SizeOf(piece);
    const float w = p1.x - p0.x;
    const float h = p1.y - p0.y;
    if (w <= 1.0f || h <= 1.0f || sz.x <= 1.0f || sz.y <= 1.0f) {
        return false;
    }
    const float sb = std::min({src_border, sz.x * 0.35f, sz.y * 0.35f});
    const float db = std::min({dst_border, w * 0.35f, h * 0.35f});
    const float u0 = 0.0f, u1 = sb / sz.x, u2 = (sz.x - sb) / sz.x, u3 = 1.0f;
    const float v0 = 0.0f, v1 = sb / sz.y, v2 = (sz.y - sb) / sz.y, v3 = 1.0f;
    const float xs[4] = {p0.x, p0.x + db, p1.x - db, p1.x};
    const float ys[4] = {p0.y, p0.y + db, p1.y - db, p1.y};
    const float us[4] = {u0, u1, u2, u3};
    const float vs[4] = {v0, v1, v2, v3};
    const ImTextureRef tex = g_tex[int(piece)]->GetTexRef();
    const ImU32 col = ApplyAlpha(tint, alpha);
    for (int ry = 0; ry < 3; ++ry) {
        if (ys[ry + 1] <= ys[ry]) continue;
        for (int rx = 0; rx < 3; ++rx) {
            if (xs[rx + 1] <= xs[rx]) continue;
            draw->AddImage(tex, ImVec2(xs[rx], ys[ry]), ImVec2(xs[rx + 1], ys[ry + 1]),
                           ImVec2(us[rx], vs[ry]), ImVec2(us[rx + 1], vs[ry + 1]), col);
        }
    }
    return true;
}

void DrawOpenGrimoireCanvas(ImDrawList* draw, const GrimoireLayout& l, bool over_game) {
    const ImVec2 disp = l.display;
    // 1. Stone brick wall edge-to-edge (semi-translucent when opened over live gameplay so Yharnam stays visible).
    if (Has(Piece::Wall)) {
        const ImVec2 ws = SizeOf(Piece::Wall);
        const float scale = std::max(disp.x / ws.x, disp.y / ws.y);
        const float rw = ws.x * scale, rh = ws.y * scale;
        const ImVec2 wp0((disp.x - rw) * 0.5f, (disp.y - rh) * 0.5f);
        DrawPiece(draw, Piece::Wall, wp0, ImVec2(wp0.x + rw, wp0.y + rh), over_game ? 0.84f : 1.0f);
    } else {
        draw->AddRectFilled(ImVec2(0, 0), disp, ColRgba(9, 10, 13, over_game ? 218 : 255));
    }

    // Subtle atmospheric outer vignette around the stone margin.
    draw->AddRectFilled(ImVec2(0, 0), disp, ColRgba(2, 3, 5, 58));

    const ImVec2 bp0 = l.book_p0;
    const ImVec2 bp1 = l.book_p1;
    const float bw = bp1.x - bp0.x;
    const float bh = bp1.y - bp0.y;

    // 2. Layered soft drop shadow underneath the floating Open Grimoire Book.
    for (int pass = 3; pass >= 0; --pass) {
        const float pad = l.S(4.0f + pass * 7.0f);
        const int a = 42 - pass * 8;
        draw->AddRectFilled(ImVec2(bp0.x - pad * 0.4f, bp0.y - pad * 0.3f),
                            ImVec2(bp1.x + pad * 0.4f, bp1.y + pad * 0.8f),
                            ColRgba(0, 0, 0, a), l.S(18.0f));
    }

    // 3. Dark weathered grimoire spread body (lets faint stone brick texture breathe through).
    const ImVec2 inner_p0(bp0.x + l.S(44.0f), bp0.y + l.S(10.0f));
    const ImVec2 inner_p1(bp1.x - l.S(44.0f), bp1.y - l.S(10.0f));
    draw->AddRectFilled(inner_p0, inner_p1, ColRgba(6, 8, 11, 178), l.S(12.0f));

    // Subtle worn charcoal parchment grain inside the book pages.
    DrawPiece(draw, Piece::ParchDark, ImVec2(bp0.x + l.S(58.0f), bp0.y + l.S(16.0f)),
              ImVec2(bp1.x - l.S(58.0f), bp1.y - l.S(16.0f)), 0.16f);

    // Subtle open-book center spine crease shadow down the middle.
    const float mid_x = (bp0.x + bp1.x) * 0.5f;
    const float crease_w = l.S(46.0f);
    draw->AddRectFilledMultiColor(ImVec2(mid_x - crease_w, bp0.y + l.S(16.0f)),
                                  ImVec2(mid_x, bp1.y - l.S(16.0f)),
                                  ColRgba(0, 0, 0, 0), ColRgba(0, 0, 0, 44),
                                  ColRgba(0, 0, 0, 44), ColRgba(0, 0, 0, 0));
    draw->AddRectFilledMultiColor(ImVec2(mid_x, bp0.y + l.S(16.0f)),
                                  ImVec2(mid_x + crease_w, bp1.y - l.S(16.0f)),
                                  ColRgba(0, 0, 0, 44), ColRgba(0, 0, 0, 0),
                                  ColRgba(0, 0, 0, 0), ColRgba(0, 0, 0, 44));

    // 4. Zero-seam Left & Mirrored Right Grimoire Covers/Pages (450 x 938 exact Loading Screen asset).
    const float half_w = std::min(l.S(450.0f), bw * 0.38f);
    DrawPiece(draw, Piece::BookHalf, bp0, ImVec2(bp0.x + half_w, bp1.y), 1.0f, IM_COL32_WHITE, false);
    DrawPiece(draw, Piece::BookHalf, ImVec2(bp1.x - half_w, bp0.y), bp1, 1.0f, IM_COL32_WHITE, true);

    // 5. Continuous Top & Bottom weathered leather cover rims bridging the center gap seamlessly.
    const float bridge_inset = half_w * 0.84f;
    const float rim_h = l.S(42.0f);
    if (bp1.x - bridge_inset > bp0.x + bridge_inset + l.S(20.0f)) {
        DrawPiece(draw, Piece::BookTopMid,
                  ImVec2(bp0.x + bridge_inset, bp0.y),
                  ImVec2(bp1.x - bridge_inset, bp0.y + rim_h), 0.94f);
        DrawPiece(draw, Piece::BookBotMid,
                  ImVec2(bp0.x + bridge_inset, bp1.y - rim_h),
                  ImVec2(bp1.x - bridge_inset, bp1.y), 0.94f);
    }
}

void DrawTitleUnderline(ImDrawList* draw, float x0, float x1, float y, float scale, float alpha) {
    const float curl_w = 65.0f * scale;
    const float curl_h = 16.0f * scale;
    if (Has(Piece::TitleRuleCurl)) {
        DrawPiece(draw, Piece::TitleRuleCurl, ImVec2(x0, y), ImVec2(x0 + curl_w, y + curl_h), alpha);
    }
    const float ly = std::floor(y + 2.0f * scale) + 0.5f;
    const float line_start = Has(Piece::TitleRuleCurl) ? (x0 + 54.0f * scale) : x0;
    const float line_end = x1 - 12.0f * scale;
    if (line_end > line_start) {
        draw->AddLine(ImVec2(line_start, ly), ImVec2(line_end, ly),
                      ColRgba(158, 152, 142, int(185.0f * alpha)), std::max(1.0f, scale));
    }
    // Right diamond finial matching Bloodborne's Loading Screen rule.
    const float dx = x1 - 8.0f * scale;
    const float rx = 4.0f * scale;
    const float ry = 3.0f * scale;
    draw->AddQuadFilled(ImVec2(dx - rx, ly), ImVec2(dx, ly - ry), ImVec2(dx + rx, ly), ImVec2(dx, ly + ry),
                        ColRgba(196, 188, 174, int(215.0f * alpha)));
}

void DrawRuledJournalBox(ImDrawList* draw, ImVec2 p0, ImVec2 p1, float line_step) {
    draw->AddRectFilled(p0, p1, ColRgba(12, 13, 15, 122));
    draw->AddRect(p0, p1, ColRgba(94, 90, 82, 138), 0.0f, 0, 1.0f);
    if (line_step >= 12.0f) {
        for (float ly = p0.y + line_step; ly < p1.y - 6.0f; ly += line_step) {
            const float y = std::floor(ly) + 0.5f;
            draw->AddLine(ImVec2(p0.x + 12.0f, y), ImVec2(p1.x - 12.0f, y), ColRgba(142, 136, 126, 36), 1.0f);
        }
    }
}

void DrawDivider(ImDrawList* draw, float x0, float x1, float y, float height, float alpha) {
    const float avail_w = x1 - x0;
    if (avail_w <= 2.0f) return;
    if (Has(Piece::DividerOrn)) {
        // Preserve DividerOrn's exact native 356x32 (11.125:1) aspect ratio so the gothic scroll
        // never stretches horizontally across wide columns.
        constexpr float kNativeAspect = 356.0f / 32.0f;
        const float orn_w = std::min(avail_w, height * kNativeAspect);
        const float orn_h = orn_w / kNativeAspect;
        const float mid_x = (x0 + x1) * 0.5f;
        const float mid_y = y + height * 0.5f;
        DrawPiece(draw, Piece::DividerOrn, ImVec2(mid_x - orn_w * 0.5f, mid_y - orn_h * 0.5f),
                  ImVec2(mid_x + orn_w * 0.5f, mid_y + orn_h * 0.5f), alpha);
    } else {
        const float mid_y = y + height * 0.5f;
        draw->AddLine(ImVec2(x0, mid_y), ImVec2(x1, mid_y), ColGold(0.35f * alpha), 1.0f);
    }
}

void DrawMessengers(ImDrawList* draw, int count, float right_x, float top_y, float height, float alpha) {
    if (count <= 0) {
        return;
    }
    const int clamped = std::clamp(count, 1, 5);
    const Piece p = static_cast<Piece>(int(Piece::Messengers1) + (clamped - 1));
    if (!Has(p)) {
        return;
    }
    const ImVec2 sz = SizeOf(p);
    const float draw_w = height * (sz.x / std::max(sz.y, 1.0f));
    DrawPiece(draw, p, ImVec2(right_x - draw_w, top_y), ImVec2(right_x, top_y + height), alpha);
}

void DrawButtonVisual(ImDrawList* draw, ImVec2 p0, ImVec2 p1, const char* label, Piece icon,
                      bool primary, bool focused, bool enabled, float scale, ImFont* font,
                      float font_px, bool crimson_accent) {
    const float w = p1.x - p0.x;
    const float h = p1.y - p0.y;
    const bool lit = enabled && (focused || primary);
    const float alpha = enabled ? (lit ? 1.0f : 0.88f) : 0.48f;

    if (lit && Has(Piece::RowSelected)) {
        DrawNineSlice(draw, Piece::RowSelected, p0, p1, 18.0f, 13.0f * scale, alpha);
    } else if (Has(Piece::RowNormal)) {
        DrawNineSlice(draw, Piece::RowNormal, p0, p1, 14.0f, 10.0f * scale, alpha);
    } else {
        draw->AddRectFilled(p0, p1, lit ? ColGold(0.18f) : ColRgba(20, 19, 18, 210), 2.0f * scale);
        draw->AddRect(p0, p1, lit ? ColGold(0.92f) : ColGold(enabled ? 0.38f : 0.16f), 2.0f * scale, 0,
                      1.2f * scale);
    }

    // Subtle extra highlight when hovered/focused on top of primary so keyboard & hover focus always pops.
    if (focused && enabled) {
        draw->AddRect(ImVec2(p0.x + 1.0f, p0.y + 1.0f), ImVec2(p1.x - 1.0f, p1.y - 1.0f),
                      crimson_accent ? ColCrimson(0.85f) : ColGold(0.85f), 0.0f, 0, std::max(1.2f, 1.4f * scale));
    }

    // Authentic Title Screen golden selection flare along the bottom edge of primary/focused buttons.
    if (enabled && (primary || focused) && Has(Piece::GoldFlare)) {
        const float flare_pad = (primary ? 24.0f : 12.0f) * scale;
        const float flare_h = (primary ? 26.0f : 18.0f) * scale;
        DrawPiece(draw, Piece::GoldFlare,
                  ImVec2(p0.x - flare_pad, p1.y - flare_h * 0.52f),
                  ImVec2(p1.x + flare_pad, p1.y + flare_h * 0.48f),
                  primary ? (focused ? 1.0f : 0.82f) : 0.65f,
                  crimson_accent ? IM_COL32(255, 110, 110, 255) : IM_COL32_WHITE);
    }

    const bool has_icon = icon != Piece::Count && Has(icon);
    float text_x0 = p0.x + 10.0f * scale;
    const float text_x1 = p1.x - 10.0f * scale;
    if (has_icon) {
        const float ic_sz = std::min(h - 14.0f * scale, 34.0f * scale);
        const ImVec2 ip0(p0.x + 12.0f * scale, p0.y + (h - ic_sz) * 0.5f);
        DrawPiece(draw, icon, ip0, ImVec2(ip0.x + ic_sz, ip0.y + ic_sz), enabled ? 0.96f : 0.45f);
        text_x0 = ip0.x + ic_sz + 8.0f * scale;
    }

    if (label && label[0] != '\0') {
        const float fr = FontRatio(scale);
        ImGui::PushFont(font, font_px * fr);
        const std::string fitted = FitText(label, std::max(16.0f, text_x1 - text_x0));
        const ImVec2 ts = ImGui::CalcTextSize(fitted.c_str());
        const float tx = text_x0 + std::max(0.0f, (text_x1 - text_x0 - ts.x) * 0.5f);
        const float ty = p0.y + (h - ts.y) * 0.5f;
        const ImU32 tcol = !enabled    ? ColDim(0.65f)
                           : lit       ? ColBright(1.0f)
                           : crimson_accent ? ColCrimson(0.95f)
                                            : ColPlain(0.95f);
        draw->AddText(ImVec2(tx, ty), tcol, fitted.c_str());
        ImGui::PopFont();
    }
}

void DrawHunterSlotVisual(ImDrawList* draw, ImVec2 p0, ImVec2 p1, const HunterSlotDesc& desc,
                          float scale, ImFont* font) {
    const float w = p1.x - p0.x;
    const float h = p1.y - p0.y;
    const float fr = FontRatio(scale);

    if (desc.occupied) {
        const bool highlight = desc.is_leader || desc.is_selected;
        const float base_a = desc.is_offline ? 0.58f : 0.96f;
        if (highlight) {
            DrawNineSlice(draw, Piece::RowSelected, p0, p1, 18.0f, 15.0f * scale, base_a);
        } else {
            DrawNineSlice(draw, Piece::RowNormal, p0, p1, 14.0f, 12.0f * scale, base_a);
        }

        // Crisp square Bloodborne icon socket aligned across all 5 slots.
        const float s_sz = h - 16.0f * scale;
        const ImVec2 sp0(p0.x + 12.0f * scale, p0.y + 8.0f * scale);
        const ImVec2 sp1(sp0.x + s_sz, sp0.y + s_sz);
        DrawPiece(draw, desc.is_ready ? Piece::SlotSel : Piece::SlotBg, sp0, sp1,
                  desc.is_offline ? 0.55f : 1.0f);
        if (desc.role_icon != Piece::Count && Has(desc.role_icon)) {
            const float pad = 6.0f * scale;
            DrawPiece(draw, desc.role_icon, ImVec2(sp0.x + pad, sp0.y + pad),
                      ImVec2(sp1.x - pad, sp1.y - pad), desc.is_offline ? 0.45f : 0.98f);
        }

        const float right_reserve = desc.has_remove_slot ? 174.0f * scale : 68.0f * scale;
        const float tx = sp1.x + 16.0f * scale;
        const float max_tw = std::max(40.0f, (p1.x - right_reserve) - tx);

        ImGui::PushFont(font, 22.0f * fr);
        const std::string nm = FitText(desc.name, max_tw);
        draw->AddText(ImVec2(tx, p0.y + 14.0f * scale),
                      desc.is_offline ? ColDim(0.8f) : (highlight ? ColBright() : ColPlain()),
                      nm.c_str());
        ImGui::PopFont();

        ImGui::PushFont(font, 15.5f * fr);
        const std::string sub = FitText(desc.subtitle, max_tw);
        const ImU32 sub_col = desc.is_offline ? ColDim(0.75f)
                              : desc.is_leader ? ColGold(0.95f)
                              : desc.is_ready  ? ColReady(0.92f)
                                               : ColPlain(0.76f);
        draw->AddText(ImVec2(tx, p0.y + 48.0f * scale), sub_col, sub.c_str());
        ImGui::PopFont();

        // Authentic Bloodborne Lit / Unlit Lantern indicator on the right.
        const Piece lamp = desc.is_ready ? Piece::IconLampLit : Piece::IconLampUnlit;
        const float lamp_sz = desc.has_remove_slot ? 36.0f * scale : 42.0f * scale;
        const float lamp_x = desc.has_remove_slot ? (p1.x - 166.0f * scale) : (p1.x - 58.0f * scale);
        const float lamp_y = p0.y + (h - lamp_sz) * 0.5f;
        DrawPiece(draw, lamp, ImVec2(lamp_x, lamp_y), ImVec2(lamp_x + lamp_sz, lamp_y + lamp_sz),
                  desc.is_offline ? 0.45f : 0.96f);
    } else {
        // Subtle dark Grimoire empty slot with native Victorian scrolled corners & Hunter's Mark.
        draw->AddRectFilled(p0, p1, desc.is_selected ? ColRgba(20, 20, 22, 156) : ColRgba(10, 11, 13, 128));
        draw->AddRect(p0, p1, desc.is_selected ? ColGold(0.65f) : ColRgba(92, 88, 80, 95), 0.0f, 0, 1.0f);
        DrawNineSlice(draw, Piece::GothicCard, p0, p1, 28.0f, 22.0f * scale,
                      desc.is_selected ? 0.52f : 0.28f);

        const float s_sz = h - 18.0f * scale;
        const ImVec2 sp0(p0.x + 12.0f * scale, p0.y + 9.0f * scale);
        const ImVec2 sp1(sp0.x + s_sz, sp0.y + s_sz);
        DrawPiece(draw, Piece::SlotBg, sp0, sp1, desc.is_selected ? 0.78f : 0.55f);
        const float pad = 7.0f * scale;
        DrawPiece(draw, Piece::IconHuntersMark, ImVec2(sp0.x + pad, sp0.y + pad),
                  ImVec2(sp1.x - pad, sp1.y - pad), desc.is_selected ? 0.68f : 0.44f);

        const float tx = sp1.x + 16.0f * scale;
        const float max_tw = std::max(40.0f, p1.x - tx - 16.0f * scale);
        ImGui::PushFont(font, 18.5f * fr);
        draw->AddText(ImVec2(tx, p0.y + 16.0f * scale),
                      desc.is_selected ? ColPlain(0.92f) : ColDim(0.92f),
                      FitText(desc.empty_title, max_tw).c_str());
        ImGui::PopFont();

        ImGui::PushFont(font, 14.5f * fr);
        draw->AddText(ImVec2(tx, p0.y + 46.0f * scale), ColDim(0.75f),
                      FitText(desc.empty_hint, max_tw).c_str());
        ImGui::PopFont();
    }
}

} // namespace BbGrimoireArt

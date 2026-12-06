// SPDX-License-Identifier: GPL-2.0-or-later
// Native Bloodborne Open Grimoire UI asset extractor & drawing primitives for the Seamless Co-op
// Multiplayer menu. Every texture is decoded locally at runtime from dvdroot_ps4/menu/common.tpf.dcx
// (via the already-inflated BbGameArt::TpfFile) — zero copyrighted assets are bundled in the repo.
#pragma once

#include <cstdint>
#include <string>

#include "imgui.h"

namespace BbGameArt {
class TpfFile;
}

namespace BbGrimoireArt {

enum class Piece : int {
    Wall = 0,
    BookHalf,
    BookTopMid,
    BookBotMid,
    HunterMarkWhite,
    TitleRuleCurl,
    GothicCard,
    RowNormal,
    RowSelected,
    SlotBg,
    SlotSel,
    GoldFlare,
    DividerOrn,
    AmberGlow,
    CrimsonGlow,
    ParchDark,
    Messengers1,
    Messengers2,
    Messengers3,
    Messengers4,
    Messengers5,
    IconBeckoning,
    IconResonant,
    IconSinister,
    IconSilencing,
    IconNotebook,
    IconHuntersMark,
    IconSummons,
    IconLampLit,
    IconLampUnlit,
    IconOldBell,
    IconTopHat,
    IconGear,
    // Authentic in-game HUD art decoded directly from common.tpf.dcx (zero custom SVGs)
    HudVial,
    HudBullet,
    HudHunterCloak,
    HudWeaponStrike,
    HudBloodSkull,
    HudPoisonSkull,
    HudMsgSkull,
    HudBloodDreg,
    HudRingMetal,
    HudCompassArch,
    HudChevron,
    Count
};

/// Responsive geometry for the Open Grimoire Book spread at any viewport resolution/aspect ratio.
struct GrimoireLayout {
    ImVec2 display{};
    float scale = 1.0f;
    ImVec2 book_p0{};
    ImVec2 book_p1{};
    float inner_x0 = 0.0f;
    float inner_x1 = 0.0f;
    float left_x0 = 0.0f;
    float left_x1 = 0.0f;
    float right_x0 = 0.0f;
    float right_x1 = 0.0f;
    float header_y = 0.0f;
    float header_rule_y = 0.0f;
    float content_top = 0.0f;
    float footer_y = 0.0f;
    float hint_y = 0.0f;

    float S(float px) const { return px * scale; }
};

/// Computes responsive Open Grimoire layout matching Bloodborne's Loading Screen proportions.
/// `offset_y` shifts the floating Open Grimoire Book vertically (in display pixels) for smooth
/// Bloodborne-style slide-in/slide-out transitions while the full-screen backdrop stays anchored.
GrimoireLayout ComputeLayout(ImVec2 display, float offset_y = 0.0f);

/// Sets master opacity multiplier [0..1] applied uniformly to all Grimoire textures, lines & colors.
void SetMasterAlpha(float alpha);
float MasterAlpha();

/// Alpha-aware RGBA color helper that automatically respects SetMasterAlpha().
ImU32 ColRgba(int r, int g, int b, int a);

/// Decodes and registers all native Grimoire textures once from an already-inflated common.tpf.dcx.
void LoadFromCommonTpf(const BbGameArt::TpfFile& common_tpf);

/// True once LoadFromCommonTpf() decoded the core Open Grimoire assets.
bool IsReady();

/// True if a specific decoded piece is available.
bool Has(Piece piece);

/// Returns source texture dimensions (or {0, 0} when unavailable).
ImVec2 SizeOf(Piece piece);

/// Palette helpers matching Bloodborne's warm antique gold, bone-white parchment, and blood crimson.
ImU32 ColGold(float alpha = 1.0f);
ImU32 ColBright(float alpha = 1.0f);
ImU32 ColPlain(float alpha = 1.0f);
ImU32 ColDim(float alpha = 1.0f);
ImU32 ColReady(float alpha = 1.0f);
ImU32 ColWarn(float alpha = 1.0f);
ImU32 ColCrimson(float alpha = 1.0f);
ImU32 ColOnlineDot(float alpha = 1.0f);

/// Fits UTF-8 text into `max_width` with an ellipsis ("...") if needed (using current ImGui font).
std::string FitText(const char* text, float max_width);

/// Draws `piece` stretched into [p0, p1], optionally horizontally mirrored.
bool DrawPiece(ImDrawList* draw, Piece piece, ImVec2 p0, ImVec2 p1, float alpha = 1.0f,
               ImU32 tint = IM_COL32_WHITE, bool flip_x = false);

/// Draws `piece` as a crisp 9-slice into [p0, p1] keeping corners unstretched.
bool DrawNineSlice(ImDrawList* draw, Piece piece, ImVec2 p0, ImVec2 p1, float src_border,
                   float dst_border, float alpha = 1.0f, ImU32 tint = IM_COL32_WHITE);

/// Renders Bloodborne's full Loading-Screen Open Grimoire Book canvas (stone brick wall, feathered
/// drop shadow, dark weathered spread with spine crease, zero-seam mirrored left/right covers,
/// continuous top/bottom leather rims, and top-right glowing white Hunter's Mark).
void DrawOpenGrimoireCanvas(ImDrawList* draw, const GrimoireLayout& layout, bool over_game);

/// Draws Bloodborne's exact Loading Screen curled silver title underline + right diamond finial.
void DrawTitleUnderline(ImDrawList* draw, float x0, float x1, float y, float scale,
                        float alpha = 0.92f);

/// Draws a subtle dark Loading-Screen ruled journal box with faint horizontal ink lines.
void DrawRuledJournalBox(ImDrawList* draw, ImVec2 p0, ImVec2 p1, float line_step);

/// Draws Bloodborne's silver filigree section divider centered in [x0, x1].
void DrawDivider(ImDrawList* draw, float x0, float x1, float y, float height, float alpha = 0.78f);

/// Draws Bloodborne's authentic 1..5 Bath Messengers cluster right-aligned at (right_x, top_y).
void DrawMessengers(ImDrawList* draw, int count, float right_x, float top_y, float height,
                    float alpha = 0.95f);

/// Draws an authentic native Bloodborne button (RowNormal / Gold-Halo RowSelected + GoldFlare +
/// optional icon + crisp centered text). Does not handle input — pair with Press()/InvisibleButton.
void DrawButtonVisual(ImDrawList* draw, ImVec2 p0, ImVec2 p1, const char* label, Piece icon,
                      bool primary, bool focused, bool enabled, float scale, ImFont* font,
                      float font_px, bool crimson_accent = false);

/// Visual descriptor for one of the 5 horizontal Hunter Party slots on the Grimoire Left Page.
struct HunterSlotDesc {
    bool occupied = false;
    bool is_leader = false;
    bool is_ready = false;
    bool is_selected = false;
    bool is_offline = false;
    int empty_index = 0; // 1..5
    Piece role_icon = Piece::IconHuntersMark;
    const char* name = "";
    const char* subtitle = "";
    const char* empty_title = "";
    const char* empty_hint = "";
    bool has_remove_slot = false; // leaves room on right for inline Remove button
};

/// Draws one horizontal native Bloodborne Hunter Slot (Leader / Ready / Choosing / Empty).
void DrawHunterSlotVisual(ImDrawList* draw, ImVec2 p0, ImVec2 p1, const HunterSlotDesc& desc,
                          float scale, ImFont* font);

} // namespace BbGrimoireArt

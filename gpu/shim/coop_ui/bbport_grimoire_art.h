// SPDX-License-Identifier: GPL-2.0-or-later
// Native Bloodborne Open Grimoire UI asset extractor & drawing primitives for the Seamless Co-op
// Multiplayer menu. Every texture is decoded locally at runtime from dvdroot_ps4/menu/common.tpf.dcx
// (via the already-inflated BbGameArt::TpfFile) — zero copyrighted assets are bundled in the repo.
#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "../bbport_game_art.h"
#include "imgui.h"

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
    // God Menu Native (Grimoire) extended assets from common.tpf.dcx
    RowSelectedFeathered, // ROW_SELECTED with luminance-feathered 5px outer halo (flush alignment)
    SliderBar,            // Engraved metallic slider bar (MENU_Common_00001)
    CrownBar,             // Ornate crown filigree 403x47 (MENU_Common_00003, strictly 1:1 aspect)
    IconChalice,          // [8,0] Chalice (MENU_Common_00100)
    IconChest,            // [7,2] Storage Chest (MENU_Common_00100)
    IconGemEmblem,        // [6,0] Blood Gem emblem (MENU_Common_00100)
    IconHunterSilhouette, // [10,2] Hunter silhouette (MENU_Common_00100)
    IconCheatsOrb,        // [9,4] Cursed crimson orb (MENU_Icon_00001)
    GemRadial,            // [0,3] 3D Radial Blood Gem (MENU_Icon_00003)
    GemTriangle,          // [1,3] 3D Triangle Blood Gem (MENU_Icon_00003)
    GemWaning,            // [2,3] 3D Waning Blood Gem (MENU_Icon_00003)
    GemCircular,          // [3,3] 3D Circular Blood Gem (MENU_Icon_00003)
    GemDroplet,           // [5,3] 3D Droplet Blood Gem (MENU_Icon_00003)
    StatBl,               // [0,0] Blood Level red Hunter's Mark (MENU_Icon_06001)
    StatEchoes,           // [1,0] Blood Echoes crescent moon (MENU_Icon_06001)
    StatVit,              // [2,0] Vitality red heart (MENU_Icon_06001)
    StatEnd,              // [3,0] Endurance green droplet (MENU_Icon_06001)
    StatStr,              // [4,0] Strength flexed arm (MENU_Icon_06001)
    StatSkl,              // [5,0] Skill open hand (MENU_Icon_06001)
    StatBlt,              // [6,0] Bloodtinge red starburst (MENU_Icon_06001)
    StatArc,              // [7,0] Arcane 5-point star (MENU_Icon_06001)
    StatHp,               // [8,0] Max HP red gem (MENU_Icon_06001)
    StatStam,             // [9,0] Max Stamina green gem (MENU_Icon_06001)
    StatInsight,          // [11,1] Insight blue eye (MENU_Icon_06001)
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

/// Background-safe decoded RGBA payload for Open Grimoire UI pieces + 7 item icon atlases.
struct DecodedBundle {
    std::array<std::optional<BbGameArt::Image>, int(Piece::Count)> pieces;
    std::array<std::optional<BbGameArt::Image>, 7> item_sheets;
    int piece_count = 0;
    int sheet_count = 0;
};

/// Registers the raw file reader for `menu/common.tpf.dcx` so the 7 large item-icon atlases
/// (`MENU_Icon_*`) can be decoded lazily in the background only when the Item Spawner tab opens.
void SetCommonTpfReader(std::function<std::vector<std::uint8_t>()> reader);

/// Pure CPU decode of native Grimoire UI pieces (safe on worker thread). By default skips the 7
/// heavy 2048x2048 item-icon atlases (~112 MiB RGBA) so Stage 1 completes in ~35-50 ms; those
/// atlases decode asynchronously on demand on the first GetItemIconUv() call.
DecodedBundle DecodeFromCommonTpf(const BbGameArt::TpfFile& common_tpf,
                                  bool include_item_sheets = false);

/// Fast Present-thread commit of a pre-decoded bundle into ImGui textures (under imgui_mutex).
/// Uploads only the small core frame pieces immediately and queues remaining textures for
/// per-frame trickle upload via TrickleUpload() so first menu open never hitches.
void CommitDecoded(DecodedBundle&& bundle);

/// True while decoded Grimoire UI pieces are still queued for trickle GPU registration.
bool HasPendingUploads();

/// Registers up to `max_pieces` (capped at `max_bytes` total RGBA, always at least 1 piece)
/// queued Grimoire UI pieces into ImGui (call under imgui_mutex before NewFrame).
int TrickleUpload(int max_pieces = 6, std::size_t max_bytes = 3u * 1024u * 1024u);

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

/// Draws strictly 1:1 aspect-ratio DividerOrn or CrownBar centered in [x0, x1] at vertical center `cy`,
/// extending crisp 1px silver wing lines + diamond finials symmetrically to x0 and x1.
void DrawOrnateDivider(ImDrawList* draw, float x0, float x1, float cy, float scale,
                       bool crown = false, float alpha = 0.88f);

/// Draws RowSelectedFeathered expanded +5*scale outward so its bright gold rim sits pixel-flush
/// with RowNormal siblings at [p0, p1], with zero dark halo cutout.
void DrawRowSelectedAligned(ImDrawList* draw, ImVec2 p0, ImVec2 p1, float scale,
                            bool flare = false, bool crimson_flare = false, float alpha = 1.0f);

/// Draws a clean borderless-halo translucent inset pill safe to place inside a focused row.
void DrawInsetPill(ImDrawList* draw, ImVec2 p0, ImVec2 p1, const char* label, bool highlighted,
                   ImFont* font, float font_px, float scale, ImU32 text_col = 0,
                   bool dropdown = false);

/// Draws Bloodborne's engraved metallic SliderBar with warm gold diamond thumb.
void DrawMetallicSlider(ImDrawList* draw, ImVec2 p0, float width, float frac, float scale);

/// Resolves any GameParam item `icon_id` (Weapons, Armor, Goods, Chalices, Runes) onto one of the
/// 7 decoded MENU_Icon_* atlases (zero bleed 0.5px UV inset). Returns false if atlas not loaded.
bool GetItemIconUv(std::uint16_t icon_id, bool is_rune, ImTextureRef& tex_out, ImVec2& uv0_out,
                   ImVec2& uv1_out);

/// Draws any official Bloodborne item icon directly into [p0, p1].
bool DrawItemIcon(ImDrawList* draw, std::uint16_t icon_id, bool is_rune, ImVec2 p0, ImVec2 p1,
                  float alpha = 1.0f);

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

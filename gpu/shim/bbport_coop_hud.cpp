// SPDX-License-Identifier: GPL-2.0-or-later
// Yharnam Together Seamless Co-op in-game ImGui HUD & screens (bbport_coop_hud.h).
#include "bbport_coop_hud.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cfloat>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "../bbcoop_api.h"
#include "../bbcoop/vendor/bbcoop/lobby_rows.h"
#include "../bbgpu.h"
#include "bbport_coop_art.h"
#include "bbport_game_art.h"
#include "bbport_game_menu.h"
#include "bbport_guest_hooks.h"
#include "bbport_key_guide.h"
#include "bbport_map_3d.h"
#include "bbport_map_charts.h"
#include "bbport_menu_focus.h"
#include "bbport_overlay.h"
#include "bbport_overlay_input.h"
#include "bbport_party_icons.h"
#include "bbport_party_layout.h"
#include "bbport_settings.h"
#include "bbport_toggles.h"
#include "bbport_ui_sfx.h"
#include "common/thread.h"
#include "coop_ui/bbport_grimoire_art.h"
#include "coop_ui/bbport_grimoire_lobby.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_impl_vulkan.h"

extern "C" int runtime_file_host_path(const char* guest, char* out, std::size_t size);
#include "vulkan/instance.h"

#ifdef _WIN32
#define BB_COOP_ART_SECTION ".section .rdata,\"dr\"\n"
#define BB_COOP_ART_HIDDEN(name) ""
#define BB_COOP_ART_END ".text\n"
#else
#define BB_COOP_ART_SECTION ".section .rodata\n"
#define BB_COOP_ART_HIDDEN(name) ".hidden " #name "\n"
#define BB_COOP_ART_END ".previous\n"
#endif

__asm__(
    BB_COOP_ART_SECTION
    ".balign 8\n"
    BB_COOP_ART_HIDDEN(bb_party_icons)
    ".global bb_party_icons\n"
    "bb_party_icons:\n"
    ".incbin \"" BB_PARTY_ICONS_PATH "\"\n"
    BB_COOP_ART_HIDDEN(bb_party_icons_end)
    ".global bb_party_icons_end\n"
    "bb_party_icons_end:\n"
    ".balign 8\n"
    BB_COOP_ART_HIDDEN(bb_coop_art)
    ".global bb_coop_art\n"
    "bb_coop_art:\n"
    ".incbin \"" BB_COOP_ART_PATH "\"\n"
    BB_COOP_ART_HIDDEN(bb_coop_art_end)
    ".global bb_coop_art_end\n"
    "bb_coop_art_end:\n"
    BB_COOP_ART_END);
extern "C" const unsigned char bb_party_icons[];
extern "C" const unsigned char bb_party_icons_end[];
extern "C" const unsigned char bb_coop_art[];
extern "C" const unsigned char bb_coop_art_end[];
extern "C" int runtime_pad_prompt_device(void);

namespace BbCoopHud {

namespace {

bool initialized = false;
float base_scale = 1.0f;
ImFont* sans_font = nullptr;
ImFont* serif_font = nullptr;
const unsigned char* fallback_ttf_data = nullptr;
int fallback_ttf_bytes = 0;
std::atomic<bool> loading_cover{false};
std::atomic<bool> modal_open{false};

namespace CoopArt {
using BbCoopArt::Piece;
using BbCoopArt::Share;

ImTextureData* texture = nullptr;
std::vector<BbCoopArt::Rect> rects;
bool tried = false;

std::optional<BbCoopArt::Atlas> Decode() {
    auto atlas = BbCoopArt::Decode(bb_coop_art, size_t(bb_coop_art_end - bb_coop_art));
    if (atlas) {
        // Kaniel 2026-10-18: in the souls counter's grey, not gold.
        BbCoopArt::Greyed(*atlas, BbCoopArt::SoulsGrey);
    }
    return atlas;
}

void Commit(std::optional<BbCoopArt::Atlas>&& atlas) {
    if (tried) {
        return;
    }
    tried = true;
    if (!atlas) {
        std::printf("Overlay: the co-op art did not decode; the game's menu art is used\n");
        return;
    }
    texture = IM_NEW(ImTextureData)();
    texture->Create(ImTextureFormat_RGBA32, atlas->width, atlas->height);
    std::memcpy(texture->GetPixels(), atlas->rgba.data(), atlas->rgba.size());
    ImGui::RegisterUserTexture(texture);
    rects = std::move(atlas->rects);
}

void Load() {
    if (tried) {
        return;
    }
    Commit(Decode());
}

bool Has() {
    return texture != nullptr;
}

ImVec2 SizeOf(Piece piece) {
    const auto& r = rects[size_t(piece)];
    return ImVec2(float(r.width), float(r.height));
}

ImU32 Tint(float alpha) {
    return ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, alpha));
}

/// The `part` of `piece` stretched into [p0, p1].
void Part(ImDrawList* draw, Piece piece, ImVec2 p0, ImVec2 p1, Share part, float alpha) {
    const auto& r = rects[size_t(piece)];
    const float w = float(texture->Width), h = float(texture->Height);
    const auto u = [&](float share) { return (float(r.x) + share * float(r.width)) / w; };
    const auto v = [&](float share) { return (float(r.y) + share * float(r.height)) / h; };
    draw->AddImage(texture->GetTexRef(), p0, p1, ImVec2(u(part.x0), v(part.y0)), ImVec2(u(part.x1), v(part.y1)),
                   Tint(alpha));
}

void Draw(ImDrawList* draw, Piece piece, ImVec2 p0, ImVec2 p1, float alpha) {
    Part(draw, piece, p0, p1, Share{0.0f, 0.0f, 1.0f, 1.0f}, alpha);
}

/// `piece` `height` tall (its shape kept), centred on `centre`.
void Centred(ImDrawList* draw, Piece piece, ImVec2 centre, float height, float alpha) {
    const ImVec2 size = SizeOf(piece);
    const float width = height * size.x / size.y;
    Draw(draw, piece, ImVec2(centre.x - width * 0.5f, centre.y - height * 0.5f),
         ImVec2(centre.x + width * 0.5f, centre.y + height * 0.5f), alpha);
}

/// The reliquary card in [at, end], of any shape: its corners, arch and flourish at one scale (the
/// card's own shape fitted in), its edges and inside stretched between them.
void Card(ImDrawList* draw, ImVec2 at, ImVec2 end, float alpha) {
    namespace P = BbCoopArt::CardParts;
    const ImVec2 size = SizeOf(Piece::Card);
    const float w = end.x - at.x, h = end.y - at.y;
    const float k = std::min(w / size.x, h / size.y);
    const float cw = P::CornerX * size.x * k, ch = P::CornerY * size.y * k;
    Part(draw, Piece::Card, ImVec2(at.x + cw, at.y + ch), ImVec2(end.x - cw, end.y - ch), P::Inside, alpha);
    Part(draw, Piece::Card, ImVec2(at.x + cw, at.y), ImVec2(end.x - cw, at.y + ch), P::Top, alpha);
    Part(draw, Piece::Card, ImVec2(at.x + cw, end.y - ch), ImVec2(end.x - cw, end.y), P::Bottom, alpha);
    Part(draw, Piece::Card, ImVec2(at.x, at.y + ch), ImVec2(at.x + cw, end.y - ch), P::Left, alpha);
    Part(draw, Piece::Card, ImVec2(end.x - cw, at.y + ch), ImVec2(end.x, end.y - ch), P::Right, alpha);
    const Share corners[4] = {{0.0f, 0.0f, P::CornerX, P::CornerY},
                              {1.0f - P::CornerX, 0.0f, 1.0f, P::CornerY},
                              {0.0f, 1.0f - P::CornerY, P::CornerX, 1.0f},
                              {1.0f - P::CornerX, 1.0f - P::CornerY, 1.0f, 1.0f}};
    const ImVec2 places[4] = {at, ImVec2(end.x - cw, at.y), ImVec2(at.x, end.y - ch), ImVec2(end.x - cw, end.y - ch)};
    for (int i = 0; i < 4; ++i) {
        Part(draw, Piece::Card, places[i], ImVec2(places[i].x + cw, places[i].y + ch), corners[i], alpha);
    }
    const float mid = (at.x + end.x) * 0.5f;
    const auto stamp = [&](Share part, float y0) {
        const float pw = (part.x1 - part.x0) * size.x * k, ph = (part.y1 - part.y0) * size.y * k;
        Part(draw, Piece::Card, ImVec2(mid - pw * 0.5f, y0), ImVec2(mid + pw * 0.5f, y0 + ph), part, alpha);
    };
    stamp(P::Arch, at.y);
    stamp(P::Flourish, end.y - (P::Flourish.y1 - P::Flourish.y0) * size.y * k);
}

} // namespace CoopArt

// Kaniel 2026-10-14: the team screen and the team loading screen in the game's own style: its
// menu art (the wall, the title picture, the cards, the gold selection frame, the rows, the
// ornaments, the button icons) and its menu font, read at runtime from the player's game files
// (bbport_game_art.h) like the HP bars; nothing of the game's is shipped. Each piece falls back to
// the drawn look when the files can't be read. Kaniel 2026-10-16: the settings menu too.
// Kaniel 2026-10-17: the slots, runes, dividers and title scrollwork are the co-op art's
// (CoopArt) when it loaded.
namespace MenuArt {

enum Piece {
    Wall,          // the in-game menus' backdrop
    Title,         // the title screen's picture
    Logo,          // the loading screen's Bloodborne
    Row,           // a menu row (a button)
    RowSelected,   // the gold-framed selected row
    EntryRow,      // a list row with its square slot
    Slot,          // a square slot
    SlotSelected,  // the gold-framed square slot
    Card,          // a tall card
    CardSelected,  // the gold-framed tall card
    HeaderFrame,   // a framed header with corner ornaments
    Divider,       // the silver divider with its scroll
    HeaderOrnament, // the scrollwork under a title
    Flourish,      // a row's scroll
    Runes,         // eight 32 px runes in a row
    ButtonCross,   // the pad's Cross
    ButtonCircle,  // the pad's Circle
    ButtonMove,    // the d-pad
    // Kaniel 2026-10-19: every other button as the game's key guide shows it (BbGameArt's
    // KeyGuideTexture); the launcher's icons put the player's own Xbox or keyboard ones there.
    ButtonSquare,
    ButtonTriangle,
    ButtonL1,
    ButtonR1,
    ButtonL2,
    ButtonR2,
    ButtonL3,
    ButtonR3,
    ButtonOptions,
    ButtonTouchLeft,
    ButtonTouchRight,
    ButtonDpadUp,
    ButtonDpadDown,
    ButtonDpadLeftRight,
    ButtonDpadUpDown,
    ButtonLeftStick,
    ButtonRightStick,
    PieceCount
};

struct Source {
    const char* file;
    const char* texture;
    BbGameArt::PixelRect rect; // empty: all of it
    bool light_is_alpha;       // white art on black: its brightness is its coverage
};

// Measured on MENU_Common_00001-3 (common.tpf.dcx), MENU_Title_00001 and MENU_NowLoading_00001.
constexpr Source Sources[PieceCount] = {
    {"menu/common.tpf.dcx", "MENU_Common_00001", {0, 0, 1920, 1080}, false},
    {"menu/title.tpf.dcx", "MENU_Title_00001", {0, 0, 1780, 1024}, false},
    {"menu/nowloading.tpf.dcx", "MENU_NowLoading_00001", {440, 420, 1520, 660}, true},
    {"menu/common.tpf.dcx", "MENU_Common_00001", {988, 1532, 1562, 1580}, false},
    {"menu/common.tpf.dcx", "MENU_Common_00001", {1156, 1228, 1958, 1326}, false},
    {"menu/common.tpf.dcx", "MENU_Common_00001", {1144, 1438, 1716, 1530}, false},
    {"menu/common.tpf.dcx", "MENU_Common_00001", {482, 1230, 610, 1358}, false},
    {"menu/common.tpf.dcx", "MENU_Common_00001", {626, 1230, 760, 1364}, false},
    {"menu/common.tpf.dcx", "MENU_Common_00002", {2, 708, 134, 966}, false},
    {"menu/common.tpf.dcx", "MENU_Common_00002", {138, 708, 278, 974}, false},
    {"menu/common.tpf.dcx", "MENU_Common_00002", {1156, 412, 1582, 502}, false},
    {"menu/common.tpf.dcx", "MENU_Common_00003", {12, 14, 368, 46}, true},
    {"menu/common.tpf.dcx", "MENU_Common_00003", {42, 58, 438, 106}, true},
    {"menu/common.tpf.dcx", "MENU_Common_00001", {482, 1174, 754, 1208}, false},
    {"menu/common.tpf.dcx", "MENU_Common_00002", {1570, 4, 1826, 36}, false},
    {"menu/common.tpf.dcx", "KG_Cancel", {}, false},
    {"menu/common.tpf.dcx", "KG_OK", {}, false},
    {"menu/common.tpf.dcx", "KG_L_UDLR", {}, false},
    {"menu/common.tpf.dcx", "KG_R_L", {}, false},
    {"menu/common.tpf.dcx", "KG_R_U", {}, false},
    {"menu/common.tpf.dcx", "KG_L1", {}, false},
    {"menu/common.tpf.dcx", "KG_R1", {}, false},
    {"menu/common.tpf.dcx", "KG_L2", {}, false},
    {"menu/common.tpf.dcx", "KG_R2", {}, false},
    {"menu/common.tpf.dcx", "KG_L3", {}, false},
    {"menu/common.tpf.dcx", "KG_R3", {}, false},
    {"menu/common.tpf.dcx", "KG_Start", {}, false},
    {"menu/common.tpf.dcx", "KG_TP_L", {}, false},
    {"menu/common.tpf.dcx", "KG_TP_R", {}, false},
    {"menu/common.tpf.dcx", "KG_L_U", {}, false},
    {"menu/common.tpf.dcx", "KG_L_D", {}, false},
    {"menu/common.tpf.dcx", "KG_L_LR", {}, false},
    {"menu/common.tpf.dcx", "KG_L_UD", {}, false},
    {"menu/common.tpf.dcx", "KG_LS", {}, false},
    {"menu/common.tpf.dcx", "KG_RS", {}, false},
};

/// The key guide piece that shows `texture` (a KG_* name).
std::optional<Piece> KeyIcon(std::string_view texture) {
    for (int i = ButtonCross; i < PieceCount && !texture.empty(); ++i) {
        if (texture == Sources[i].texture) {
            return Piece(i);
        }
    }
    return std::nullopt;
}

ImTextureData* textures[PieceCount] = {};

ImFont* font = nullptr; // the game's menu font
bool font_tried = false;
bool tried = false;
bool coop_tried = false;

std::vector<std::uint8_t> ReadGameFile(const char* relative) {
    std::vector<std::uint8_t> bytes;
    char path[1024] = {};
    bool resolved =
        bbcoop_game_file((std::string("dvdroot_ps4/") + relative).c_str(), path, sizeof(path)) != 0;
    if (!resolved || !path[0]) {
        path[0] = '\0';
        resolved = runtime_file_host_path((std::string("/app0/dvdroot_ps4/") + relative).c_str(),
                                          path, sizeof(path)) == 0 &&
                   path[0] != '\0';
    }
    if (!resolved) {
        static constexpr const char* kEnvDirs[] = {"BB_GAME_DIR", "BB_SHADER_GAME_DIR"};
        std::error_code ec;
        for (const char* ev : kEnvDirs) {
            const char* val = std::getenv(ev);
            if (!val || !*val) {
                continue;
            }
            const std::filesystem::path cand =
                std::filesystem::path{std::u8string_view(reinterpret_cast<const char8_t*>(val))} /
                "dvdroot_ps4" / relative;
            if (std::filesystem::is_regular_file(cand, ec)) {
                const std::string s = cand.string();
                if (s.size() < sizeof(path)) {
                    std::memcpy(path, s.c_str(), s.size() + 1);
                    resolved = true;
                    break;
                }
            }
        }
    }
    if (!resolved) {
        return bytes;
    }
    if (FILE* f = std::fopen(path, "rb")) {
        std::uint8_t chunk[65536];
        for (size_t n; (n = std::fread(chunk, 1, sizeof(chunk), f)) > 0;) {
            bytes.insert(bytes.end(), chunk, chunk + n);
        }
        std::fclose(f);
    }
    return bytes;
}

std::optional<std::vector<std::uint8_t>> DecodeGameFontTtf() {
    static constexpr const char* kFontPaths[] = {
        "menu/engus/font.gfx",
        "menu/rusru/font.gfx",
        "menu/enggb/font.gfx",
        "menu/jpnjp/font.gfx",
    };
    for (const char* rel : kFontPaths) {
        auto raw = ReadGameFile(rel);
        if (raw.empty()) {
            continue;
        }
        if (auto ttf = BbGameArt::TtfFromGfxFont(raw); ttf && !ttf->empty()) {
            return ttf;
        }
    }
    return std::nullopt;
}

void RegisterGameFontTtf(const std::vector<std::uint8_t>& ttf_bytes) {
    if (font != nullptr || ttf_bytes.empty()) {
        return;
    }
    void* data = IM_ALLOC(ttf_bytes.size());
    std::memcpy(data, ttf_bytes.data(), ttf_bytes.size());
    ImFontConfig config;
    config.FontDataOwnedByAtlas = true;
    font = ImGui::GetIO().Fonts->AddFontFromMemoryTTF(data, int(ttf_bytes.size()), 21.0f, &config);
    // Any symbol absent from the game's font falls back seamlessly to DejaVuSans.
    ImFontConfig merge;
    merge.MergeMode = true;
    merge.FontDataOwnedByAtlas = false;
    if (fallback_ttf_data && fallback_ttf_bytes > 0) {
        ImGui::GetIO().Fonts->AddFontFromMemoryTTF(const_cast<unsigned char*>(fallback_ttf_data),
                                                   fallback_ttf_bytes, 21.0f, &merge);
    }
}

void EnsureFontOnly() {
    if (font != nullptr || font_tried) {
        return;
    }
    font_tried = true;
    if (auto ttf = DecodeGameFontTtf()) {
        RegisterGameFontTtf(*ttf);
    }
}

bool HasMountedGameFile(const char* relative) {
    char path[1024] = {};
    if (bbcoop_game_file((std::string("dvdroot_ps4/") + relative).c_str(), path, sizeof(path)) !=
            0 &&
        path[0] != '\0') {
        return true;
    }
    path[0] = '\0';
    return runtime_file_host_path((std::string("/app0/dvdroot_ps4/") + relative).c_str(), path,
                                  sizeof(path)) == 0 &&
           path[0] != '\0';
}

struct DecodedAssets {
    std::array<std::optional<BbGameArt::Image>, PieceCount> pieces;
    std::optional<BbGrimoireArt::DecodedBundle> grimoire;
    std::optional<std::vector<std::uint8_t>> font_ttf;
    std::optional<BbCoopArt::Atlas> coop_atlas;
    int loaded_pieces = 0;
    bool included_coop_art = false;
};

DecodedAssets DecodeAssets(bool include_coop_art, bool include_grimoire, bool include_font,
                           bool only_coop_extra, const std::atomic<bool>* stop) {
    DecodedAssets out{};
    std::map<std::string, std::optional<BbGameArt::TpfFile>> files;
    const int start_i = include_coop_art ? 0 : int(ButtonCross);
    const int end_i = only_coop_extra ? int(ButtonCross) : int(PieceCount);
    for (int i = start_i; i < end_i; ++i) {
        if (stop && stop->load(std::memory_order_acquire)) {
            return out;
        }
        const Source& source = Sources[i];
        auto& file = files[source.file];
        if (!file) {
            file = BbGameArt::TpfFile::Read(ReadGameFile(source.file));
        }
        auto image = file ? file->Piece(source.texture, source.rect) : std::nullopt;
        if (!image) {
            continue;
        }
        if (source.light_is_alpha) {
            for (std::size_t at = 0; at < image->rgba.size(); at += 4) {
                std::uint8_t* px = image->rgba.data() + at;
                px[3] = std::max({px[0], px[1], px[2]});
            }
        }
        out.pieces[i] = std::move(image);
        ++out.loaded_pieces;
    }
    if (include_grimoire) {
        if (stop && stop->load(std::memory_order_acquire)) {
            return out;
        }
        auto& common_file = files["menu/common.tpf.dcx"];
        if (!common_file) {
            common_file = BbGameArt::TpfFile::Read(ReadGameFile("menu/common.tpf.dcx"));
        }
        if (common_file) {
            out.grimoire =
                BbGrimoireArt::DecodeFromCommonTpf(*common_file, /*include_item_sheets=*/false);
        }
    }
    if (include_font) {
        if (stop && stop->load(std::memory_order_acquire)) {
            return out;
        }
        out.font_ttf = DecodeGameFontTtf();
    }
    if (include_coop_art) {
        if (stop && stop->load(std::memory_order_acquire)) {
            return out;
        }
        out.coop_atlas = CoopArt::Decode();
        out.included_coop_art = true;
    }
    return out;
}

void CommitDecoded(DecodedAssets&& assets) {
    int loaded = 0;
    for (int i = 0; i < PieceCount; ++i) {
        auto& image = assets.pieces[i];
        if (!image || textures[i] != nullptr) {
            continue;
        }
        textures[i] = IM_NEW(ImTextureData)();
        textures[i]->Create(ImTextureFormat_RGBA32, image->width, image->height);
        std::memcpy(textures[i]->GetPixels(), image->rgba.data(), image->rgba.size());
        ImGui::RegisterUserTexture(textures[i]);
        ++loaded;
    }
    if (assets.grimoire) {
        BbGrimoireArt::CommitDecoded(std::move(*assets.grimoire));
    }
    if (assets.font_ttf && !assets.font_ttf->empty()) {
        font_tried = true;
        RegisterGameFontTtf(*assets.font_ttf);
    }
    if (assets.coop_atlas) {
        CoopArt::Commit(std::move(assets.coop_atlas));
    }
    if (!tried) {
        std::printf("Overlay: the menus use %d of %d pieces of the game's menu art%s\n", loaded,
                    int(PieceCount), font ? " and its menu font" : " (the game's font did not load)");
    }
    if (loaded > 0 || BbGrimoireArt::IsReady()) {
        tried = true;
    }
    if (assets.included_coop_art) {
        coop_tried = true;
    }
}

struct AsyncPreload {
    // 0 = idle, 1 = decoding in worker, 2 = decoded ready to commit, 3 = committed
    std::atomic<int> state{0};
    std::atomic<bool> stop{false};
    std::mutex mtx;
    std::thread worker;
    std::optional<DecodedAssets> result;
    std::chrono::steady_clock::time_point init_time{};
    std::chrono::steady_clock::time_point last_probe{};

    ~AsyncPreload() {
        stop.store(true, std::memory_order_release);
        if (worker.joinable()) {
            worker.join();
        }
    }
};

AsyncPreload& PreloadState() {
    static AsyncPreload s;
    return s;
}

void MarkInitTime() {
    PreloadState().init_time = std::chrono::steady_clock::now();
}

void KickAsyncPreload(bool bypass_delay = false) {
    const bool want_coop = bbcoop_active();
    const bool need_stage1 = !tried;
    const bool need_coop_extra = want_coop && !coop_tried;
    if (!need_stage1 && !need_coop_extra) {
        return;
    }
    auto& p = PreloadState();
    const int st = p.state.load(std::memory_order_acquire);
    if (st == 1 || st == 2) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    // Wait until boot shader bake/prewarm finishes and at least 800 ms after init so startup
    // stays contention-free while still completing Stage 1 decode during the intro/title screen.
    if (!bypass_delay) {
        if (BbStats::boot_bake_active.load(std::memory_order_acquire) ||
            BbStats::shader_prewarm_active.load(std::memory_order_acquire)) {
            return;
        }
        if (p.init_time.time_since_epoch().count() != 0 &&
            std::chrono::duration_cast<std::chrono::milliseconds>(now - p.init_time).count() < 800) {
            return;
        }
        if (p.last_probe.time_since_epoch().count() != 0 &&
            std::chrono::duration_cast<std::chrono::milliseconds>(now - p.last_probe).count() < 500) {
            return;
        }
    }
    p.last_probe = now;
    if (!HasMountedGameFile("menu/common.tpf.dcx")) {
        return;
    }
    if (p.worker.joinable()) {
        p.worker.join();
    }
    const bool include_font = need_stage1 && (font == nullptr);
    const bool only_coop_extra = !need_stage1 && need_coop_extra;
    p.state.store(1, std::memory_order_release);
    p.worker = std::thread([want_coop, need_stage1, include_font, only_coop_extra] {
        Common::SetCurrentThreadName("bb:ArtPreload");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
#ifdef __linux__
        (void)setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10);
#endif
        auto& ps = PreloadState();
        DecodedAssets decoded =
            DecodeAssets(want_coop, need_stage1, include_font, only_coop_extra, &ps.stop);
        if (ps.stop.load(std::memory_order_acquire)) {
            ps.state.store(0, std::memory_order_release);
            return;
        }
        const bool ok = decoded.loaded_pieces > 0 ||
                        (decoded.grimoire && decoded.grimoire->piece_count > 0) ||
                        decoded.included_coop_art;
        if (ok) {
            {
                std::scoped_lock lk{ps.mtx};
                ps.result = std::move(decoded);
            }
            ps.state.store(2, std::memory_order_release);
        } else {
            ps.state.store(0, std::memory_order_release);
        }
    });
}

bool IsPreloadInFlight() {
    return PreloadState().state.load(std::memory_order_acquire) == 1;
}

bool HasReadyAsyncPreload() {
    return PreloadState().state.load(std::memory_order_acquire) == 2;
}

bool CommitAsyncPreloadIfReady() {
    auto& p = PreloadState();
    if (p.state.load(std::memory_order_acquire) != 2) {
        return false;
    }
    if (p.worker.joinable()) {
        p.worker.join();
    }
    std::optional<DecodedAssets> local;
    {
        std::scoped_lock lk{p.mtx};
        local = std::move(p.result);
        p.result.reset();
    }
    if (local) {
        CommitDecoded(std::move(*local));
        p.state.store(tried ? 3 : 0, std::memory_order_release);
        return tried;
    }
    p.state.store(0, std::memory_order_release);
    return false;
}

/// Commits pre-decoded background menu art when ready, or kicks the background worker without
/// ever blocking bb:Present (eliminates the 100-380 ms first-Insert synchronous join/decode hitch).
void Load() {
    const bool want_coop = bbcoop_active();
    if (tried && (!want_coop || coop_tried)) {
        return;
    }
    auto& p = PreloadState();
    const int st = p.state.load(std::memory_order_acquire);
    if (st == 2) {
        CommitAsyncPreloadIfReady();
        return;
    }
    if (st == 1) {
        // Background decode is in flight on bb:ArtPreload; let the menu wait 1-3 frames instead of
        // stalling bb:Present on worker.join().
        return;
    }
    KickAsyncPreload(/*bypass_delay=*/true);
}

/// The co-op art's piece in place of the game's `piece`, if it has one.
std::optional<CoopArt::Piece> Own(Piece piece) {
    if (!CoopArt::Has()) {
        return std::nullopt;
    }
    switch (piece) {
    case Divider:
        return CoopArt::Piece::Divider;
    case HeaderOrnament:
        return CoopArt::Piece::TitleOrnament;
    case Slot:
        return CoopArt::Piece::Medallion;
    case SlotSelected:
        return CoopArt::Piece::MedallionReady;
    default:
        return std::nullopt;
    }
}

bool Has(Piece piece) {
    return Own(piece) || textures[piece] != nullptr;
}

ImVec2 SizeOf(Piece piece) {
    if (const auto own = Own(piece)) {
        // About the game's size, so layouts stay: its divider 356 px wide; the scrollwork 34 px tall
        // (the game's is 48 with clear space round its drawing).
        const ImVec2 size = CoopArt::SizeOf(*own);
        if (piece == Divider) {
            return ImVec2(356.0f, 356.0f * size.y / size.x);
        }
        if (piece == HeaderOrnament) {
            return ImVec2(34.0f * size.x / size.y, 34.0f);
        }
        return size;
    }
    return textures[piece] ? ImVec2(float(textures[piece]->Width), float(textures[piece]->Height))
                           : ImVec2(0, 0);
}

ImU32 Tint(float alpha, ImU32 tint = IM_COL32_WHITE) {
    const ImVec4 c = ImGui::ColorConvertU32ToFloat4(tint);
    return ImGui::GetColorU32(ImVec4(c.x, c.y, c.z, c.w * alpha));
}

/// `piece` (its source pixels [s0, s1]) stretched into [p0, p1].
void Part(ImDrawList* draw, Piece piece, ImVec2 p0, ImVec2 p1, ImVec2 s0, ImVec2 s1, ImU32 color) {
    const ImVec2 size = SizeOf(piece);
    draw->AddImage(textures[piece]->GetTexRef(), p0, p1,
                   ImVec2(s0.x / size.x, s0.y / size.y),
                   ImVec2(s1.x / size.x, s1.y / size.y), color);
}

/// All of `piece` stretched into [p0, p1]; false when it is not loaded.
bool Draw(ImDrawList* draw, Piece piece, ImVec2 p0, ImVec2 p1, float alpha = 1.0f,
          ImU32 tint = IM_COL32_WHITE) {
    if (const auto own = Own(piece)) {
        // The medallions are round where the game's slots were square: a little larger, and the
        // ready one's outer ring round the same medallion.
        float grow = 1.0f;
        if (piece == Slot || piece == SlotSelected) {
            grow = 1.2f * CoopArt::SizeOf(*own).x / CoopArt::SizeOf(CoopArt::Piece::Medallion).x;
        }
        const ImVec2 c((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f);
        const ImVec2 half((p1.x - p0.x) * 0.5f * grow, (p1.y - p0.y) * 0.5f * grow);
        CoopArt::Draw(draw, *own, ImVec2(c.x - half.x, c.y - half.y), ImVec2(c.x + half.x, c.y + half.y), alpha);
        return true;
    }
    if (!Has(piece)) {
        return false;
    }
    Part(draw, piece, p0, p1, ImVec2(0, 0), SizeOf(piece), Tint(alpha, tint));
    return true;
}

/// `piece` as a nine-slice frame into [p0, p1]: its corners (`edge` source pixels, drawn `drawn`
/// pixels) kept, its edges and middle stretched.
bool Nine(ImDrawList* draw, Piece piece, ImVec2 p0, ImVec2 p1, float edge, float drawn,
          float alpha = 1.0f) {
    if (!Has(piece)) {
        return false;
    }
    const ImVec2 size = SizeOf(piece);
    drawn = std::min({drawn, (p1.x - p0.x) * 0.5f, (p1.y - p0.y) * 0.5f});
    const float sx[4] = {0, edge, size.x - edge, size.x}, sy[4] = {0, edge, size.y - edge, size.y};
    const float dx[4] = {p0.x, p0.x + drawn, p1.x - drawn, p1.x};
    const float dy[4] = {p0.y, p0.y + drawn, p1.y - drawn, p1.y};
    const ImU32 color = Tint(alpha);
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 3; ++x) {
            Part(draw, piece, ImVec2(dx[x], dy[y]), ImVec2(dx[x + 1], dy[y + 1]), ImVec2(sx[x], sy[y]),
                 ImVec2(sx[x + 1], sy[y + 1]), color);
        }
    }
    return true;
}

/// `piece` filling [p0, p1] without stretching it out of shape (cut to fit), as a backdrop.
bool Cover(ImDrawList* draw, Piece piece, ImVec2 p0, ImVec2 p1, float alpha = 1.0f) {
    if (!Has(piece)) {
        return false;
    }
    const ImVec2 size = SizeOf(piece);
    const float want = (p1.x - p0.x) / (p1.y - p0.y), have = size.x / size.y;
    ImVec2 s0(0, 0), s1 = size;
    if (have > want) {
        const float cut = (size.x - size.y * want) * 0.5f;
        s0.x = cut;
        s1.x = size.x - cut;
    } else {
        const float cut = (size.y - size.x / want) * 0.5f;
        s0.y = cut;
        s1.y = size.y - cut;
    }
    Part(draw, piece, p0, p1, s0, s1, Tint(alpha));
    return true;
}

/// Rune `index` (0..7) of the runes row, into [p0, p1].
bool Rune(ImDrawList* draw, int index, ImVec2 p0, ImVec2 p1, float alpha = 1.0f) {
    if (CoopArt::Has()) {
        // The place's hunter sigil (four), a little larger than the rune was in its medallion.
        const ImVec2 c((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f);
        const float half = (p1.x - p0.x) * 0.6f;
        CoopArt::Draw(draw, CoopArt::Piece(int(CoopArt::Piece::Sigil0) + index % 4), ImVec2(c.x - half, c.y - half),
                      ImVec2(c.x + half, c.y + half), alpha);
        return true;
    }
    if (!Has(Runes)) {
        return false;
    }
    const float side = SizeOf(Runes).y;
    Part(draw, Runes, p0, p1, ImVec2(side * float(index % 8), 0), ImVec2(side * float(index % 8 + 1), side),
         Tint(alpha));
    return true;
}

void LoadLanguage() {}

/// The menus' text font: Bloodborne's own serif when loaded, else fallback font.
ImFont* Font() {
    return font != nullptr ? font : serif_font;
}

/// A soft dark vignette over [p0, p1] (the game's menus darken toward their edges).
void Vignette(ImDrawList* draw, ImVec2 p0, ImVec2 p1, float strength) {
    const ImU32 dark = IM_COL32(0, 0, 0, int(255 * strength)), clear = IM_COL32(0, 0, 0, 0);
    const float band = (p1.y - p0.y) * 0.22f;
    draw->AddRectFilledMultiColor(p0, ImVec2(p1.x, p0.y + band), dark, dark, clear, clear);
    draw->AddRectFilledMultiColor(ImVec2(p0.x, p1.y - band), p1, clear, clear, dark, dark);
    const float side = (p1.x - p0.x) * 0.16f;
    draw->AddRectFilledMultiColor(p0, ImVec2(p0.x + side, p1.y), dark, clear, clear, dark);
    draw->AddRectFilledMultiColor(ImVec2(p1.x - side, p0.y), p1, clear, dark, dark, clear);
}

} // namespace MenuArt

// The game's HP bar (the party list's art): the settings menu's sliders, the team loading
// screen's progress.
namespace Party {
bool GameHpBar(ImDrawList* draw, ImVec2 b0, float width, float height, float fill, float alpha);
void LoadGauge();
} // namespace Party

// The settings menu, laid out like a PC game's options screen in the game's own style: the game
// dimmed behind, a centred panel on the menus' wall between the game's dividers, tabs (L1/R1,
// Q/E, mouse), one setting per row on the game's menu rows ("name  < value >": left/right change
// it, Cross/Enter steps it, the mouse clicks either side), the focused row's description at the
// bottom and the game's key guide in the footer. Kaniel 2026-10-16: the same art, font and
// colours as the team screens and the party list (MenuArt), the drawn look without the art.
namespace Ui {

float S(float v) {
    return v * base_scale;
}
const char* T(const char* english, const char* russian) {
    return BbSettings::MenuText(english, russian);
}
// The accent (gold) and the bright text over it; the team screens draw in the souls counter's
// grey instead (Kaniel 2026-10-18, GreyAccent).
ImVec4 accent{0.80f, 0.68f, 0.46f, 1.0f};
ImVec4 accent_bright{0.96f, 0.88f, 0.70f, 1.0f};
ImU32 Gold(float alpha = 1.0f) {
    return ImGui::GetColorU32(ImVec4(accent.x, accent.y, accent.z, alpha));
}
ImU32 Bright(float alpha = 1.0f) {
    return ImGui::GetColorU32(ImVec4(accent_bright.x, accent_bright.y, accent_bright.z, alpha));
}
/// While it lives, Gold() is the souls counter's grey and Bright() a near white.
struct GreyAccent {
    ImVec4 was = accent, was_bright = accent_bright;
    GreyAccent() {
        accent = ImVec4(BbCoopArt::SoulsGrey[0] / 255.0f, BbCoopArt::SoulsGrey[1] / 255.0f,
                        BbCoopArt::SoulsGrey[2] / 255.0f, 1.0f);
        accent_bright = ImVec4(0.93f, 0.94f, 0.94f, 1.0f);
    }
    ~GreyAccent() {
        accent = was;
        accent_bright = was_bright;
    }
};
ImU32 Plain(float alpha = 1.0f) {
    return ImGui::GetColorU32(ImVec4(0.80f, 0.77f, 0.70f, alpha));
}
ImU32 Dim(float alpha = 1.0f) {
    return ImGui::GetColorU32(ImVec4(0.48f, 0.46f, 0.42f, alpha));
}

/// Kaniel 2026-10-19: the buttons our screens name are the game's own key guide icons (the
/// launcher's Xbox or keyboard ones in their place for those players), never written out; the
/// keys only the overlay reads (its menus' Q / E, Escape) are key caps for a keyboard player.
/// Texts name a button as {L1} ("Hold {Circle} to give up"); translations keep the names.
namespace Keys {

/// The icon set the game's own icons show (run.py's BB_ICONS_SET): 'p'layStation, 'x'box,
/// 'k'eyboard or 's'witch; with "auto" the device used last (bbport_prompts.h).
char IconSet() {
    switch (BbSettings::Get().control_type.load(std::memory_order_relaxed)) {
    case BbSettings::ControlKeyboardMouse: return 'k';
    case BbSettings::ControlGamepadXbox: return 'x';
    case BbSettings::ControlGamepadPS: return 'p';
    default: {
        // ControlAuto: follow the last active input device reported by runtime_pad
        // (0 = PlayStation pad, 1 = Xbox/other pad, 2 = Keyboard & Mouse, -1 = default KB/M).
        const int dev = runtime_pad_prompt_device();
        if (dev == 0) return 'p';
        if (dev == 1) return 'x';
        return 'k';
    }
    }
}

/// A button as texts name it (BbGameArt::KeyGuideTextureNamed): the game's icon of it, and what
/// a key cap says when the game's art could not be read.
struct Name {
    MenuArt::Piece piece;
    std::string_view fallback;
};

std::optional<Name> Find(std::string_view name) {
    const auto piece = MenuArt::KeyIcon(BbGameArt::KeyGuideTextureNamed(name));
    if (!piece) {
        return std::nullopt;
    }
    return Name{*piece, name.size() <= 3 ? name : name.substr(0, 2)};
}

/// A key cap with `label`, its left edge and middle at `at`, `height` tall (only measured without
/// `draw`); returns its width.
float Cap(ImDrawList* draw, std::string_view label, ImVec2 at, float height, float alpha) {
    ImFont* font = sans_font;
    const float size = height * 0.55f, r = height * 0.5f;
    const float text = font->CalcTextSizeA(size, FLT_MAX, 0.0f, label.data(), label.data() + label.size()).x;
    const float w = std::max(text + height * 0.5f, height);
    if (draw) {
        const ImVec2 a(at.x, at.y - r * 0.85f), b(at.x + w, at.y + r * 0.85f);
        draw->AddRectFilled(a, b, ImGui::GetColorU32(ImVec4(0.06f, 0.05f, 0.05f, 0.85f * alpha)), height * 0.16f);
        draw->AddRect(a, b, Plain(0.75f * alpha), height * 0.16f, 0, std::max(1.0f, height * 0.06f));
        draw->AddText(font, size, ImVec2(at.x + (w - text) * 0.5f, at.y - size * 0.55f), Plain(alpha),
                      label.data(), label.data() + label.size());
    }
    return w;
}

/// The game's icon of `name`, its left edge and middle at `at`, `height` tall (only measured
/// without `draw`); a key cap when the art could not be read. Returns its width.
float Icon(ImDrawList* draw, const Name& name, ImVec2 at, float height, float alpha) {
    if (!MenuArt::Has(name.piece)) {
        return Cap(draw, name.fallback, at, height, alpha);
    }
    if (draw) {
        MenuArt::Draw(draw, name.piece, ImVec2(at.x, at.y - height * 0.5f), ImVec2(at.x + height, at.y + height * 0.5f),
                      alpha);
    }
    return height;
}

/// A list of buttons as `"L1 R1"` (side by side) or `"L3+R3"` (pressed together: a '+' between),
/// as icons (`caps`: key caps with those words) from `at`; returns the width.
float Glyphs(ImDrawList* draw, std::string_view list, bool caps, ImVec2 at, float height, float alpha) {
    const float gap = height * 0.12f;
    float x = at.x;
    std::size_t start = 0;
    while (start < list.size()) {
        std::size_t end = list.find_first_of(" +", start);
        if (end == std::string_view::npos) {
            end = list.size();
        }
        const std::string_view word = list.substr(start, end - start);
        if (!word.empty()) {
            if (x > at.x) {
                x += gap;
            }
            const auto name = caps ? std::nullopt : Find(word);
            x += name ? Icon(draw, *name, ImVec2(x, at.y), height, alpha) : Cap(draw, word, ImVec2(x, at.y), height, alpha);
        }
        if (end < list.size() && list[end] == '+') {
            const float size = height * 0.6f, w = sans_font->CalcTextSizeA(size, FLT_MAX, 0.0f, "+").x;
            if (draw) {
                draw->AddText(sans_font, size, ImVec2(x + gap, at.y - size * 0.55f), Plain(0.8f * alpha), "+");
            }
            x += gap + w;
        }
        start = end + 1;
    }
    return x - at.x;
}

/// One entry of a key guide: the pad's buttons (Glyphs' list), a keyboard player's keys (key caps;
/// null: the pad's buttons, whose icons the launcher draws as that player's keys; empty: not for a
/// keyboard), and what they do.
struct Hint {
    const char* pad;
    const char* keys;
    const char* text;
};

/// A key guide as the game's (icons, then what they do) in the current font, centred on [x0, x1]
/// with its last line's bottom at `bottom`; a little smaller, else on two lines, when it does not
/// fit (BbKeyGuide). Returns its top.
float Guide(ImDrawList* draw, std::span<const Hint> hints, float x0, float x1, float bottom, float alpha = 1.0f) {
    const bool keyboard = IconSet() == 'k';
    const float icon = ImGui::GetFontSize() * 1.45f, icon_gap = S(6.0f), entry_gap = S(28.0f);
    std::vector<const Hint*> shown;
    std::vector<BbKeyGuide::Entry> entries;
    for (const Hint& hint : hints) {
        const char* list = keyboard && hint.keys ? hint.keys : hint.pad;
        if (!list || !*list) {
            continue;
        }
        shown.push_back(&hint);
        entries.push_back({Glyphs(nullptr, list, keyboard && hint.keys, ImVec2(0, 0), icon, 1.0f),
                           ImGui::CalcTextSize(hint.text).x});
    }
    const BbKeyGuide::Layout layout = BbKeyGuide::Arrange(entries, icon_gap, entry_gap, x1 - x0);
    const float scale = layout.scale, line_h = icon * scale + S(8.0f);
    const float top = bottom - float(layout.lines) * line_h + S(8.0f);
    ImFont* font = ImGui::GetFont();
    const float size = ImGui::GetFontSize() * scale;
    for (std::size_t i = 0; i < shown.size(); ++i) {
        const Hint& hint = *shown[i];
        const BbKeyGuide::Place& place = layout.places[i];
        const float mid = top + float(place.line) * line_h + icon * scale * 0.5f;
        const char* list = keyboard && hint.keys ? hint.keys : hint.pad;
        float x = x0 + place.x;
        x += Glyphs(draw, list, keyboard && hint.keys, ImVec2(x, mid), icon * scale, alpha) + icon_gap * scale;
        draw->AddText(font, size, ImVec2(x, mid - size * 0.5f), Plain(0.85f * alpha), hint.text);
    }
    return top;
}

} // namespace Keys

/// The game's dialog border: a line fading out to both ends, a small diamond in the middle.
void Ornament(ImDrawList* draw, float x0, float x1, float y) {
    const float mid = (x0 + x1) * 0.5f, t = S(1.2f), d = S(5.0f);
    draw->AddRectFilledMultiColor(ImVec2(x0, y - t * 0.5f), ImVec2(mid, y + t * 0.5f), Gold(0.0f),
                                  Gold(0.85f), Gold(0.85f), Gold(0.0f));
    draw->AddRectFilledMultiColor(ImVec2(mid, y - t * 0.5f), ImVec2(x1, y + t * 0.5f), Gold(0.85f),
                                  Gold(0.0f), Gold(0.0f), Gold(0.85f));
    draw->AddQuadFilled(ImVec2(mid, y - d), ImVec2(mid + d, y), ImVec2(mid, y + d),
                        ImVec2(mid - d, y), Gold(0.95f));
    draw->AddQuadFilled(ImVec2(mid - d * 3.0f, y - d * 0.5f), ImVec2(mid - d * 2.5f, y),
                        ImVec2(mid - d * 3.0f, y + d * 0.5f), ImVec2(mid - d * 3.5f, y), Gold(0.7f));
    draw->AddQuadFilled(ImVec2(mid + d * 3.0f, y - d * 0.5f), ImVec2(mid + d * 3.5f, y),
                        ImVec2(mid + d * 3.0f, y + d * 0.5f), ImVec2(mid + d * 2.5f, y), Gold(0.7f));
}

/// The game's silver divider centred on [x0, x1] at `y` (the drawn ornament without the art).
void Divider(ImDrawList* draw, float x0, float x1, float y, float alpha = 0.9f) {
    const ImVec2 size = MenuArt::SizeOf(MenuArt::Divider);
    if (size.x <= 0.0f) {
        Ornament(draw, x0, x1, y);
        return;
    }
    const float w = std::min(x1 - x0, S(size.x * 1.1f)), h = w * size.y / size.x;
    const float mid = (x0 + x1) * 0.5f;
    MenuArt::Draw(draw, MenuArt::Divider, ImVec2(mid - w * 0.5f, y - h * 0.5f), ImVec2(mid + w * 0.5f, y + h * 0.5f),
                  alpha);
}

/// The game's scrollwork under a title, centred on `mid` from `y`; returns its height (0 without
/// the art).
float HeaderOrnament(ImDrawList* draw, float mid, float y, float scale, float alpha = 0.8f) {
    if (!MenuArt::Has(MenuArt::HeaderOrnament)) {
        return 0.0f;
    }
    const ImVec2 o = MenuArt::SizeOf(MenuArt::HeaderOrnament);
    const float ow = S(o.x * scale), oh = ow * o.y / o.x;
    MenuArt::Draw(draw, MenuArt::HeaderOrnament, ImVec2(mid - ow * 0.5f, y), ImVec2(mid + ow * 0.5f, y + oh), alpha);
    return oh;
}

/// `text` cut to `width` in the current font, "..." at its end when it was longer (a long name never
/// runs over the button or the card edge next to it).
std::string Fit(const char* text, float width) {
    if (ImGui::CalcTextSize(text).x <= width) {
        return text;
    }
    const float dots = ImGui::CalcTextSize("...").x;
    std::string cut(text);
    while (!cut.empty() && ImGui::CalcTextSize(cut.c_str()).x + dots > width) {
        // Drop one UTF-8 character (and any continuation bytes before it).
        do {
            cut.pop_back();
        } while (!cut.empty() && (static_cast<unsigned char>(cut.back()) & 0xC0) == 0x80);
    }
    return cut + "...";
}

/// A hunter's card: the game's stone card; the player's own framed in gold over it (the game's
/// selected card is tinted blue, out of place among the others).
void HunterCard(ImDrawList* draw, ImVec2 at, ImVec2 end, bool mine, float alpha = 1.0f) {
    if (CoopArt::Has()) {
        CoopArt::Card(draw, at, end, alpha);
        if (mine) {
            const float in = S(9.0f);
            draw->AddRect(ImVec2(at.x + in, at.y + in), ImVec2(end.x - in, end.y - in), Gold(0.55f), 0.0f, 0, S(1.2f));
        }
        return;
    }
    MenuArt::Nine(draw, MenuArt::Card, at, end, 14.0f, S(12.0f), alpha);
    if (mine) {
        const float in = S(4.0f);
        draw->AddRectFilled(ImVec2(at.x + in, at.y + in), ImVec2(end.x - in, end.y - in), Gold(0.06f));
        draw->AddRect(ImVec2(at.x + in, at.y + in), ImVec2(end.x - in, end.y - in), Gold(0.85f), 0.0f, 0, S(1.5f));
    }
}

/// A list's rule under its heading: a gold line fading out to the right (drawn: the game's scroll
/// art comes without a see-through background).
void ListRule(ImDrawList* draw, float x0, float x1, float y) {
    const float t = S(1.2f), d = S(4.0f);
    draw->AddRectFilledMultiColor(ImVec2(x0 + d * 2.5f, y - t * 0.5f), ImVec2(x1, y + t * 0.5f), Gold(0.7f), Gold(0.0f),
                                  Gold(0.0f), Gold(0.7f));
    draw->AddQuadFilled(ImVec2(x0 + d, y - d), ImVec2(x0 + d * 2.0f, y), ImVec2(x0 + d, y + d), ImVec2(x0, y),
                        Gold(0.9f));
}

/// `text` in the current font wrapped to `width` from `at`, its lines spaced apart (the game's
/// font draws taller than ImGui's line height: wrapped lines touched); returns its height.
float WrappedText(ImDrawList* draw, ImVec2 at, float width, ImU32 color, const char* text) {
    ImFont* font = ImGui::GetFont();
    const float size = ImGui::GetFontSize(), step = std::round(size * 1.3f);
    const char* end = text + std::strlen(text);
    float y = at.y;
    if (std::strchr(text, '{')) {
        // Buttons named as {L3}: the game's icons in the line, the words wrapped round them.
        const float icon = size * 1.3f, right = at.x + width;
        float x = at.x;
        for (const char* run = text; run < end;) {
            const char* open = std::strchr(run, '{');
            const char* close = open ? std::strchr(open, '}') : nullptr;
            const auto name = close ? Keys::Find(std::string_view(open + 1, close - open - 1)) : std::nullopt;
            const char* stop = name ? open : end;
            if (!name && open && close) { // not a button: the braces stay words
                stop = close + 1;
            }
            while (run < stop) {
                const char* cut = font->CalcWordWrapPosition(size, run, stop, right - x);
                if (cut == run && *cut != '\n') {
                    if (x > at.x) { // nothing more fits on this line
                        x = at.x;
                        y += step;
                        continue;
                    }
                    cut = run + ImTextCountUtf8BytesFromChar(run, stop);
                }
                draw->AddText(font, size, ImVec2(x, y), color, run, cut);
                x += font->CalcTextSizeA(size, FLT_MAX, 0.0f, run, cut).x;
                if (cut < stop) {
                    x = at.x;
                    y += step;
                    run = ImTextCalcWordWrapNextLineStart(cut, stop);
                } else {
                    run = cut;
                }
            }
            if (name) {
                const float w = Keys::Icon(nullptr, *name, ImVec2(0, 0), icon, 1.0f);
                if (x + w > right && x > at.x) {
                    x = at.x;
                    y += step;
                }
                x += Keys::Icon(draw, *name, ImVec2(x, y + size * 0.55f), icon,
                                float((color >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f);
                run = close + 1;
            }
        }
        return y + step - at.y;
    }
    for (const char* line = text; line < end;) {
        const char* cut = font->CalcWordWrapPosition(size, line, end, width);
        if (cut == line && *cut != '\n') {
            cut = line + ImTextCountUtf8BytesFromChar(line, end); // a word wider than the line
        }
        draw->AddText(font, size, ImVec2(at.x, y), color, line, cut);
        y += step;
        line = ImTextCalcWordWrapNextLineStart(cut, end);
    }
    return y - at.y;
}

} // namespace Ui

namespace Team {
using namespace Ui;

bbcoop_lobby lobby{};
bool open = false; // present thread: as Visible() read it last

struct Focus {
    int focus = 0; // the focused button's index, last frame (when its id is drawn no more)
    int items = 0;
    BbMenuFocus::Dir move = BbMenuFocus::Dir::None;
    bool activate = false;
    bool fresh = true; // the screen just came up: the focus goes to the Begin button
    // The focused button by its id, so the focus stays on it when the rows before it change
    // (Kaniel 2026-10-14: once an invitation was accepted its row went, and Cross landed on the
    // next button); this frame's button ids in order.
    std::string id;
    std::vector<std::string> ids;
    // Kaniel 2026-10-29: this frame's buttons on screen (the d-pad follows their grid), and the one
    // the mouse moved onto or clicked (it takes the focus wherever it is in the order: before, a
    // button drawn ahead of the focused one lost the mouse to it, and both showed lit).
    std::vector<BbMenuFocus::Item> rects;
    int pointed = -1;
    bool was_in_team = false;
    // A page opened or closed during this frame (OpenSettings, CloseSettings): `id` names a button
    // of the next frame's page, so this frame's buttons do not settle it (the focus went to the
    // settings' last row by its index, and back to the wrong button).
    bool page_switched = false;
    bool mouse_active = true;   // mouse hover leads until directional keys/dpad move
    std::string prev_id;        // last settled focus id (drives authentic Hover SFX)
    int online_scroll = 0;      // mouse-wheel scroll offset for Hunters online list
};
Focus focus;

/// The frame's buttons are drawn: the focus goes where the mouse pointed, else moves as asked.
void SettleFocus() {
    if (focus.page_switched) {
        focus.page_switched = false;
        focus.prev_id = focus.id;
        return;
    }
    if (focus.items <= 0) {
        return;
    }
    int current = -1;
    for (int i = 0; i < focus.items; ++i) {
        if (focus.ids[static_cast<size_t>(i)] == focus.id) {
            current = i;
            break;
        }
    }
    if (current < 0) {
        current = std::clamp(focus.focus, 0, focus.items - 1); // its button went: the one in its place
    }
    focus.focus = BbMenuFocus::Settle(focus.rects, current, focus.pointed, focus.move);
    focus.id = focus.ids[static_cast<size_t>(focus.focus)];
    if (!focus.prev_id.empty() && focus.id != focus.prev_id) {
        BbUiSfx::Play(BbUiSfx::Sound::Hover);
    }
    focus.prev_id = focus.id;
}

// A friend the lobby does not list (a hosted server lists 32 players): the hunter's name to invite,
// or the team's code to join, typed in the window's text entry (the game's name dialog's, drawn by
// TextPrompt; Enter or Cross sends it, Escape or Circle not).
enum class Ask { None, Name, Code };
Ask asking = Ask::None;

void BeginAsk(Ask what) {
    const char* prompt = what == Ask::Name ? T("Name of the hunter to invite", "Имя охотника для приглашения")
                                           : T("Code of the team to join", "Код команды для вступления");
    if (bbgpu_text_input_begin("", prompt)) {
        asking = what;
    }
}

void PollAsk() {
    if (asking == Ask::None) {
        return;
    }
    char text[128];
    const int state = bbgpu_text_input_poll(text, sizeof(text));
    if (state == 0) {
        return; // still typing
    }
    if (state == 1 && text[0] != 0) {
        BbUiSfx::Play(BbUiSfx::Sound::Confirm);
        bbcoop_lobby_request(asking == Ask::Name ? BBCOOP_TEAM_INVITE_NAME : BBCOOP_TEAM_JOIN_CODE, text);
    } else {
        BbUiSfx::Play(BbUiSfx::Sound::Cancel);
    }
    asking = Ask::None;
}

/// A button's place in the focus and the mouse, `size` at `at`: true when pressed (clicked, or
/// Cross on it); `focused` says whether the focus is on it.
bool Press(const char* id, ImVec2 at, ImVec2 size, bool enabled, bool& focused,
           BbUiSfx::Sound sfx = BbUiSfx::Sound::Select) {
    const int index = focus.items++;
    focus.ids.emplace_back(id);
    focus.rects.push_back({at.x, at.y, at.x + size.x, at.y + size.y, enabled});
    ImGui::SetCursorScreenPos(at);
    ImGui::PushID(id);
    const bool clicked = ImGui::InvisibleButton("##b", size) && enabled;
    const bool hovered = ImGui::IsItemHovered();
    ImGui::PopID();
    const bool mouse_hover = hovered && enabled && focus.mouse_active;
    if (clicked || mouse_hover) {
        focus.pointed = index; // the focus goes here once the frame is drawn (SettleFocus)
    }
    // One focused button a frame: immediate mouse highlight or the one SettleFocus chose.
    focused = mouse_hover || (focus.id.empty() ? focus.focus == index : focus.id == id);
    const bool pressed = clicked || (enabled && focused && focus.activate);
    if (pressed && sfx != BbUiSfx::Sound::Count) {
        BbUiSfx::Play(sfx);
    }
    return pressed;
}

/// One button: its label (drawn centred in `size` at `at`), true when pressed.
bool Button(ImDrawList* draw, const char* id, const char* label, ImVec2 at, ImVec2 size, bool enabled = true,
            bool primary = false, BbUiSfx::Sound sfx = BbUiSfx::Sound::Select) {
    bool focused = false;
    const bool pressed = Press(id, at, size, enabled, focused, sfx);
    const ImVec2 end(at.x + size.x, at.y + size.y);
    // The game's row; the focused one framed in gold over it (the game's selected row is tinted
    // blue, out of place on this screen's stone).
    if (MenuArt::Nine(draw, MenuArt::Row, at, end, 12.0f, S(9.0f), enabled ? 1.0f : 0.5f)) {
        if (focused && enabled) {
            const float in = S(2.0f);
            draw->AddRectFilled(ImVec2(at.x + in, at.y + in), ImVec2(end.x - in, end.y - in), Gold(0.10f));
            draw->AddRect(ImVec2(at.x + in, at.y + in), ImVec2(end.x - in, end.y - in), Gold(0.9f), 0.0f, 0, S(1.5f));
        }
    } else {
        draw->AddRectFilled(at, end, focused ? Gold(primary ? 0.30f : 0.20f) : Gold(primary ? 0.12f : 0.05f),
                            S(2.0f));
        draw->AddRect(at, end, focused ? Gold(0.95f) : Gold(enabled ? 0.45f : 0.15f), S(2.0f), 0, S(1.2f));
    }
    const ImVec2 ts = ImGui::CalcTextSize(label);
    draw->AddText(ImVec2(at.x + (size.x - ts.x) * 0.5f, at.y + (size.y - ts.y) * 0.5f),
                  !enabled ? Dim(0.6f) : focused ? Bright() : Plain(), label);
    return pressed;
}

const char* StateText(const bbcoop_lobby_entry& e, bool member) {
    if (e.state == BBCOOP_LOBBY_PLAYING) {
        return T("In the hunt", "На охоте");
    }
    if (e.state == BBCOOP_LOBBY_OFFLINE) {
        return T("Away", "Не в сети");
    }
    if (member && e.ready) {
        return T("Ready", "Готов");
    }
    return T("Selected", "Выбран");
}

ImU32 StateColor(const bbcoop_lobby_entry& e, bool member) {
    if (e.state == BBCOOP_LOBBY_OFFLINE) {
        return Dim();
    }
    if (e.state == BBCOOP_LOBBY_PLAYING || (member && e.ready)) {
        return Gold();
    }
    return Plain(0.85f);
}

// Amanises 2026-10-26: a listed hunter's state with its team ("P1's team 2/4, open", "Hunting:
// P1's team 3/4"), for Hunters online and the friends page.
std::string TeamStateText(const bbcoop_lobby_entry& e) {
    if (e.in_my_team) {
        return T("In your team", "В вашей команде");
    }
    if (e.team_leader[0] == '\0' || e.state == BBCOOP_LOBBY_OFFLINE) {
        return StateText(e, false);
    }
    const int size = lobby.team_size > 0 ? lobby.team_size : BBCOOP_LOBBY_TEAM;
    char out[128];
    if (e.team_started && e.state == BBCOOP_LOBBY_PLAYING) {
        std::snprintf(out, sizeof(out), T("Hunting: %s's team %d/%d", "На охоте: команда %s %d/%d"),
                      e.team_leader, e.team_members, size);
    } else if (e.team_open && e.team_members < size) {
        std::snprintf(out, sizeof(out), T("%s's team %d/%d, open", "Команда %s %d/%d, открыта"), e.team_leader,
                      e.team_members, size);
    } else {
        std::snprintf(out, sizeof(out), T("%s's team %d/%d", "Команда %s %d/%d"), e.team_leader, e.team_members,
                      size);
    }
    return out;
}

ImU32 TeamStateColor(const bbcoop_lobby_entry& e) {
    return e.in_my_team ? Gold() : StateColor(e, false);
}

/// A hunter's place: the emblem, the name, the state; an empty one says so.
void Card(ImDrawList* draw, ImVec2 at, ImVec2 size, const bbcoop_lobby_entry* member, bool leader,
          int place = 0) {
    const ImVec2 end(at.x + size.x, at.y + size.y);
    if (MenuArt::Has(MenuArt::Card)) {
        const bool mine = member != nullptr && std::strcmp(member->id, lobby.me) == 0;
        HunterCard(draw, at, end, mine, member ? 1.0f : 0.55f);
        const float fit = size.x - S(28.0f);
        const float mid = (at.x + end.x) * 0.5f;
        // The emblem: the hunter's rune in a square slot, framed in gold once ready.
        const float slot = S(96.0f), sy = at.y + S(34.0f);
        const bool ready = member && (member->ready || member->state == BBCOOP_LOBBY_PLAYING);
        if (!MenuArt::Draw(draw, ready ? MenuArt::SlotSelected : MenuArt::Slot, ImVec2(mid - slot * 0.5f, sy),
                           ImVec2(mid + slot * 0.5f, sy + slot), member ? 1.0f : 0.5f)) {
            draw->AddRect(ImVec2(mid - slot * 0.5f, sy), ImVec2(mid + slot * 0.5f, sy + slot), Gold(0.4f));
        }
        if (member) {
            const float rune = slot * 0.58f;
            MenuArt::Rune(draw, place, ImVec2(mid - rune * 0.5f, sy + (slot - rune) * 0.5f),
                          ImVec2(mid + rune * 0.5f, sy + (slot + rune) * 0.5f),
                          member->state == BBCOOP_LOBBY_OFFLINE ? 0.35f : 1.0f);
        }
        const auto centred = [&](const char* text, float y, ImU32 color) {
            const std::string line = Fit(text, fit);
            const ImVec2 ts = ImGui::CalcTextSize(line.c_str());
            draw->AddText(ImVec2(mid - ts.x * 0.5f, y), color, line.c_str());
        };
        // The marks: the leader's hat at the top left, the ready quill at the top right.
        if (member && CoopArt::Has()) {
            const float mark = S(44.0f), in = S(34.0f);
            if (leader) {
                CoopArt::Centred(draw, CoopArt::Piece::MarkLeader, ImVec2(at.x + in, at.y + in), mark, 0.95f);
            }
            if (ready) {
                CoopArt::Centred(draw, CoopArt::Piece::MarkReady, ImVec2(end.x - in, at.y + in), mark, 0.95f);
            }
        }
        ImGui::PushFont(MenuArt::Font(), 26.0f);
        centred(member ? member->name : T("An empty place", "Свободное место"), at.y + S(146.0f),
                member ? Bright() : Dim(0.7f));
        ImGui::PopFont();
        ImGui::PushFont(MenuArt::Font(), 19.0f);
        if (member) {
            centred(StateText(*member, true), at.y + S(184.0f), StateColor(*member, true));
            if (leader) {
                centred(T("Leader, hosts the hunt", "Лидер, принимает у себя"), at.y + S(210.0f), Gold(0.75f));
            }
        } else {
            centred(T("Invite a hunter below", "Пригласите охотника ниже"), at.y + S(184.0f), Dim(0.6f));
        }
        ImGui::PopFont();
        return;
    }
    draw->AddRectFilledMultiColor(at, end, IM_COL32(28, 24, 20, 235), IM_COL32(28, 24, 20, 235),
                                  IM_COL32(10, 9, 8, 235), IM_COL32(10, 9, 8, 235));
    draw->AddRect(at, end, member ? Gold(0.55f) : Gold(0.18f), S(2.0f), 0, S(1.2f));
    Ornament(draw, at.x + S(14.0f), end.x - S(14.0f), at.y + S(12.0f));
    const float mid = (at.x + end.x) * 0.5f;
    // The emblem: a hunter's diamond, filled when the place is taken.
    const float r = S(34.0f), cy = at.y + S(96.0f);
    const ImU32 emblem = member ? StateColor(*member, true) : Dim(0.35f);
    draw->AddQuad(ImVec2(mid, cy - r), ImVec2(mid + r, cy), ImVec2(mid, cy + r), ImVec2(mid - r, cy), emblem,
                  S(2.0f));
    if (member) {
        const float k = r * 0.55f;
        draw->AddQuadFilled(ImVec2(mid, cy - k), ImVec2(mid + k, cy), ImVec2(mid, cy + k), ImVec2(mid - k, cy),
                            emblem);
    }
    ImGui::PushFont(MenuArt::Font(), 24.0f);
    const char* name = member ? member->name : T("An empty place", "Свободное место");
    ImVec2 ns = ImGui::CalcTextSize(name);
    draw->AddText(ImVec2(mid - ns.x * 0.5f, at.y + S(156.0f)), member ? Bright() : Dim(0.7f), name);
    ImGui::PopFont();
    ImGui::PushFont(MenuArt::Font(), 18.0f);
    if (member) {
        const char* state = StateText(*member, true);
        ns = ImGui::CalcTextSize(state);
        draw->AddText(ImVec2(mid - ns.x * 0.5f, at.y + S(194.0f)), StateColor(*member, true), state);
        if (leader) {
            const char* lead = T("Leader, hosts the hunt", "Лидер, принимает у себя");
            ns = ImGui::CalcTextSize(lead);
            draw->AddText(ImVec2(mid - ns.x * 0.5f, at.y + S(222.0f)), Gold(0.75f), lead);
        }
    } else {
        const char* note = T("Invite a hunter below", "Пригласите охотника ниже");
        ns = ImGui::CalcTextSize(note);
        draw->AddText(ImVec2(mid - ns.x * 0.5f, at.y + S(194.0f)), Dim(0.6f), note);
    }
    ImGui::PopFont();
    Ornament(draw, at.x + S(14.0f), end.x - S(14.0f), end.y - S(12.0f));
}

/// The team menu in game: the server's last refusal or what the screen does, and its keys.
void MenuHint(ImDrawList* draw, ImVec2 win, ImVec2 size, float y, bool leader_hosts) {
    ImGui::PushFont(MenuArt::Font(), 18.0f);
    const char* hint = leader_hosts
                           ? T("You host the hunt: remove the others before you leave, or quit to the title.",
                               "Вы принимаете охоту: исключите остальных перед уходом или выйдите в меню.")
                       : lobby.in_hunt ? T("Invite hunters online; they join your hunt where they stand.",
                                           "Приглашайте охотников в сети: они присоединятся там, где стоят.")
                       : lobby.in_team && lobby.playing
                           ? T("Join the hunt: this character goes into the team's world where it stands.",
                               "Вступите в охоту: персонаж войдёт в мир команды там, где стоит.")
                           : T("Accept an invitation to join a team's hunt, or create a team.",
                               "Примите приглашение, чтобы вступить в охоту команды, или создайте команду.");
    const char* line = lobby.notice[0] ? lobby.notice : hint;
    ImVec2 ts = ImGui::CalcTextSize(line);
    draw->AddText(ImVec2(win.x + (size.x - ts.x) * 0.5f, y),
                  lobby.notice[0] ? ImU32(IM_COL32(220, 150, 110, 255)) : Plain(0.8f), line);
    const Keys::Hint keys[] = {{"Dpad", "Arrows", T("Move", "Выбор")},
                               {"Cross", "Enter", T("Choose", "Нажать")},
                               {"Triangle", "", T("Team settings", "Настройки команды")},
                               {"Circle", "Esc", T("Close", "Закрыть")}};
    Keys::Guide(draw, keys, win.x + S(36.0f), win.x + size.x - S(36.0f),
                win.y + size.y - S(BbKeyGuide::BottomClearance));
    ImGui::PopFont();
}

/// Kaniel 2026-10-17: the world list, as the game's Load Game lists its saves: one row per world
/// of the server's (and a new one first), the d-pad moves, Cross picks, Triangle forgets (pressed
/// twice), Square resets its lamps (pressed twice; Provi 2026-10-29), Circle goes back. Only the team's leader (or a player in no team yet: the team it makes
/// takes the pick) opens it.
struct WorldPicker {
    bool open = false;
    int row = 0; // 0: a new world, 1..: lobby.worlds[row - 1]
    int top = 0; // the first row shown
    bool moved = false; // the player moved the focus (else it follows the chosen world)
    std::string armed; // the world Triangle asked about, and when
    double armed_at = 0.0;
    std::string reset_armed; // the world Square asked about, and when
    double reset_armed_at = 0.0;
};
WorldPicker picker;

bool CanPickWorld() {
    return lobby.signed_in && !lobby.menu && (lobby.in_team ? lobby.leader && !lobby.started : true);
}

/// What the death mode means, under the team settings while its row has the focus.
const char* DeathModeHint() {
    return lobby.in_team && lobby.death_mode == BBCOOP_DEATH_SPECTATE
               ? T("Spectate: a hunter who falls watches a teammate until one uses a lamp or the boss dies, then "
                   "wakes at their own lamp. Everyone down is still a wipe.",
                   "Наблюдение: павший охотник смотрит за союзником, пока кто-то не воспользуется фонарём или "
                   "босс не падёт, и затем очнётся у своего фонаря. Если пали все — это всё ещё поражение.")
               : T("Go down: a hunter who falls stays down until a teammate strikes them back up, or gives up "
                   "with {Circle}.",
                   "Падение: павший охотник лежит, пока союзник не поднимет его ударами, или сдаётся {Circle}.");
}

// Amanises 2026-10-29: the duel's setup page, from the Duel button: free for all, or teams (The
// Yharnamites, The Hunters, The Great Ones) the challenger deals out; a hunter on no team is not
// asked. Two teams with someone on them at least.
struct DuelSetup {
    bool open = false;
    bool teams = false;
    int count = 0;
    bbcoop_duel_candidate hunters[BBCOOP_DUEL_CANDIDATES]{};
    int team[BBCOOP_DUEL_CANDIDATES]{};
};
DuelSetup duel_setup;

const char* DuelTeamName(int team) {
    switch (team) {
    case BBCOOP_DUEL_TEAM_YHARNAMITES:
        return T("The Yharnamites", "Ярнамцы");
    case BBCOOP_DUEL_TEAM_HUNTERS:
        return T("The Hunters", "Охотники");
    case BBCOOP_DUEL_TEAM_GREAT_ONES:
        return T("The Great Ones", "Великие");
    default:
        return T("Not in this duel", "Не участвует");
    }
}

// Each team's colour: the Yharnamites' old gold, the Hunters' blood, the Great Ones' pale cosmos.
ImU32 DuelTeamColor(int team, float alpha = 1.0f) {
    switch (team) {
    case BBCOOP_DUEL_TEAM_YHARNAMITES:
        return ImGui::GetColorU32(ImVec4(0.84f, 0.70f, 0.42f, alpha));
    case BBCOOP_DUEL_TEAM_HUNTERS:
        return ImGui::GetColorU32(ImVec4(0.86f, 0.26f, 0.26f, alpha));
    case BBCOOP_DUEL_TEAM_GREAT_ONES:
        return ImGui::GetColorU32(ImVec4(0.62f, 0.68f, 0.96f, alpha));
    default:
        return Dim(0.7f * alpha);
    }
}

// Two even teams, dealt at random (Shuffle, and the first deal).
void DealDuelTeams(bool shuffle) {
    std::vector<int> order(static_cast<size_t>(duel_setup.count));
    for (int i = 0; i < duel_setup.count; ++i) {
        order[static_cast<size_t>(i)] = i;
    }
    if (shuffle) {
        static std::mt19937 random{std::random_device{}()};
        std::shuffle(order.begin(), order.end(), random);
    }
    for (int k = 0; k < duel_setup.count; ++k) {
        duel_setup.team[order[static_cast<size_t>(k)]] = k % 2 == 0 ? BBCOOP_DUEL_TEAM_YHARNAMITES : BBCOOP_DUEL_TEAM_HUNTERS;
    }
}

void OpenDuelSetup() {
    duel_setup.open = true;
    duel_setup.count = bbcoop_duel_candidates(duel_setup.hunters, BBCOOP_DUEL_CANDIDATES);
    DealDuelTeams(false);
    focus.id = duel_setup.teams ? "dteams" : "dffa";
    focus.activate = false; // the press that opened it is used up
    focus.page_switched = true;
    BbUiSfx::Play(BbUiSfx::Sound::TabSwitch);
}

void CloseDuelSetup() {
    duel_setup.open = false;
    focus.id = "duel"; // back on the button that opened it
    focus.activate = false;
    focus.page_switched = true;
}

// Why the teams cannot go yet ("" when they can).
const char* DuelTeamsProblem() {
    bool used[4]{};
    for (int i = 0; i < duel_setup.count; ++i) {
        if (duel_setup.hunters[i].self && duel_setup.team[i] == 0) {
            return T("Put yourself on a team.", "Выберите себе команду.");
        }
        used[duel_setup.team[i]] = true;
    }
    if (static_cast<int>(used[1]) + static_cast<int>(used[2]) + static_cast<int>(used[3]) < 2) {
        return T("Put hunters on at least two teams.", "Распределите охотников хотя бы в две команды.");
    }
    return "";
}

void DrawDuelSetup(ImDrawList* draw, ImVec2 win, ImVec2 size) {
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
        ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
        BbUiSfx::Play(BbUiSfx::Sound::Cancel);
        CloseDuelSetup();
        return;
    }
    ImGui::PushFont(MenuArt::Font(), 40.0f);
    const char* title = T("Duel", "Дуэль");
    ImVec2 ts = ImGui::CalcTextSize(title);
    draw->AddText(ImVec2(win.x + (size.x - ts.x) * 0.5f, win.y + S(30.0f)), Bright(), title);
    ImGui::PopFont();
    ImGui::PushFont(MenuArt::Font(), 20.0f);
    const char* about = duel_setup.teams
                            ? T("Choose a hunter to move them to another team. Teammates cannot hurt each other; "
                                "the last team standing wins.",
                                "Выберите охотника, чтобы перевести его в другую команду. Союзники не ранят друг "
                                "друга; побеждает последняя устоявшая команда.")
                            : T("Everyone here fights everyone. The last hunter standing wins.",
                                "Все здесь сражаются со всеми. Побеждает последний устоявший охотник.");
    WrappedText(draw, ImVec2(win.x + S(120.0f), win.y + S(84.0f)), size.x - S(240.0f), Gold(0.85f), about);
    ImGui::PopFont();

    ImGui::PushFont(MenuArt::Font(), 24.0f);
    const float bw = S(BbPartyLayout::TeamButtonWidth), bh = S(54.0f), gap = S(16.0f);
    float y = win.y + S(150.0f);
    // The two ways, side by side; the chosen one lit.
    const float mx = win.x + (size.x - (2 * bw + gap)) * 0.5f;
    if (Button(draw, "dffa", T("Free for all", "Все против всех"), ImVec2(mx, y), ImVec2(bw, bh), true,
               !duel_setup.teams)) {
        duel_setup.teams = false;
    }
    if (Button(draw, "dteams", T("Teams", "Команды"), ImVec2(mx + bw + gap, y), ImVec2(bw, bh), true,
               duel_setup.teams)) {
        duel_setup.teams = true;
    }
    const float mark_y = y + bh + S(4.0f);
    draw->AddRectFilled(ImVec2((duel_setup.teams ? mx + bw + gap : mx) + S(30.0f), mark_y),
                        ImVec2((duel_setup.teams ? mx + bw + gap : mx) + bw - S(30.0f), mark_y + S(3.0f)),
                        Gold(0.9f));
    y += bh + S(30.0f);

    // The hunters here, each with its team (a press moves it on: the challenger always has one).
    const float list_w = std::min(S(900.0f), size.x - S(160.0f));
    const float list_x = win.x + (size.x - list_w) * 0.5f, row_h = S(58.0f);
    for (int i = 0; i < duel_setup.count; ++i) {
        const bbcoop_duel_candidate& hunter = duel_setup.hunters[i];
        const std::string id = "dh" + std::to_string(i);
        const ImVec2 at(list_x, y);
        if (Button(draw, id.c_str(), "", at, ImVec2(list_w, row_h - S(6.0f)), duel_setup.teams)) {
            int& team = duel_setup.team[i];
            team = hunter.self ? team % 3 + 1 : (team + 1) % 4;
        }
        const int team = duel_setup.teams ? duel_setup.team[i] : 0;
        const ImU32 color = duel_setup.teams ? DuelTeamColor(team) : Plain();
        draw->AddRectFilled(ImVec2(at.x + S(10.0f), at.y + S(10.0f)), ImVec2(at.x + S(16.0f), at.y + row_h - S(16.0f)),
                            duel_setup.teams ? DuelTeamColor(team) : Gold(0.4f));
        std::string name = hunter.name[0] ? hunter.name : hunter.member;
        if (hunter.self) {
            name += T(" (you)", " (вы)");
        }
        draw->AddText(ImVec2(at.x + S(30.0f), at.y + S(13.0f)), Plain(), Fit(name.c_str(), list_w * 0.5f).c_str());
        const char* label = duel_setup.teams ? DuelTeamName(team) : T("Fights everyone", "Сражается со всеми");
        const ImVec2 ls = ImGui::CalcTextSize(label);
        draw->AddText(ImVec2(at.x + list_w - S(24.0f) - ls.x, at.y + S(13.0f)), color, label);
        y += row_h;
    }
    if (duel_setup.count < 2) {
        draw->AddText(ImVec2(list_x, y), Dim(), T("Nobody else of your team is here.", "Здесь нет никого из вашей команды."));
        y += row_h;
    }

    // Shuffle (teams), Send, Back.
    const char* problem = duel_setup.teams ? DuelTeamsProblem() : "";
    const bool can_send = duel_setup.count >= 2 && problem[0] == 0;
    const float by = win.y + size.y - S(180.0f);
    const int buttons = duel_setup.teams ? 3 : 2;
    float bx = win.x + (size.x - (buttons * bw + (buttons - 1) * gap)) * 0.5f;
    if (duel_setup.teams) {
        if (Button(draw, "dshuffle", T("Shuffle", "Перемешать"), ImVec2(bx, by), ImVec2(bw, bh))) {
            DealDuelTeams(true);
        }
        bx += bw + gap;
    }
    if (Button(draw, "dsend", T("Send the challenge", "Бросить вызов"), ImVec2(bx, by), ImVec2(bw, bh), can_send,
               true, BbUiSfx::Sound::InvasionOmen)) {
        if (duel_setup.teams) {
            bbcoop_duel_propose_teams(duel_setup.hunters, duel_setup.team, duel_setup.count);
        } else {
            bbcoop_duel_propose();
        }
        duel_setup.open = false;
        bbcoop_team_menu(0);
    }
    bx += bw + gap;
    if (Button(draw, "dback", T("Back", "Назад"), ImVec2(bx, by), ImVec2(bw, bh), true, false,
               BbUiSfx::Sound::Cancel)) {
        CloseDuelSetup();
    }
    ImGui::PopFont();
    if (problem[0]) {
        ImGui::PushFont(MenuArt::Font(), 19.0f);
        const ImVec2 ps = ImGui::CalcTextSize(problem);
        draw->AddText(ImVec2(win.x + (size.x - ps.x) * 0.5f, by + bh + S(18.0f)), ImGui::GetColorU32(ImVec4(0.86f, 0.52f, 0.46f, 0.95f)),
                      problem);
        ImGui::PopFont();
    }
}

/// Kaniel 2026-10-29 ("too overcrowded"): how the team is joined, invaders and the death mode, one
/// choice each for the whole team, on their own page behind the settings button in the screen's top
/// right corner (Triangle opens it too). Its leader changes them, the others see them.
/// Kaniel 2026-11-05: the team rules on the settings page, as the lobby has them (the team's) or
/// as its leader just set them.
/// Kaniel 2026-11-11: this page is the one place for them (the launcher has none): the game keeps
/// what the leader sets for its next start (the game's SetOwnRules).
struct TeamRules {
    bool scale = true, rot = false, travel = false, vote = false;
    int tempo = 0;
    float hp = 3.0f, damage = 1.5f, poise = 3.0f;
    bool friendly_fire = false; // Kaniel 2026-11-11
    bool operator==(const TeamRules&) const = default;
};

TeamRules LobbyRules() {
    return TeamRules{.scale = lobby.rule_scale != 0,
                     .rot = lobby.rule_rot != 0,
                     .travel = lobby.rule_travel != 0,
                     .vote = lobby.rule_travel != 0 && lobby.rule_vote != 0,
                     .tempo = lobby.rule_tempo,
                     .hp = lobby.rule_hp,
                     .damage = lobby.rule_damage,
                     .poise = lobby.rule_poise,
                     .friendly_fire = lobby.rule_friendly_fire != 0};
}

/// The strength row's steps (HP, damage, poise): each press the next, the standard in the middle.
struct Strength {
    float hp, damage, poise;
    const char* en;
    const char* ru;
};
constexpr Strength Strengths[] = {{1.0f, 1.0f, 1.0f, "Game's own", "Как в игре"},
                                  {2.0f, 1.25f, 2.0f, "Mild", "Умеренная"},
                                  {3.0f, 1.5f, 3.0f, "Standard", "Стандартная"},
                                  {4.0f, 2.0f, 4.0f, "Hard", "Высокая"},
                                  {6.0f, 2.5f, 6.0f, "Brutal", "Жестокая"}};

int StrengthIndex(const TeamRules& rules) {
    for (int i = 0; i < int(std::size(Strengths)); ++i) {
        const Strength& s = Strengths[i];
        if (s.hp == rules.hp && s.damage == rules.damage && s.poise == rules.poise) {
            return i;
        }
    }
    return -1;
}

std::string StrengthText(const TeamRules& rules, bool custom) {
    const int index = custom ? -1 : StrengthIndex(rules);
    char text[160];
    std::snprintf(text, sizeof(text), "%s  (HP x%g, %s x%g, %s x%g)",
                  index < 0 ? T("Custom", "Свои значения") : T(Strengths[index].en, Strengths[index].ru),
                  double(rules.hp), T("damage", "урон"), double(rules.damage), T("poise", "стойкость"),
                  double(rules.poise));
    return text; // Custom: the leader's own numbers, a server's own default or an older launcher's
}

/// Kaniel 2026-11-11: the launcher's Custom strength is here now: after the last step the row says
/// Custom and three rows under it set HP, damage and poise by themselves. `custom`: the leader
/// picked Custom (its numbers may still be a step's); numbers that are no step's are Custom too.
/// True when the numbers changed (Custom keeps the last step's until its rows change them).
bool NextStrength(TeamRules& rules, bool& custom) {
    const int index = custom ? -1 : StrengthIndex(rules);
    if (index == int(std::size(Strengths)) - 1) {
        custom = true;
        return false;
    }
    custom = false;
    const Strength& next = Strengths[index < 0 ? 0 : index + 1];
    const bool changed = rules.hp != next.hp || rules.damage != next.damage || rules.poise != next.poise;
    rules.hp = next.hp;
    rules.damage = next.damage;
    rules.poise = next.poise;
    return changed;
}

/// A Custom row's values, each press the next (the first again after the last; a number between
/// two, an older launcher's, goes to the next one up).
constexpr float CustomRates[] = {1.0f, 1.25f, 1.5f, 1.75f, 2.0f, 2.5f, 3.0f, 4.0f, 5.0f, 6.0f, 8.0f, 10.0f};

float NextCustomRate(float rate) {
    for (const float step : CustomRates) {
        if (step > rate) {
            return step;
        }
    }
    return CustomRates[0];
}

/// The text bbcoop_lobby_request(BBCOOP_TEAM_RULES) takes (the game's ScreenRulesText).
std::string ScreenRules(const TeamRules& rules) {
    char text[96];
    std::snprintf(text, sizeof(text), "%d,%d,%d,%d,%d,%g,%g,%g%s", rules.rot ? 1 : 0, rules.travel ? 1 : 0,
                  rules.travel && rules.vote ? 1 : 0, rules.scale ? 1 : 0, rules.tempo, double(rules.hp),
                  double(rules.damage), double(rules.poise), rules.friendly_fire ? ",1" : "");
    return text;
}

struct SettingsPage {
    bool open = false;
    // A press shows its new value at once, until the server's word comes back (or 2 s pass): the
    // row kept its old value meanwhile and read as a press that did nothing.
    int join = -1, invaders = -1, deaths = -1;
    std::optional<TeamRules> rules;
    double pressed_at = 0.0;
    // The leader picked Custom on the strength row: its three rows show while it is on (and
    // whenever the team's numbers are no step's).
    bool custom = false;
};
SettingsPage settings;

void OpenSettings() {
    settings.open = true;
    settings.custom = false; // Custom shows again by itself when the team's numbers are no step's
    focus.id = "set_join";
    focus.activate = false; // the press that opened it is used up
    focus.page_switched = true;
    BbUiSfx::Play(BbUiSfx::Sound::TabSwitch);
}

void CloseSettings() {
    settings.open = false;
    focus.id = "settings"; // back on the button that opened it
    focus.activate = false;
    focus.page_switched = true;
}

/// The settings button: Kaniel's silver cog (CoopArt::Piece::Settings, 2026-10-29: the drawn one in the game's
/// slot "looks really bad"), dimmed until it has the focus, a faint ring behind it then; drawn without the art.
bool SettingsButton(ImDrawList* draw, ImVec2 at, float side) {
    bool focused = false;
    const bool pressed = Press("settings", at, ImVec2(side, side), true, focused, BbUiSfx::Sound::Count);
    const ImVec2 mid(at.x + side * 0.5f, at.y + side * 0.5f);
    if (focused) {
        draw->AddCircleFilled(mid, side * 0.56f, Gold(0.12f), 40);
        draw->AddCircle(mid, side * 0.56f, Gold(0.7f), 40, S(1.5f));
    }
    if (CoopArt::Has()) {
        CoopArt::Centred(draw, CoopArt::Piece::Settings, mid, side * (focused ? 0.96f : 0.9f), focused ? 1.0f : 0.72f);
        return pressed;
    }
    const ImU32 ink = focused ? Bright() : Plain(0.8f);
    const float outer = side * 0.42f, inner = side * 0.32f, hole = side * 0.13f;
    constexpr int teeth = 8;
    for (int i = 0; i < teeth; ++i) {
        const float a = float(i) * 6.2831853f / teeth, w = 0.22f;
        const auto p = [&](float r, float t) { return ImVec2(mid.x + std::cos(t) * r, mid.y + std::sin(t) * r); };
        draw->AddQuadFilled(p(inner, a - w), p(outer, a - w * 0.7f), p(outer, a + w * 0.7f), p(inner, a + w), ink);
    }
    draw->AddCircle(mid, (inner + hole) * 0.5f + S(1.0f), ink, 24, inner - hole);
    return pressed;
}

/// One setting's row: its name on the left, its value on the right; true when pressed.
bool SettingRow(ImDrawList* draw, const char* id, const char* name, const char* value, ImVec2 at, ImVec2 size,
                bool enabled) {
    // The focus goes onto a row its player cannot change too: what it means shows under the rows.
    bool focused = false;
    const bool pressed = Press(id, at, size, true, focused, enabled ? BbUiSfx::Sound::Select : BbUiSfx::Sound::Count) && enabled;
    const ImVec2 end(at.x + size.x, at.y + size.y);
    if (MenuArt::Nine(draw, MenuArt::Row, at, end, 12.0f, S(9.0f), enabled ? 1.0f : 0.6f)) {
        if (focused) {
            const float in = S(2.0f);
            draw->AddRectFilled(ImVec2(at.x + in, at.y + in), ImVec2(end.x - in, end.y - in), Gold(0.10f));
            draw->AddRect(ImVec2(at.x + in, at.y + in), ImVec2(end.x - in, end.y - in), Gold(0.9f), 0.0f, 0, S(1.5f));
        }
    } else {
        draw->AddRectFilled(at, end, focused ? Gold(0.20f) : Gold(0.05f), S(2.0f));
        draw->AddRect(at, end, focused ? Gold(0.95f) : Gold(enabled ? 0.45f : 0.15f), S(2.0f), 0, S(1.2f));
    }
    const float pad = S(22.0f), half = size.x * 0.5f - pad;
    const std::string left = Fit(name, half), right = Fit(value, half);
    const ImVec2 ls = ImGui::CalcTextSize(left.c_str()), rs = ImGui::CalcTextSize(right.c_str());
    draw->AddText(ImVec2(at.x + pad, at.y + (size.y - ls.y) * 0.5f), Gold(enabled ? 0.9f : 0.6f), left.c_str());
    draw->AddText(ImVec2(end.x - pad - rs.x, at.y + (size.y - rs.y) * 0.5f),
                  focused ? Bright() : Plain(enabled ? 1.0f : 0.7f), right.c_str());
    return pressed;
}

void DrawSettings(ImDrawList* draw, ImVec2 win, ImVec2 size) {
    const bool back = ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                      ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                      ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false) ||
                      ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    ImGui::PushFont(MenuArt::Font(), 40.0f);
    const char* title = T("Team settings", "Настройки команды");
    ImVec2 ts = ImGui::CalcTextSize(title);
    draw->AddText(ImVec2(win.x + (size.x - ts.x) * 0.5f, win.y + S(30.0f)), Bright(), title);
    ImGui::PopFont();
    const float mid = win.x + size.x * 0.5f;
    const float under = HeaderOrnament(draw, mid, win.y + S(80.0f), 0.9f);
    const bool leads = lobby.signed_in && lobby.in_team && lobby.leader;
    ImGui::PushFont(MenuArt::Font(), 20.0f);
    const char* who = !lobby.in_team ? T("In a team its leader chooses these for everyone.",
                                         "В команде их выбирает лидер для всех.")
                      : leads        ? T("Your choice is the whole team's.", "Ваш выбор действует на всю команду.")
                                     : T("The leader chooses these for the team.", "Их выбирает лидер команды.");
    ts = ImGui::CalcTextSize(who);
    draw->AddText(ImVec2(mid - ts.x * 0.5f, win.y + S(88.0f) + under), Gold(0.85f), who);
    ImGui::PopFont();

    // The server's word arrived (or never will): the rows show it again.
    const double now = ImGui::GetTime();
    const int join_now = lobby.in_team ? lobby.join : BBCOOP_JOIN_INVITE_ONLY;
    const int invaders_now = lobby.in_team && lobby.allow_invaders ? 1 : 0;
    const int deaths_now = lobby.in_team && lobby.death_mode == BBCOOP_DEATH_SPECTATE ? 1 : 0;
    if (now - settings.pressed_at > 2.0) {
        settings.join = settings.invaders = settings.deaths = -1;
    }
    if (settings.join == join_now) {
        settings.join = -1;
    }
    if (settings.invaders == invaders_now) {
        settings.invaders = -1;
    }
    if (settings.deaths == deaths_now) {
        settings.deaths = -1;
    }
    const int join = settings.join >= 0 ? settings.join : join_now;
    const int invaders = settings.invaders >= 0 ? settings.invaders : invaders_now;
    const int deaths = settings.deaths >= 0 ? settings.deaths : deaths_now;

    // Kaniel 2026-11-05: the team rules (were the leader's launcher's): the enemies' strength, Rot,
    // travelling together and the boss tempo, its leader's to change here, the others' to read.
    TeamRules rules = settings.rules && now - settings.pressed_at <= 2.0 ? *settings.rules : LobbyRules();
    if (settings.rules && (now - settings.pressed_at > 2.0 || *settings.rules == LobbyRules())) {
        settings.rules.reset();
    }
    const bool custom = settings.custom || StrengthIndex(rules) < 0;

    ImGui::PushFont(MenuArt::Font(), 22.0f);
    // Kaniel 2026-11-05: the team rules are here too, so the rows are lower.
    // Kaniel 2026-11-11: Custom's three rows and friendly fire make twelve: lower still where they
    // would put the
    // focused row's meaning onto the key guide (720p; BbPartyLayout::TeamSettingsRows).
    float y = win.y + S(130.0f) + under;
    const float guide_top = win.y + size.y - S(BbKeyGuide::BottomClearance + 27.0f);
    const BbPartyLayout::SettingsRows fit =
        BbPartyLayout::TeamSettingsRows(custom ? 12 : 9, (guide_top - y) / base_scale);
    const ImVec2 row(std::min(S(820.0f), size.x - S(160.0f)), S(fit.height));
    const float rx = mid - row.x * 0.5f, gap = S(fit.gap);
    // Amanises 2026-10-25, open teams: how the team is joined, each press the next way (by invite
    // only, listed with its leader taking who asks, listed for anyone to join).
    const char* join_text = join == BBCOOP_JOIN_OPEN      ? T("Open (Friends & LAN)", "Открыта (Друзья и LAN)")
                            : join == BBCOOP_JOIN_FRIENDS ? T("Friends only", "Только друзья")
                            : join == BBCOOP_JOIN_ASK     ? T("On request", "По запросу")
                                                          : T("Invite only", "По приглашению");
    if (SettingRow(draw, "set_join", T("Joining", "Вступление"), join_text, ImVec2(rx, y), row, leads)) {
        settings.join = join == BBCOOP_JOIN_OPEN      ? BBCOOP_JOIN_FRIENDS
                        : join == BBCOOP_JOIN_FRIENDS ? BBCOOP_JOIN_ASK
                        : join == BBCOOP_JOIN_ASK     ? BBCOOP_JOIN_INVITE_ONLY
                                                      : BBCOOP_JOIN_OPEN;
        settings.pressed_at = now;
        const char* code = settings.join == BBCOOP_JOIN_FRIENDS ? "3"
                           : settings.join == BBCOOP_JOIN_OPEN  ? "2"
                           : settings.join == BBCOOP_JOIN_ASK   ? "1"
                                                                : "0";
        bbcoop_lobby_request(BBCOOP_TEAM_OPEN, code);
    }
    y += row.y + gap;
    // Invasions (docs/INVASIONS.md): the leader allows invaders into the team's world (the server
    // keeps them out unless its operator turned invasions on).
    if (SettingRow(draw, "set_invaders", T("Invaders", "Захватчики"),
                   invaders ? T("Allowed", "Разрешены") : T("Not allowed", "Запрещены"), ImVec2(rx, y), row, leads)) {
        settings.invaders = invaders ? 0 : 1;
        settings.pressed_at = now;
        bbcoop_team_allow_invaders(settings.invaders);
    }
    y += row.y + gap;
    // Kaniel 2026-10-25: how the team's deaths play out; in no team the default (down for a revive).
    if (SettingRow(draw, "deaths", T("Death mode", "Режим смерти"),
                   deaths ? T("Spectate teammates", "Наблюдать за союзниками") : T("Go down (revive)", "Падать (поднимают)"),
                   ImVec2(rx, y), row, leads)) {
        settings.deaths = deaths ? 0 : 1;
        settings.pressed_at = now;
        bbcoop_lobby_request(BBCOOP_TEAM_DEATH_MODE, settings.deaths ? "1" : "0");
    }
    y += row.y + gap;
    bool changed = false;
    if (SettingRow(draw, "rule_enemies", T("Enemies", "Враги"),
                   rules.scale ? T("Auto: stronger with each hunter", "Авто: сильнее с каждым охотником")
                               : T("Fixed: the same for any team", "Постоянно: одинаково для любой команды"),
                   ImVec2(rx, y), row, leads)) {
        rules.scale = !rules.scale;
        changed = true;
    }
    y += row.y + gap;
    const std::string strength = StrengthText(rules, custom);
    if (SettingRow(draw, "rule_strength", T("Enemy strength", "Сила врагов"), strength.c_str(), ImVec2(rx, y), row,
                   leads)) {
        settings.custom = custom;
        changed |= NextStrength(rules, settings.custom);
    }
    y += row.y + gap;
    // Kaniel 2026-11-11: Custom's own numbers (the launcher's Custom fields were here before).
    if (custom) {
        const struct {
            const char* id;
            const char* name;
            float* rate;
        } rates[] = {{"rule_hp", T("Enemy HP", "HP врагов"), &rules.hp},
                     {"rule_damage", T("Enemy damage", "Урон врагов"), &rules.damage},
                     {"rule_poise", T("Enemy poise", "Стойкость врагов"), &rules.poise}};
        for (const auto& rate : rates) {
            char value[24];
            std::snprintf(value, sizeof(value), "x%g", double(*rate.rate));
            if (SettingRow(draw, rate.id, rate.name, value, ImVec2(rx, y), row, leads)) {
                *rate.rate = NextCustomRate(*rate.rate);
                settings.custom = true; // stays Custom when the numbers pass a step's
                changed = true;
            }
            y += row.y + gap;
        }
    }
    if (SettingRow(draw, "rule_rot", T("Rot", "Гниль"), rules.rot ? T("On", "Вкл.") : T("Off", "Выкл."),
                   ImVec2(rx, y), row, leads)) {
        rules.rot = !rules.rot;
        changed = true;
    }
    y += row.y + gap;
    if (SettingRow(draw, "rule_travel", T("Travel together", "Путь вместе"),
                   !rules.travel ? T("Off", "Выкл.")
                   : rules.vote  ? T("On, the team votes", "Вкл., команда голосует")
                                 : T("On", "Вкл."),
                   ImVec2(rx, y), row, leads)) {
        // Off, on, on with the vote, off.
        rules.vote = rules.travel && !rules.vote;
        rules.travel = !rules.travel || rules.vote;
        changed = true;
    }
    y += row.y + gap;
    if (SettingRow(draw, "rule_tempo", T("Boss tempo", "Темп боссов"),
                   rules.tempo == 2   ? T("Relentless", "Беспощадный")
                   : rules.tempo == 1 ? T("Aggressive", "Агрессивный")
                                      : T("Vanilla", "Обычный"),
                   ImVec2(rx, y), row, leads)) {
        rules.tempo = (rules.tempo + 1) % 3;
        changed = true;
    }
    y += row.y + gap;
    // Kaniel 2026-11-11: friendly fire, for a harder hunt (no duel: the strikes just land).
    if (SettingRow(draw, "rule_friendly", T("Friendly fire", "Огонь по своим"),
                   rules.friendly_fire ? T("On", "Вкл.") : T("Off", "Выкл."), ImVec2(rx, y), row, leads)) {
        rules.friendly_fire = !rules.friendly_fire;
        changed = true;
    }
    if (changed) {
        settings.rules = rules;
        settings.pressed_at = now;
        bbcoop_lobby_request(BBCOOP_TEAM_RULES, ScreenRules(rules).c_str());
    }
    y += row.y + S(BbPartyLayout::SettingsRowsUnder);
    ImGui::PopFont();

    // What the focused row means, then the host rules.
    ImGui::PushFont(MenuArt::Font(), 19.0f);
    const char* about = focus.id == "set_join"
                            ? T("Invite only: hunters come in when invited. On request: the team is listed and its "
                                "leader takes who asks. Open to all: anyone listed joins at once.",
                                "По приглашению: охотники входят по приглашению. По запросу: команда видна в списке, "
                                "лидер принимает просящихся. Открыт всем: любой из списка входит сразу.")
                        : focus.id == "set_invaders"
                            ? T("Allowed: hunters of other worlds may invade the team's world as red phantoms (when "
                                "the server allows invasions).",
                                "Разрешены: охотники других миров могут вторгаться в мир команды красными фантомами "
                                "(если сервер разрешает вторжения).")
                        : focus.id == "deaths" ? DeathModeHint()
                        : focus.id == "rule_enemies"
                            ? T("Auto: normal enemies for a hunter alone, stronger with each teammate on the same map, "
                                "up to the strength below for a full team. Fixed: the strength below at all times.",
                                "Авто: обычные враги для одного охотника, сильнее с каждым союзником на той же карте, "
                                "до силы ниже для полной команды. Постоянно: сила ниже всегда.")
                        : focus.id == "rule_strength" || focus.id == "rule_hp" || focus.id == "rule_damage" ||
                                  focus.id == "rule_poise"
                            ? T("The enemies' HP, damage and poise, times the game's own: the same in every "
                                "teammate's game.",
                                "HP, урон и стойкость врагов, во столько раз больше обычных: одинаково в игре "
                                "каждого союзника.")
                        : focus.id == "rule_rot"
                            ? T("A real death (not a down a teammate revives) adds a penalty, until a lamp rest, "
                                "a level up or a boss kill takes it away.",
                                "Настоящая смерть (не падение, из которого поднимают) добавляет штраф, пока его не "
                                "снимет отдых у лампы, новый уровень или победа над боссом.")
                        : focus.id == "rule_travel"
                            ? T("A lamp or headstone trip asks the team to come along; with the vote one No stops "
                                "it.",
                                "Путь через лампу или надгробие зовёт команду с собой; с голосованием одно «Нет» "
                                "его отменяет.")
                        : focus.id == "rule_tempo"
                            ? T("Bosses rest less between attacks and turn faster.",
                                "Боссы меньше отдыхают между атаками и быстрее поворачиваются.")
                        : focus.id == "rule_friendly"
                            ? T("For a harder hunt: teammates' attacks hurt each other at all times. A teammate's "
                                "killing blow counts as any other death.",
                                "Для более трудной охоты: атаки союзников всегда ранят друг друга. Смертельный удар "
                                "союзника считается обычной смертью.")
                            : "";
    if (about[0]) {
        WrappedText(draw, ImVec2(rx, y), row.x, Plain(0.8f), about);
    }
    ImGui::PopFont();

    ImGui::PushFont(MenuArt::Font(), 18.0f);
    const Keys::Hint keys[] = {{"Dpad", "Arrows", T("Move", "Выбор")},
                               {"Cross", "Enter", T("Change", "Изменить")},
                               {"Circle", "Esc", T("Back", "Назад")}};
    Keys::Guide(draw, keys, win.x + S(36.0f), win.x + size.x - S(36.0f),
                win.y + size.y - S(BbKeyGuide::BottomClearance));
    ImGui::PopFont();
    if (back) {
        BbUiSfx::Play(BbUiSfx::Sound::Cancel);
        CloseSettings();
    }
}

void OpenWorldPicker() {
    picker.open = true;
    picker.row = lobby.world >= 0 && lobby.world < lobby.world_count ? lobby.world + 1 : 0;
    picker.top = 0;
    picker.moved = false;
    picker.armed.clear();
    picker.reset_armed.clear();
    BbUiSfx::Play(BbUiSfx::Sound::TabSwitch);
}

/// The list over the whole screen (the team screen's wall behind it).
void DrawWorldPicker(ImDrawList* draw, ImVec2 win, ImVec2 size) {
    const auto pressed = [](std::initializer_list<ImGuiKey> keys) {
        for (const ImGuiKey key : keys) {
            if (ImGui::IsKeyPressed(key, true)) {
                return true;
            }
        }
        return false;
    };
    const int rows = lobby.world_count + 1;
    if (!picker.moved) {
        picker.row = lobby.world >= 0 && lobby.world < lobby.world_count ? lobby.world + 1 : 0;
    }
    picker.row = std::clamp(picker.row, 0, rows - 1);
    const int prev_picker_row = picker.row;
    if (pressed({ImGuiKey_UpArrow, ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadLStickUp})) {
        picker.row = (picker.row + rows - 1) % rows;
        picker.moved = true;
    } else if (pressed({ImGuiKey_DownArrow, ImGuiKey_GamepadDpadDown, ImGuiKey_GamepadLStickDown, ImGuiKey_Tab})) {
        picker.row = (picker.row + 1) % rows;
        picker.moved = true;
    }
    bool back = ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                ImGui::IsMouseClicked(ImGuiMouseButton_Right);
    bool choose = ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) ||
                  ImGui::IsKeyPressed(ImGuiKey_Space, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false);
    bool forget = ImGui::IsKeyPressed(ImGuiKey_Delete, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false);
    bool reset = ImGui::IsKeyPressed(ImGuiKey_R, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, false);

    ImGui::PushFont(MenuArt::Font(), 40.0f);
    const char* title = T("Choose a World", "Выбор мира");
    ImVec2 ts = ImGui::CalcTextSize(title);
    draw->AddText(ImVec2(win.x + (size.x - ts.x) * 0.5f, win.y + S(30.0f)), Bright(), title);
    ImGui::PopFont();
    ImGui::PushFont(MenuArt::Font(), 20.0f);
    const char* about = T("Each world keeps its own progress on the server; any team may hunt in it.",
                          "Каждый мир хранит свой прогресс на сервере; охотиться в нём может любая команда.");
    ts = ImGui::CalcTextSize(about);
    draw->AddText(ImVec2(win.x + (size.x - ts.x) * 0.5f, win.y + S(84.0f)), Gold(0.85f), about);
    ImGui::PopFont();

    // The rows, as many as fit; the list scrolls with the focused one.
    const float list_w = std::min(S(1100.0f), size.x - S(80.0f));
    const float list_x = win.x + (size.x - list_w) * 0.5f;
    const float list_y = win.y + S(130.0f), list_end = win.y + size.y - S(170.0f);
    const float row_h = S(104.0f), row_gap = S(8.0f);
    const int shown = std::max(1, static_cast<int>((list_end - list_y + row_gap) / (row_h + row_gap)));
    if (const float wheel = ImGui::GetIO().MouseWheel; wheel != 0.0f && rows > shown) {
        picker.top -= wheel > 0.0f ? 1 : -1;
        picker.top = std::clamp(picker.top, 0, std::max(0, rows - shown));
        picker.row = std::clamp(picker.row, picker.top, std::min(rows - 1, picker.top + shown - 1));
        picker.moved = true;
    }
    if (picker.row < picker.top) {
        picker.top = picker.row;
    } else if (picker.row >= picker.top + shown) {
        picker.top = picker.row - shown + 1;
    }
    picker.top = std::clamp(picker.top, 0, std::max(0, rows - shown));
    for (int r = picker.top; r < rows && r < picker.top + shown; ++r) {
        const bbcoop_lobby_world* w = r == 0 ? nullptr : &lobby.worlds[r - 1];
        const bool current = r == 0 ? lobby.world < 0 : lobby.world == r - 1;
        const bool busy = w && w->busy;
        const ImVec2 at(list_x, list_y + (r - picker.top) * (row_h + row_gap));
        const ImVec2 end(at.x + list_w, at.y + row_h);
        ImGui::SetCursorScreenPos(at);
        ImGui::PushID(r);
        const bool clicked = ImGui::InvisibleButton("##world", ImVec2(list_w, row_h));
        const bool hovered = ImGui::IsItemHovered();
        ImGui::PopID();
        if (hovered && focus.mouse_active) {
            picker.row = r;
            picker.moved = true;
        }
        if (clicked) {
            picker.row = r;
            picker.moved = true;
            choose = true;
        }
        const bool focused = picker.row == r;
        if (MenuArt::Nine(draw, MenuArt::Row, at, end, 12.0f, S(9.0f), busy ? 0.5f : 1.0f)) {
            if (focused) {
                const float in = S(2.0f);
                draw->AddRectFilled(ImVec2(at.x + in, at.y + in), ImVec2(end.x - in, end.y - in), Gold(0.10f));
                draw->AddRect(ImVec2(at.x + in, at.y + in), ImVec2(end.x - in, end.y - in), Gold(0.9f), 0.0f, 0,
                              S(1.5f));
            }
        } else {
            draw->AddRectFilled(at, end, focused ? Gold(0.18f) : Gold(0.05f), S(2.0f));
            draw->AddRect(at, end, focused ? Gold(0.95f) : Gold(busy ? 0.15f : 0.45f), S(2.0f), 0, S(1.2f));
        }
        const float tx = at.x + S(24.0f), tw = list_w - S(48.0f);
        ImGui::PushFont(MenuArt::Font(), 26.0f);
        const std::string name = w ? w->name : T("A new world", "Новый мир");
        draw->AddText(ImVec2(tx, at.y + S(10.0f)), busy ? Dim(0.6f) : focused ? Bright() : Plain(),
                      Fit(name.c_str(), tw - S(220.0f)).c_str());
        if (current) {
            const char* mark = T("Chosen", "Выбран");
            const ImVec2 ms = ImGui::CalcTextSize(mark);
            draw->AddText(ImVec2(end.x - S(24.0f) - ms.x, at.y + S(10.0f)), Gold(), mark);
        }
        ImGui::PopFont();
        ImGui::PushFont(MenuArt::Font(), 19.0f);
        std::string line, hunters;
        if (!w) {
            line = T("Starts from the leader's save; kept on the server from the first hunt.",
                     "Начинается с сохранения лидера; хранится на сервере с первой охоты.");
        } else {
            const auto add = [&](const std::string& part) {
                if (!part.empty()) {
                    line += (line.empty() ? "" : "   ·   ") + part;
                }
            };
            add(w->when[0] ? std::string(T("Last played ", "Последняя игра ")) + w->when : std::string{});
            add(w->created[0] ? std::string(T("Made ", "Создан ")) + w->created : std::string{});
            if (w->lamps > 0) {
                const std::string count = std::to_string(w->lamps);
                const std::string en = count + (w->lamps == 1 ? " lamp lit" : " lamps lit");
                const std::string ru = "фонарей: " + count;
                add(T(en.c_str(), ru.c_str()));
            }
            hunters = w->characters[0] ? std::string(T("Hunters: ", "Охотники: ")) + w->characters
                                       : std::string(T("No hunter yet", "Ещё никто не играл"));
        }
        draw->AddText(ImVec2(tx, at.y + S(46.0f)), busy ? Dim(0.6f) : Plain(0.85f), Fit(line.c_str(), tw).c_str());
        float hunters_w = tw;
        if (busy) {
            // Right on the hunters' line: why it cannot be picked now.
            const char* note = T("Another team is hunting here now", "Здесь сейчас охотится другая команда");
            const float nw = ImGui::CalcTextSize(note).x;
            draw->AddText(ImVec2(end.x - S(24.0f) - nw, at.y + S(72.0f)), IM_COL32(220, 150, 110, 255), note);
            hunters_w = tw - nw - S(24.0f);
        }
        if (!hunters.empty()) {
            draw->AddText(ImVec2(tx, at.y + S(72.0f)), busy ? Dim(0.7f) : Gold(0.75f),
                          Fit(hunters.c_str(), hunters_w).c_str());
        }
        ImGui::PopFont();
    }
    // More above or below: the game's arrows' place, as a line of dots.
    ImGui::PushFont(MenuArt::Font(), 19.0f);
    if (rows > shown) {
        const std::string where = std::to_string(picker.row + 1) + " / " + std::to_string(rows);
        ts = ImGui::CalcTextSize(where.c_str());
        draw->AddText(ImVec2(list_x + list_w - ts.x, list_end + S(4.0f)), Dim(0.8f), where.c_str());
    }
    ImGui::PopFont();

    // Reset lamps, Forget and Back for the mouse too; Reset lamps and Forget ask first.
    const bbcoop_lobby_world* focused_world = picker.row > 0 ? &lobby.worlds[picker.row - 1] : nullptr;
    const bool armed = focused_world && picker.armed == focused_world->id && ImGui::GetTime() - picker.armed_at < 4.0;
    const bool reset_armed = focused_world && picker.reset_armed == focused_world->id &&
                             ImGui::GetTime() - picker.reset_armed_at < 4.0;
    ImGui::PushFont(MenuArt::Font(), 22.0f);
    const float bw = S(300.0f), bh = S(50.0f), gap = S(24.0f), by = win.y + size.y - S(176.0f);
    float bx = win.x + (size.x - (3 * bw + 2 * gap)) * 0.5f;
    const auto plain_button = [&](const char* id, const char* label, ImVec2 at, bool enabled) {
        ImGui::SetCursorScreenPos(at);
        const bool hit = ImGui::InvisibleButton(id, ImVec2(bw, bh)) && enabled;
        const bool hover = ImGui::IsItemHovered();
        const ImVec2 end(at.x + bw, at.y + bh);
        if (!MenuArt::Nine(draw, MenuArt::Row, at, end, 12.0f, S(9.0f), enabled ? 1.0f : 0.5f)) {
            draw->AddRect(at, end, Gold(enabled ? 0.45f : 0.15f), S(2.0f), 0, S(1.2f));
        }
        if (hover && enabled) {
            draw->AddRect(at, end, Gold(0.9f), 0.0f, 0, S(1.5f));
        }
        const ImVec2 ls = ImGui::CalcTextSize(label);
        draw->AddText(ImVec2(at.x + (bw - ls.x) * 0.5f, at.y + (bh - ls.y) * 0.5f), enabled ? Plain() : Dim(0.6f),
                      label);
        return hit;
    };
    if (plain_button("##reset", reset_armed ? T("Reset lamps? Press again", "Сбросить фонари? Нажмите ещё раз")
                                            : T("Reset lamps", "Сбросить фонари"),
                     ImVec2(bx, by), focused_world && !focused_world->busy)) {
        reset = true;
    }
    bx += bw + gap;
    if (plain_button("##forget", armed ? T("Forget it? Press again", "Забыть? Нажмите ещё раз")
                                       : T("Forget this world", "Забыть этот мир"),
                     ImVec2(bx, by), focused_world && !focused_world->busy)) {
        forget = true;
    }
    bx += bw + gap;
    if (plain_button("##back", T("Back", "Назад"), ImVec2(bx, by), true)) {
        back = true;
    }
    ImGui::PopFont();
    ImGui::PushFont(MenuArt::Font(), 18.0f);
    const char* line = lobby.notice[0] ? lobby.notice
                       : armed ? T("Forgotten worlds go off the list; the server keeps their files aside.",
                                   "Забытые миры исчезают из списка; сервер сохраняет их файлы отдельно.")
                       : reset_armed ? T("Every lamp of this world goes out for every hunter; the rest stays.",
                                         "Все фонари этого мира погаснут для всех охотников; остальное останется.")
                                     : nullptr;
    if (line) {
        ts = ImGui::CalcTextSize(line);
        draw->AddText(ImVec2(win.x + (size.x - ts.x) * 0.5f, by + bh + S(20.0f)),
                      lobby.notice[0] ? ImU32(IM_COL32(220, 150, 110, 255)) : Plain(0.75f), line);
    }
    const Keys::Hint keys[] = {{"UpDown", "Arrows", T("Move", "Выбор")},
                               {"Cross", "Enter", T("Choose", "Выбрать")},
                               {"Square", "R", T("Reset lamps", "Сбросить фонари")},
                               {"Triangle", "Delete", T("Forget", "Забыть")},
                               {"Circle", "Esc", T("Back", "Назад")}};
    Keys::Guide(draw, keys, win.x + S(36.0f), win.x + size.x - S(36.0f),
                win.y + size.y - S(BbKeyGuide::BottomClearance));
    ImGui::PopFont();

    if (picker.row != prev_picker_row) {
        BbUiSfx::Play(BbUiSfx::Sound::Hover);
    }
    if (reset && focused_world && !focused_world->busy) {
        BbUiSfx::Play(reset_armed ? BbUiSfx::Sound::Confirm : BbUiSfx::Sound::Select);
        if (reset_armed) {
            picker.reset_armed.clear();
            bbcoop_lobby_request(BBCOOP_TEAM_RESET_LAMPS, focused_world->id);
        } else {
            picker.reset_armed = focused_world->id;
            picker.reset_armed_at = ImGui::GetTime();
            picker.armed.clear();
        }
    } else if (forget && focused_world && !focused_world->busy) {
        BbUiSfx::Play(armed ? BbUiSfx::Sound::BellCancel : BbUiSfx::Sound::Select);
        if (armed) {
            picker.armed.clear();
            bbcoop_lobby_request(BBCOOP_TEAM_FORGET_WORLD, focused_world->id);
        } else {
            picker.armed = focused_world->id;
            picker.armed_at = ImGui::GetTime();
            picker.reset_armed.clear();
        }
    } else if (choose && !(focused_world && focused_world->busy)) {
        BbUiSfx::Play(BbUiSfx::Sound::Confirm);
        bbcoop_lobby_request(BBCOOP_TEAM_WORLD, focused_world ? focused_world->id : "");
        picker.open = false;
    } else if (back) {
        BbUiSfx::Play(BbUiSfx::Sound::Cancel);
        picker.open = false;
    }
}

/// Amanises 2026-10-25: the friends page, over the team screen as the world list is: a search for
/// players by name (typed on the keyboard), the friends with their state (invite the online ones,
/// remove), the requests waiting for an answer and the ones sent, and what the search found.
/// Circle / Escape goes back.
struct FriendsPage {
    bool open = false;
    char query[40] = {};
    bool typing = false; // the search box had the keyboard last frame: keys are its, not the focus's
    std::string removing; // the friend Remove asked about (pressed twice), and when
    double removing_at = 0.0;
    // Amanises 2026-10-25: the team screen's box over Hunters online (only the names holding it).
    char online_filter[40] = {};
    bool online_typing = false;
    int friend_scroll = 0;
    int req_scroll = 0;
    int search_scroll = 0;
};
FriendsPage friends;

void OpenFriends() {
    friends.open = true;
    friends.removing.clear();
    friends.friend_scroll = 0;
    friends.req_scroll = 0;
    friends.search_scroll = 0;
    focus.fresh = true;
    // The press that opened it is used up: over the game the team screen's fresh focus is its Close
    // button, which the same press closed at once (the screen and the game's page under it).
    focus.activate = false;
    std::snprintf(friends.query, sizeof(friends.query), "%s", lobby.search_query);
    BbUiSfx::Play(BbUiSfx::Sound::TabSwitch);
}

/// One player's row: the name, then `status` right-aligned before `buttons` of width each.
void FriendRow(ImDrawList* draw, float x, float y, float w, float h, const bbcoop_lobby_entry& p,
               const char* status, ImU32 status_color, int buttons, float button_w) {
    MenuArt::Nine(draw, MenuArt::Row, ImVec2(x - S(6.0f), y - S(2.0f)), ImVec2(x + w + S(4.0f), y + h - S(4.0f)),
                  10.0f, S(6.0f), 0.7f);
    const float buttons_w = buttons * (button_w + S(6.0f));
    const float status_end = x + w - buttons_w - S(10.0f);
    // Amanises 2026-10-26: a long state (a team's) keeps room for the name.
    const std::string shown = Fit(status, (status_end - x) * 0.6f);
    const float status_x = status_end - ImGui::CalcTextSize(shown.c_str()).x;
    draw->AddText(ImVec2(x + S(8.0f), y + S(8.0f)), p.state == BBCOOP_LOBBY_OFFLINE ? Plain(0.6f) : Plain(),
                  Fit(p.name, status_x - x - S(20.0f)).c_str());
    draw->AddText(ImVec2(status_x, y + S(8.0f)), status_color, shown.c_str());
}

void DrawFriends(ImDrawList* draw, ImVec2 win, ImVec2 size) {
    const bool back = !friends.typing && (ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
                                          ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                                          ImGui::IsMouseClicked(ImGuiMouseButton_Right));
    ImGui::PushFont(MenuArt::Font(), 40.0f);
    const char* title = T("Friends", "Друзья");
    ImVec2 ts = ImGui::CalcTextSize(title);
    draw->AddText(ImVec2(win.x + (size.x - ts.x) * 0.5f, win.y + S(30.0f)), Bright(), title);
    ImGui::PopFont();

    // The search: the box, Search and Clear.
    ImGui::PushFont(MenuArt::Font(), 22.0f);
    const float box_w = std::min(S(560.0f), size.x * 0.4f), box_h = S(44.0f), sbw = S(150.0f), gap = S(16.0f);
    const float sx = win.x + (size.x - (box_w + 2 * (sbw + gap))) * 0.5f, sy = win.y + S(96.0f);
    ImGui::SetCursorScreenPos(ImVec2(sx, sy + (box_h - ImGui::GetFrameHeight()) * 0.5f));
    ImGui::SetNextItemWidth(box_w);
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.06f, 0.055f, 0.05f, 0.9f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(Gold(0.6f)));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    const bool entered = ImGui::InputTextWithHint("##friend_search", T("Hunter's name", "Имя охотника"),
                                                  friends.query, sizeof(friends.query),
                                                  ImGuiInputTextFlags_EnterReturnsTrue);
    friends.typing = ImGui::IsItemActive();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
    float bx = sx + box_w + gap;
    if (Button(draw, "friend_search", T("Search", "Найти"), ImVec2(bx, sy), ImVec2(sbw, box_h)) || entered) {
        bbcoop_lobby_request(BBCOOP_TEAM_SEARCH, friends.query);
    }
    bx += sbw + gap;
    if (Button(draw, "friend_clear", T("Clear", "Очистить"), ImVec2(bx, sy), ImVec2(sbw, box_h),
               friends.query[0] != 0 || lobby.search_query[0] != 0)) {
        friends.query[0] = 0;
        bbcoop_lobby_request(BBCOOP_TEAM_SEARCH, "");
    }
    ImGui::PopFont();

    // Three lists: friends, requests (received, then sent), what the search found.
    const float lists_y = sy + box_h + S(28.0f), lists_end = win.y + size.y - S(176.0f);
    const float col_gap = S(24.0f), col_w = (size.x - S(72.0f) - 2 * col_gap) / 3.0f;
    const float col_x[3] = {win.x + S(36.0f), win.x + S(36.0f) + col_w + col_gap,
                            win.x + S(36.0f) + 2 * (col_w + col_gap)};
    const float row_h = S(42.0f), small_w = S(104.0f);
    const int rows = std::max(1, static_cast<int>((lists_end - lists_y - S(50.0f)) / row_h));
    ImGui::PushFont(MenuArt::Font(), 22.0f);
    const std::string friends_title =
        std::string(T("Your friends", "Ваши друзья")) + "  (" + std::to_string(lobby.friend_count) + ")";
    draw->AddText(ImVec2(col_x[0], lists_y), Gold(), friends_title.c_str());
    draw->AddText(ImVec2(col_x[1], lists_y), Gold(), T("Friend requests", "Заявки в друзья"));
    draw->AddText(ImVec2(col_x[2], lists_y), Gold(), T("Found", "Найдено"));
    ImGui::PopFont();
    for (const float x : col_x) {
        ListRule(draw, x, x + col_w, lists_y + S(36.0f));
    }
    ImGui::PushFont(MenuArt::Font(), 19.0f);
    const bool can_invite = lobby.in_team && lobby.member_count < BBCOOP_LOBBY_TEAM;
    const auto more = [&](float x, float y, int left) {
        if (left > 0) {
            const std::string line = std::string(T("and more: ", "и ещё: ")) + std::to_string(left);
            draw->AddText(ImVec2(x + S(8.0f), y + S(8.0f)), Dim(), line.c_str());
        }
    };

    // Mouse-wheel scrolling for all 3 columns in Friends.
    if (const float wheel = ImGui::GetIO().MouseWheel; wheel != 0.0f) {
        const ImVec2 mp = ImGui::GetIO().MousePos;
        if (mp.y >= lists_y && mp.y <= lists_end) {
            const int step = wheel > 0.0f ? -1 : 1;
            if (mp.x >= col_x[0] && mp.x <= col_x[0] + col_w) {
                friends.friend_scroll += step;
            } else if (mp.x >= col_x[1] && mp.x <= col_x[1] + col_w) {
                friends.req_scroll += step;
            } else if (mp.x >= col_x[2] && mp.x <= col_x[2] + col_w) {
                friends.search_scroll += step;
            }
        }
    }
    friends.friend_scroll = std::clamp(friends.friend_scroll, 0, std::max(0, lobby.friend_count - rows));
    const int total_reqs = lobby.request_count + lobby.sent_count;
    friends.req_scroll = std::clamp(friends.req_scroll, 0, std::max(0, total_reqs - rows));
    friends.search_scroll = std::clamp(friends.search_scroll, 0, std::max(0, lobby.search_count - rows));

    // Friends: online first (the server's order). Remove asks again before it removes.
    float y = lists_y + S(50.0f);
    if (lobby.friend_count == 0) {
        draw->AddText(ImVec2(col_x[0], y + S(8.0f)), Dim(),
                      T("No friends yet: search for a hunter", "Пока нет друзей: найдите охотника"));
    }
    const int friend_end = std::min(lobby.friend_count, friends.friend_scroll + rows);
    for (int i = friends.friend_scroll; i < friend_end; ++i, y += row_h) {
        const bbcoop_lobby_entry& f = lobby.friends[i];
        const bool armed = friends.removing == f.id && ImGui::GetTime() - friends.removing_at < 4.0;
        const std::string status = TeamStateText(f);
        FriendRow(draw, col_x[0], y, col_w, row_h, f, status.c_str(), TeamStateColor(f), 2, small_w);
        const float b1 = col_x[0] + col_w - 2 * small_w - S(6.0f), b2 = col_x[0] + col_w - small_w;
        const ImVec2 bs(small_w, row_h - S(6.0f));
        if (Button(draw, (std::string("finvite") + f.id).c_str(), T("Invite", "Пригласить"), ImVec2(b1, y), bs,
                   LobbyRows::MayInvite(can_invite, f.in_my_team != 0, f.team_leader) &&
                       f.state != BBCOOP_LOBBY_OFFLINE)) {
            bbcoop_lobby_request(BBCOOP_TEAM_INVITE, f.id);
        }
        if (Button(draw, (std::string("fremove") + f.id).c_str(), armed ? T("Sure?", "Точно?") : T("Remove", "Удалить"),
                   ImVec2(b2, y), bs, true, false, armed ? BbUiSfx::Sound::Cancel : BbUiSfx::Sound::Select)) {
            if (armed) {
                friends.removing.clear();
                bbcoop_lobby_request(BBCOOP_TEAM_FRIEND_REMOVE, f.id);
            } else {
                friends.removing = f.id;
                friends.removing_at = ImGui::GetTime();
            }
        }
    }
    more(col_x[0], y, lobby.friend_count - friend_end);

    // Requests: the ones to answer, then the ones sent (Cancel takes one back).
    y = lists_y + S(50.0f);
    int used = 0;
    if (lobby.request_count == 0 && lobby.sent_count == 0) {
        draw->AddText(ImVec2(col_x[1], y + S(8.0f)), Dim(), T("None", "Нет"));
    }
    for (int idx = friends.req_scroll; idx < total_reqs && used < rows; ++idx, ++used, y += row_h) {
        if (idx < lobby.request_count) {
            const bbcoop_lobby_entry& r = lobby.requests[idx];
            FriendRow(draw, col_x[1], y, col_w, row_h, r, T("asks you", "просит"), Gold(), 2, small_w);
            const float b1 = col_x[1] + col_w - 2 * small_w - S(6.0f), b2 = col_x[1] + col_w - small_w;
            const ImVec2 bs(small_w, row_h - S(6.0f));
            if (Button(draw, (std::string("faccept") + r.id).c_str(), T("Accept", "Принять"), ImVec2(b1, y), bs, true,
                       true, BbUiSfx::Sound::Confirm)) {
                bbcoop_lobby_request(BBCOOP_TEAM_FRIEND_ADD, r.id);
            }
            if (Button(draw, (std::string("fdecline") + r.id).c_str(), T("Decline", "Отклонить"), ImVec2(b2, y), bs,
                       true, false, BbUiSfx::Sound::Cancel)) {
                bbcoop_lobby_request(BBCOOP_TEAM_FRIEND_DECLINE, r.id);
            }
        } else {
            const bbcoop_lobby_entry& s = lobby.sent[idx - lobby.request_count];
            FriendRow(draw, col_x[1], y, col_w, row_h, s, T("asked", "отправлено"), Plain(0.7f), 1, small_w);
            if (Button(draw, (std::string("fcancel") + s.id).c_str(), T("Cancel", "Отменить"),
                       ImVec2(col_x[1] + col_w - small_w, y), ImVec2(small_w, row_h - S(6.0f)), true, false,
                       BbUiSfx::Sound::Cancel)) {
                bbcoop_lobby_request(BBCOOP_TEAM_FRIEND_REMOVE, s.id);
            }
        }
    }
    more(col_x[1], y, total_reqs - (friends.req_scroll + used));

    // The search: each found hunter with what can be done (online or not).
    y = lists_y + S(50.0f);
    if (lobby.search_count == 0) {
        draw->AddText(ImVec2(col_x[2], y + S(8.0f)), Dim(),
                      lobby.search_query[0] ? T("Nobody by that name", "Никого с таким именем")
                                            : T("Type a name and press Search", "Введите имя и нажмите «Найти»"));
    }
    const int search_end = std::min(lobby.search_count, friends.search_scroll + rows);
    for (int i = friends.search_scroll; i < search_end; ++i, y += row_h) {
        const bbcoop_lobby_entry& p = lobby.search[i];
        const bool self = p.relation == BBCOOP_FRIEND_SELF;
        FriendRow(draw, col_x[2], y, col_w, row_h, p, self ? T("You", "Вы") : TeamStateText(p).c_str(),
                  TeamStateColor(p), 1, small_w);
        const char* label = p.relation == BBCOOP_FRIEND_YES        ? T("Friends", "Друзья")
                            : p.relation == BBCOOP_FRIEND_SENT     ? T("Asked", "Отправлено")
                            : p.relation == BBCOOP_FRIEND_RECEIVED ? T("Accept", "Принять")
                            : self                                 ? "-"
                                                                   : T("Add", "Добавить");
        const bool can = p.relation == BBCOOP_FRIEND_NONE || p.relation == BBCOOP_FRIEND_RECEIVED;
        if (Button(draw, (std::string("fadd") + p.id).c_str(), label, ImVec2(col_x[2] + col_w - small_w, y),
                   ImVec2(small_w, row_h - S(6.0f)), can && !self, p.relation == BBCOOP_FRIEND_RECEIVED)) {
            bbcoop_lobby_request(BBCOOP_TEAM_FRIEND_ADD, p.id);
        }
    }
    more(col_x[2], y, lobby.search_count - search_end);
    ImGui::PopFont();

    // Back, the server's last refusal or the hint, and the keys.
    ImGui::PushFont(MenuArt::Font(), 24.0f);
    const float bw = S(260.0f), bh = S(54.0f), by = win.y + size.y - S(180.0f);
    const bool pressed_back = Button(draw, "friends_back", T("Back", "Назад"),
                                     ImVec2(win.x + (size.x - bw) * 0.5f, by), ImVec2(bw, bh), true, false,
                                     BbUiSfx::Sound::Cancel);
    ImGui::PopFont();
    ImGui::PushFont(MenuArt::Font(), 18.0f);
    const char* line = lobby.notice[0]
                           ? lobby.notice
                           : T("Friends are kept on the server with your account. Type with the keyboard to search.",
                               "Друзья хранятся на сервере вместе с аккаунтом. Для поиска печатайте на клавиатуре.");
    ts = ImGui::CalcTextSize(line);
    draw->AddText(ImVec2(win.x + (size.x - ts.x) * 0.5f, by + bh + S(20.0f)),
                  lobby.notice[0] ? ImU32(IM_COL32(220, 150, 110, 255)) : Plain(0.8f), line);
    const Keys::Hint keys[] = {{"Dpad", "Arrows", T("Move", "Выбор")},
                               {"Cross", "Enter", T("Choose", "Нажать")},
                               {"Circle", "Esc", T("Back", "Назад")}};
    Keys::Guide(draw, keys, win.x + S(36.0f), win.x + size.x - S(36.0f),
                win.y + size.y - S(BbKeyGuide::BottomClearance));
    ImGui::PopFont();
    if (back || pressed_back) {
        if (back && !pressed_back) {
            BbUiSfx::Play(BbUiSfx::Sound::Cancel);
        }
        friends.open = false;
        friends.typing = false;
        focus.fresh = true;
    }
}

void Screen() {
    const GreyAccent grey; // Kaniel 2026-10-18: the souls counter's grey, not gold
    const auto pressed_any = [](std::initializer_list<ImGuiKey> keys) {
        for (const ImGuiKey key : keys) {
            if (ImGui::IsKeyPressed(key, true)) {
                return true;
            }
        }
        return false;
    };
    // Kaniel 2026-10-29: the d-pad and the arrows follow the buttons' grid (BbMenuFocus), Tab the
    // order they are drawn in.
    using BbMenuFocus::Dir;
    focus.move = pressed_any({ImGuiKey_UpArrow, ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadLStickUp})       ? Dir::Up
                 : pressed_any({ImGuiKey_DownArrow, ImGuiKey_GamepadDpadDown, ImGuiKey_GamepadLStickDown}) ? Dir::Down
                 : pressed_any({ImGuiKey_LeftArrow, ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadLStickLeft}) ? Dir::Left
                 : pressed_any({ImGuiKey_RightArrow, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadLStickRight})
                     ? Dir::Right
                 : pressed_any({ImGuiKey_Tab}) ? Dir::Next
                                               : Dir::None;
    if (focus.move != Dir::None) {
        focus.mouse_active = false;
    } else if (ImGui::GetIO().MouseDelta.x != 0.0f || ImGui::GetIO().MouseDelta.y != 0.0f ||
               ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        focus.mouse_active = true;
    }
    focus.activate = ImGui::IsKeyPressed(ImGuiKey_Enter, false) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter, false) ||
                     ImGui::IsKeyPressed(ImGuiKey_Space, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false);
    focus.items = 0;
    focus.ids.clear();
    focus.rects.clear();
    focus.pointed = -1;
    PollAsk();
    // Amanises 2026-10-25: while the friends page's search box has the keyboard, the keys type.
    const bool typing = asking != Ask::None || (friends.open ? friends.typing : friends.online_typing);
    if (typing) {
        focus.move = Dir::None; // the pad's other buttons stay with the text entry
        focus.activate = false;
    }
    // Kaniel 2026-10-16: opened from the game's System menu (lobby.menu), Circle, Escape or RMB closes
    // it, as the game's own pages close (subpages take them first: back to the team).
    if (lobby.menu && !typing && !friends.open && !settings.open && !duel_setup.open && !picker.open &&
        (ImGui::IsKeyPressed(ImGuiKey_Escape, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
         ImGui::IsMouseClicked(ImGuiMouseButton_Right))) {
        bbcoop_team_menu(0);
    }
    // Over the game the world stays in sight behind it, darkened as under the game's menus.
    const bool over_game = lobby.menu && lobby.playing;

    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImDrawList* back = ImGui::GetBackgroundDrawList();
    if (over_game) {
        back->AddRectFilled(ImVec2(0, 0), display, IM_COL32(0, 0, 0, 170));
        MenuArt::Vignette(back, ImVec2(0, 0), display, 0.85f);
    } else {
        back->AddRectFilled(ImVec2(0, 0), display, IM_COL32(0, 0, 0, 255));
        if (MenuArt::Cover(back, MenuArt::Title, ImVec2(0, 0), display, 0.55f)) {
            MenuArt::Vignette(back, ImVec2(0, 0), display, 0.85f);
        }
    }
    // Kaniel 2026-10-17: the screen is the whole screen (the menus' wall edge to edge, as the game's
    // own pages), its content in the middle, as wide as reads well.
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(display, ImGuiCond_Always);
    const bool wall = MenuArt::Has(MenuArt::Wall);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, wall ? ImVec4(0, 0, 0, 0) : ImVec4(0.035f, 0.032f, 0.028f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::Begin("##bbport_team", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    if (wall) {
        MenuArt::Cover(draw, MenuArt::Wall, ImVec2(0, 0), display, 1.0f);
        MenuArt::Vignette(draw, ImVec2(0, 0), display, 0.75f);
    }
    // The sizes the narrow-window scale is made from (BbPartyLayout::TeamScreenScale).
    using BbPartyLayout::TeamWindowInset;
    const ImVec2 size(std::min(S(BbPartyLayout::TeamWindowWidth), display.x - S(BbPartyLayout::TeamWindowMargin)),
                      display.y - S(40.0f));
    const ImVec2 win((display.x - size.x) * 0.5f, (display.y - size.y) * 0.5f);
    const float x0 = win.x + S(TeamWindowInset), x1 = win.x + size.x - S(TeamWindowInset);
    Divider(draw, x0, x1, win.y + S(14.0f));
    Divider(draw, x0, x1, win.y + size.y - S(14.0f));
    if (bbcoop_team_world_list_asked() && CanPickWorld()) {
        OpenWorldPicker();
    }
    if (picker.open && !CanPickWorld()) {
        picker.open = false; // the team began, or its leader is another now
    }
    if (picker.open) {
        DrawWorldPicker(draw, win, size);
        focus.fresh = true; // back on the team screen: the focus goes to Begin again
        ImGui::End();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        return;
    }
    if (duel_setup.open) {
        settings.open = false;
        DrawDuelSetup(draw, win, size);
        SettleFocus();
        ImGui::End();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        return;
    }
    if (friends.open) {
        settings.open = false;
        DrawFriends(draw, win, size);
        SettleFocus();
        ImGui::End();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        return;
    }
    if (settings.open) {
        DrawSettings(draw, win, size);
        SettleFocus();
        ImGui::End();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        return;
    }

    // Kaniel 2026-10-29: the team settings behind a button in the top right corner (Triangle too).
    {
        const float side = S(58.0f);
        if (SettingsButton(draw, ImVec2(x1 - side, win.y + S(30.0f)), side) ||
            (!typing && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false))) {
            OpenSettings();
        }
    }
    // Title and the team's state.
    ImGui::PushFont(MenuArt::Font(), 40.0f);
    const char* title = T("The Hunt Together", "Совместная охота");
    ImVec2 ts = ImGui::CalcTextSize(title);
    draw->AddText(ImVec2(win.x + (size.x - ts.x) * 0.5f, win.y + S(30.0f)), Bright(), title);
    ImGui::PopFont();
    if (MenuArt::Has(MenuArt::HeaderOrnament)) {
        const ImVec2 o = MenuArt::SizeOf(MenuArt::HeaderOrnament);
        const float ow = S(o.x * 0.9f), oh = ow * o.y / o.x, mid = win.x + size.x * 0.5f;
        MenuArt::Draw(draw, MenuArt::HeaderOrnament, ImVec2(mid - ow * 0.5f, win.y + S(70.0f)),
                      ImVec2(mid + ow * 0.5f, win.y + S(70.0f) + oh), 0.8f);
    }
    ImGui::PushFont(MenuArt::Font(), 20.0f);
    std::string status;
    // Players' reports (Discord, 1.0.0 to 1.3.x): with the server out of reach this line said
    // "Reaching..." for ever (and the game "not signed in to PlayStation Network"). The reason
    // the sign-in failed, with the server's address, and under it what to check.
    BbGameMenu::SignInWords sign_in;
    const bool sign_in_failed = !lobby.signed_in && BbGameMenu::SignInNotice(sign_in, false);
    // A server's refusal is the notice line's already (at the bottom): up here only what to check,
    // not "Reaching..." for ever.
    const bool reason_below = sign_in_failed && lobby.notice[0];
    const bool has_copy_code = lobby.signed_in && lobby.in_team && lobby.leader && lobby.code[0] != '\0';
    if (sign_in_failed && !reason_below) {
        status = sign_in.what;
    } else if (reason_below) {
        status.clear();
    } else if (!lobby.signed_in) {
        status = T("Reaching the co-op server...", "Подключение к кооп-серверу...");
    } else if (!lobby.in_team) {
        status = T("Not in a team: create one or accept an invitation",
                   "Не в команде: создайте её или примите приглашение");
    } else {
        status = std::string(lobby.members[0].name) + T("'s team", " — команда") + "   " +
                 std::to_string(lobby.member_count) + T(" of ", " из ") + std::to_string(lobby.team_size);
    }
    ts = ImGui::CalcTextSize(status.c_str());
    const float status_y = win.y + S(MenuArt::Has(MenuArt::HeaderOrnament) ? 102.0f : 84.0f);
    if (has_copy_code) {
        const std::string code_lbl = std::string(T("Team code", "Код команды")) + ": " + lobby.code +
                                     T("  [Copy]", "  [Копировать]");
        const ImVec2 cs = ImGui::CalcTextSize(code_lbl.c_str());
        const float pad_x = S(12.0f), pad_y = S(3.0f), gap_c = S(18.0f);
        const float pill_w = cs.x + pad_x * 2.0f, pill_h = cs.y + pad_y * 2.0f;
        const float total_w = ts.x + gap_c + pill_w;
        const float sx = win.x + (size.x - total_w) * 0.5f;
        draw->AddText(ImVec2(sx, status_y), Gold(0.85f), status.c_str());
        const ImVec2 p0(sx + ts.x + gap_c, status_y - pad_y);
        const ImVec2 p1(p0.x + pill_w, p0.y + pill_h);
        ImGui::SetCursorScreenPos(p0);
        const bool copy_clicked = ImGui::InvisibleButton("##copy_team_code", ImVec2(pill_w, pill_h));
        const bool copy_hover = ImGui::IsItemHovered();
        draw->AddRectFilled(p0, p1, copy_hover ? Gold(0.24f) : Gold(0.11f), S(3.0f));
        draw->AddRect(p0, p1, copy_hover ? Gold(0.95f) : Gold(0.55f), S(3.0f), 0, S(1.2f));
        draw->AddText(ImVec2(p0.x + pad_x, status_y), copy_hover ? Bright() : Gold(0.95f), code_lbl.c_str());
        if (copy_clicked) {
            SDL_SetClipboardText(lobby.code);
            BbUiSfx::Play(BbUiSfx::Sound::Select);
            char msg[96];
            std::snprintf(msg, sizeof(msg), T("Team code copied: %s", "Код команды скопирован: %s"), lobby.code);
            BbOverlay::ShowToast(msg);
        }
    } else {
        draw->AddText(ImVec2(win.x + (size.x - ts.x) * 0.5f, status_y),
                      sign_in_failed ? ImU32(IM_COL32(220, 150, 110, 255)) : Gold(0.85f), status.c_str());
    }
    ImGui::PopFont();
    if (sign_in_failed) {
        // The longest languages' line (Italian, Spanish: 145 letters) on a narrow window (4:3):
        // smaller, never wider than the window.
        ImGui::PushFont(MenuArt::Font(), 17.0f);
        ImVec2 cs = ImGui::CalcTextSize(sign_in.check.c_str());
        if (const float room = size.x - S(48.0f); cs.x > room && cs.x > 0.0f) {
            ImGui::PopFont();
            ImGui::PushFont(MenuArt::Font(), 17.0f * room / cs.x);
            cs = ImGui::CalcTextSize(sign_in.check.c_str());
        }
        draw->AddText(ImVec2(win.x + (size.x - cs.x) * 0.5f, status_y + (reason_below ? 0.0f : S(24.0f))),
                      Plain(0.8f), sign_in.check.c_str());
        ImGui::PopFont();
    }

    // The five places (four before teams of five).
    const float card_w = S(BbPartyLayout::TeamCardWidth), card_h = S(270.0f), gap = S(BbPartyLayout::TeamGap);
    const float cards_x = win.x + (size.x - (BBCOOP_LOBBY_TEAM * card_w + (BBCOOP_LOBBY_TEAM - 1) * gap)) * 0.5f,
                header_y = win.y + S(MenuArt::Has(MenuArt::HeaderOrnament) ? 140.0f : 128.0f);
    // Full screen: the cards and the two lists (five rows) as one block, in the middle of the room
    // between the title and the buttons.
    const float block_h = card_h + S(30.0f) + S(50.0f) + 5 * S(42.0f);
    const float room = (win.y + size.y - S(166.0f) - S(30.0f)) - header_y;
    const float cards_y = header_y + std::max(0.0f, (room - block_h) * 0.5f);
    for (int i = 0; i < BBCOOP_LOBBY_TEAM; ++i) {
        const bool taken = lobby.in_team && i < lobby.member_count;
        Card(draw, ImVec2(cards_x + i * (card_w + gap), cards_y), ImVec2(card_w, card_h),
             taken ? &lobby.members[i] : nullptr, taken && i == 0, i);
    }
    // Kaniel 2026-10-16: the leader removes a member from the team (the server's word: that
    // member's game leaves the hunt where it stands and plays on alone).
    if (lobby.leader) {
        ImGui::PushFont(MenuArt::Font(), 19.0f);
        const ImVec2 remove_size(S(170.0f), S(38.0f));
        for (int i = 1; i < lobby.member_count && i < BBCOOP_LOBBY_TEAM; ++i) {
            const bbcoop_lobby_entry& m = lobby.members[i];
            const std::string id = std::string("remove") + m.id;
            const ImVec2 at(cards_x + i * (card_w + gap) + (card_w - remove_size.x) * 0.5f,
                            cards_y + card_h - remove_size.y - S(12.0f));
            if (Button(draw, id.c_str(), T("Remove", "Исключить"), at, remove_size, true, false,
                       BbUiSfx::Sound::BellCancel)) {
                bbcoop_lobby_request(BBCOOP_TEAM_REMOVE, m.id);
            }
        }
        ImGui::PopFont();
    }

    // The players online (invite) and the invitations.
    const float lists_y = cards_y + card_h + S(30.0f);
    const float list_w = (size.x - S(72.0f) - gap) * 0.5f;
    const float left_x = win.x + S(36.0f), right_x = left_x + list_w + gap;
    ImGui::PushFont(MenuArt::Font(), 22.0f);
    draw->AddText(ImVec2(left_x, lists_y), Gold(), T("Hunters online", "Охотники в сети"));
    // Amanises 2026-10-25: a player in no team sees the open teams there too.
    draw->AddText(ImVec2(right_x, lists_y), Gold(),
                  lobby.in_team ? T("Invitations", "Приглашения")
                                : T("Invitations and open teams", "Приглашения и открытые команды"));
    ImGui::PopFont();
    ListRule(draw, left_x, left_x + list_w, lists_y + S(36.0f));
    ListRule(draw, right_x, right_x + list_w, lists_y + S(36.0f));
    ImGui::PushFont(MenuArt::Font(), 19.0f);
    const float row_h = S(42.0f), button_w = S(130.0f);
    {
        // Beside the lists' titles: a friend not listed, by its name (into this team) or by the
        // team's code (into its team); the leader makes a new code (the old one joins no more).
        const ImVec2 ask_size(S(220.0f), S(36.0f));
        const float ask_y = lists_y - S(4.0f);
        if (Button(draw, "byname", T("Invite by name", "Пригласить по имени"),
                   ImVec2(left_x + list_w - ask_size.x, ask_y), ask_size,
                   lobby.in_team && lobby.member_count < BBCOOP_LOBBY_TEAM && asking == Ask::None)) {
            BeginAsk(Ask::Name);
        }
        if (lobby.in_team && lobby.leader) {
            if (Button(draw, "newcode", T("New code", "Новый код"), ImVec2(right_x + list_w - ask_size.x, ask_y),
                       ask_size)) {
                bbcoop_lobby_request(BBCOOP_TEAM_NEW_CODE, "");
            }
        } else if (Button(draw, "bycode", T("Join by code", "Вступить по коду"),
                          ImVec2(right_x + list_w - ask_size.x, ask_y), ask_size,
                          lobby.signed_in && !lobby.in_team && asking == Ask::None)) {
            BeginAsk(Ask::Code);
        }
        // Amanises 2026-10-25: the friends page, before "Invite by name" (requests waiting
        // counted on it).
        const std::string label = lobby.request_count > 0 ? std::string(T("Friends", "Друзья")) + " (" +
                                                                 std::to_string(lobby.request_count) + ")"
                                                           : std::string(T("Friends", "Друзья"));
        const ImVec2 fsize(S(170.0f), ask_size.y);
        if (Button(draw, "friends", label.c_str(),
                   ImVec2(left_x + list_w - ask_size.x - S(12.0f) - fsize.x, ask_y), fsize,
                   lobby.signed_in != 0 && asking == Ask::None, lobby.request_count > 0, BbUiSfx::Sound::Count)) {
            OpenFriends();
        }
    }
    // As many rows as fit above the world row and the buttons (5 on the old 900 px panel).
    const int rows = 5;
    float y = lists_y + S(50.0f);
    const bool can_invite = lobby.in_team && lobby.member_count < BBCOOP_LOBBY_TEAM;
    // Amanises 2026-10-25: a box over the list keeps only the names holding its text (any case); a
    // name nobody here has goes to the friends page's search of the whole server with Enter (a
    // public server lists only some of its players here).
    const float filter_h = S(36.0f);
    ImGui::SetCursorScreenPos(ImVec2(left_x - S(2.0f), y + (filter_h - ImGui::GetFrameHeight()) * 0.5f));
    ImGui::SetNextItemWidth(list_w + S(6.0f));
    ImGui::PushStyleColor(ImGuiCol_FrameBg, ImVec4(0.06f, 0.055f, 0.05f, 0.9f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(Gold(0.45f)));
    ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 1.0f);
    const bool filter_entered =
        ImGui::InputTextWithHint("##online_filter", T("Search hunters online", "Поиск охотников в сети"),
                                 friends.online_filter, sizeof(friends.online_filter),
                                 ImGuiInputTextFlags_EnterReturnsTrue);
    friends.online_typing = ImGui::IsItemActive();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor(2);
    y += filter_h + S(8.0f);
    const auto lower = [](const char* text) {
        std::string out(text ? text : "");
        for (char& c : out) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        return out;
    };
    const std::string wanted = lower(friends.online_filter);
    std::vector<int> shown;
    for (int i = 0; i < lobby.player_count; ++i) {
        if (wanted.empty() || lower(lobby.players[i].name).find(wanted) != std::string::npos) {
            shown.push_back(i);
        }
    }
    if (filter_entered && !wanted.empty() && shown.empty() && lobby.signed_in) {
        OpenFriends();
        std::snprintf(friends.query, sizeof(friends.query), "%s", friends.online_filter);
        bbcoop_lobby_request(BBCOOP_TEAM_SEARCH, friends.query);
    }
    if (lobby.player_count == 0) {
        draw->AddText(ImVec2(left_x, y + S(8.0f)), Dim(), T("Nobody else is online", "Больше никого нет в сети"));
    } else if (shown.empty()) {
        draw->AddText(ImVec2(left_x, y + S(8.0f)), Dim(),
                      Fit(T("Nobody here by that name: Enter searches the whole server",
                            "Здесь нет такого имени: Enter ищет по всему серверу"),
                          list_w - S(8.0f))
                          .c_str());
    }
    const int visible_online = std::max(1, rows - 1);
    const int max_online_scroll = std::max(0, static_cast<int>(shown.size()) - visible_online);
    if (const float wheel = ImGui::GetIO().MouseWheel; wheel != 0.0f && max_online_scroll > 0) {
        const ImVec2 mp = ImGui::GetIO().MousePos;
        if (mp.x >= left_x - S(8.0f) && mp.x <= left_x + list_w + S(8.0f) &&
            mp.y >= y - S(8.0f) && mp.y <= y + visible_online * row_h + S(8.0f)) {
            focus.online_scroll += wheel > 0.0f ? -1 : 1;
        }
    }
    focus.online_scroll = std::clamp(focus.online_scroll, 0, max_online_scroll);
    if (max_online_scroll > 0) {
        char sc_buf[32];
        std::snprintf(sc_buf, sizeof(sc_buf), "%d-%d / %d", focus.online_scroll + 1,
                      std::min<int>(static_cast<int>(shown.size()), focus.online_scroll + visible_online),
                      static_cast<int>(shown.size()));
        const ImVec2 scs = ImGui::CalcTextSize(sc_buf);
        draw->AddText(ImVec2(left_x + list_w - scs.x, lists_y + S(4.0f)), Dim(0.75f), sc_buf);
    }
    for (int n = focus.online_scroll;
         n < static_cast<int>(shown.size()) && n < focus.online_scroll + visible_online; ++n, y += row_h) {
        const bbcoop_lobby_entry& p = lobby.players[shown[static_cast<size_t>(n)]];
        MenuArt::Nine(draw, MenuArt::Row, ImVec2(left_x - S(6.0f), y - S(2.0f)),
                      ImVec2(left_x + list_w + S(4.0f), y + row_h - S(4.0f)), 10.0f, S(6.0f), 0.7f);
        // The state right-aligned before the buttons, the name in what is left. Amanises
        // 2026-10-25: another player can be asked from here (Add). 2026-10-26: every hunter with
        // its state and team; a friend's name in gold.
        const bool is_friend = p.relation == BBCOOP_FRIEND_YES;
        const float add_w = S(110.0f);
        const float state_end = left_x + list_w - button_w - add_w - S(24.0f);
        const std::string state = Fit(TeamStateText(p).c_str(), (state_end - left_x) * 0.6f);
        const float state_x = state_end - ImGui::CalcTextSize(state.c_str()).x;
        draw->AddText(ImVec2(left_x + S(8.0f), y + S(8.0f)), is_friend ? Gold() : Plain(),
                      Fit(p.name, state_x - left_x - S(24.0f)).c_str());
        draw->AddText(ImVec2(state_x, y + S(8.0f)), TeamStateColor(p), state.c_str());
        // A friend already: no button (the state says so).
        const char* add = p.relation == BBCOOP_FRIEND_SENT       ? T("Asked", "Отправлено")
                          : p.relation == BBCOOP_FRIEND_RECEIVED ? T("Accept", "Принять")
                                                                 : T("Add", "Добавить");
        const std::string add_id = std::string("befriend") + p.id;
        if (!is_friend &&
            Button(draw, add_id.c_str(), add, ImVec2(left_x + list_w - button_w - add_w - S(6.0f), y),
                   ImVec2(add_w, row_h - S(6.0f)),
                   p.relation == BBCOOP_FRIEND_NONE || p.relation == BBCOOP_FRIEND_RECEIVED)) {
            bbcoop_lobby_request(BBCOOP_TEAM_FRIEND_ADD, p.id);
        }
        const std::string id = std::string("invite") + p.id;
        if (Button(draw, id.c_str(), T("Invite", "Пригласить"), ImVec2(left_x + list_w - button_w, y),
                   ImVec2(button_w, row_h - S(6.0f)),
                   LobbyRows::MayInvite(can_invite, p.in_my_team != 0, p.team_leader))) {
            bbcoop_lobby_request(BBCOOP_TEAM_INVITE, p.id);
        }
    }
    y = lists_y + S(50.0f);
    // Kaniel 2026-11-01: quick match, a public server's way to find a team, first in the list of
    // teams to join; while the player's own team waits for hunters it says so, with Cancel.
    const bool quick_row = lobby.quick_match && (!lobby.in_team || lobby.quick_waiting);
    if (quick_row) {
        static double quick_pressed = -100.0;
        const bool searching = !lobby.in_team && ImGui::GetTime() - quick_pressed < 4.0;
        const std::string waiting =
            std::string(T("Quick match: waiting for hunters", "Быстрый подбор: ждём охотников")) + " " +
            std::to_string(lobby.member_count) + "/" + std::to_string(lobby.team_size);
        const char* text = lobby.in_team ? waiting.c_str()
                           : searching   ? T("Searching for a team…", "Ищем команду…")
                                         : T("Join an open team near your level, or open one",
                                             "Вступить в открытую команду вашего уровня или открыть свою");
        MenuArt::Nine(draw, MenuArt::Row, ImVec2(right_x - S(6.0f), y - S(2.0f)),
                      ImVec2(right_x + list_w + S(4.0f), y + row_h - S(4.0f)), 10.0f, S(6.0f), 0.7f);
        draw->AddText(ImVec2(right_x + S(8.0f), y + S(8.0f)), searching || lobby.in_team ? Gold() : Plain(),
                      Fit(text, list_w - button_w - S(32.0f)).c_str());
        const ImVec2 at(right_x + list_w - button_w, y), button(button_w, row_h - S(6.0f));
        if (lobby.in_team) {
            if (Button(draw, "quickcancel", T("Cancel", "Отмена"), at, button, true, false,
                       BbUiSfx::Sound::BellCancel)) {
                bbcoop_lobby_request(BBCOOP_TEAM_LEAVE, "");
            }
        } else if (Button(draw, "quickmatch", T("Quick match", "Быстрый подбор"), at, button,
                          lobby.signed_in != 0 && !searching, true, BbUiSfx::Sound::BellFriend)) {
            quick_pressed = ImGui::GetTime();
            bbcoop_lobby_request(BBCOOP_TEAM_QUICK_MATCH, "");
        }
        y += row_h;
    }
    // Amanises 2026-10-25, Discord parties: friends who pressed Ask to Join on this player's
    // Discord status (only a team's status offers it).
    bbcoop_lobby_entry discord_asks[4];
    const int discord_count = lobby.in_team ? bbcoop_discord_asks(discord_asks, 4) : 0;
    if (!quick_row && lobby.invite_count == 0 && lobby.ask_count == 0 && discord_count == 0 &&
        (lobby.in_team || lobby.open_count == 0)) {
        draw->AddText(ImVec2(right_x, y + S(8.0f)), Dim(), T("None", "Нет"));
    }
    const int rows_left = quick_row ? rows - 1 : rows;
    for (int i = 0; i < lobby.invite_count && i < rows_left; ++i, y += row_h) {
        const bbcoop_lobby_entry& inv = lobby.invites[i];
        const std::string text = std::string(inv.name) + T(" calls you to hunt", " зовёт на охоту");
        MenuArt::Nine(draw, MenuArt::Row, ImVec2(right_x - S(6.0f), y - S(2.0f)),
                      ImVec2(right_x + list_w + S(4.0f), y + row_h - S(4.0f)), 10.0f, S(6.0f), 0.7f);
        float text_x = right_x + S(8.0f);
        if (CoopArt::Has()) {
            CoopArt::Centred(draw, CoopArt::Piece::MarkInvite, ImVec2(text_x + S(14.0f), y + row_h * 0.5f - S(3.0f)),
                             S(26.0f), 0.95f);
            text_x += S(36.0f);
        }
        draw->AddText(ImVec2(text_x, y + S(8.0f)), Plain(),
                      Fit(text.c_str(), list_w - 2 * button_w - S(32.0f) - (text_x - right_x - S(8.0f))).c_str());
        const std::string accept = std::string("accept") + inv.id, decline = std::string("decline") + inv.id;
        if (Button(draw, accept.c_str(), T("Join", "Вступить"),
                   ImVec2(right_x + list_w - 2 * button_w - S(8.0f), y), ImVec2(button_w, row_h - S(6.0f)),
                   !lobby.in_team, true, BbUiSfx::Sound::Confirm)) {
            BbUiSfx::Play(BbUiSfx::Sound::BellFriend);
            if (lobby.playing) {
                bbcoop_team_join_hunt(inv.id); // in game: into the team and its hunt at once
            } else {
                bbcoop_lobby_request(BBCOOP_TEAM_ACCEPT, inv.id);
            }
        }
        if (Button(draw, decline.c_str(), T("Decline", "Отклонить"), ImVec2(right_x + list_w - button_w, y),
                   ImVec2(button_w, row_h - S(6.0f)), true, false, BbUiSfx::Sound::Cancel)) {
            bbcoop_lobby_request(BBCOOP_TEAM_DECLINE, inv.id);
        }
    }
    // Amanises 2026-10-25, open teams: under the invitations, the leader's asks to join (take
    // in or say no) and, for a player in no team, the open teams to ask.
    int right_rows = std::min(lobby.invite_count, rows_left) + (quick_row ? 1 : 0);
    for (int i = 0; i < lobby.ask_count && right_rows < rows; ++i, ++right_rows, y += row_h) {
        const bbcoop_lobby_entry& ask = lobby.asks[i];
        const std::string text = std::string(ask.name) + T(" asks to join", " просится в команду");
        MenuArt::Nine(draw, MenuArt::Row, ImVec2(right_x - S(6.0f), y - S(2.0f)),
                      ImVec2(right_x + list_w + S(4.0f), y + row_h - S(4.0f)), 10.0f, S(6.0f), 0.7f);
        draw->AddText(ImVec2(right_x + S(8.0f), y + S(8.0f)), Plain(),
                      Fit(text.c_str(), list_w - 2 * button_w - S(32.0f)).c_str());
        const std::string take = std::string("askok") + ask.id, refuse = std::string("askno") + ask.id;
        if (Button(draw, take.c_str(), T("Accept", "Принять"), ImVec2(right_x + list_w - 2 * button_w - S(8.0f), y),
                   ImVec2(button_w, row_h - S(6.0f)), lobby.member_count < lobby.team_size, true)) {
            bbcoop_lobby_request(BBCOOP_TEAM_ASK_ACCEPT, ask.id);
        }
        if (Button(draw, refuse.c_str(), T("Decline", "Отклонить"), ImVec2(right_x + list_w - button_w, y),
                   ImVec2(button_w, row_h - S(6.0f)))) {
            bbcoop_lobby_request(BBCOOP_TEAM_ASK_DECLINE, ask.id);
        }
    }
    for (int i = 0; i < discord_count && right_rows < rows; ++i, ++right_rows, y += row_h) {
        const bbcoop_lobby_entry& ask = discord_asks[i];
        const std::string text = std::string(ask.name) + T(" asks to join on Discord", " просится в команду в Discord");
        MenuArt::Nine(draw, MenuArt::Row, ImVec2(right_x - S(6.0f), y - S(2.0f)),
                      ImVec2(right_x + list_w + S(4.0f), y + row_h - S(4.0f)), 10.0f, S(6.0f), 0.7f);
        draw->AddText(ImVec2(right_x + S(8.0f), y + S(8.0f)), Plain(),
                      Fit(text.c_str(), list_w - 2 * button_w - S(32.0f)).c_str());
        const std::string take = std::string("dcok") + ask.id, refuse = std::string("dcno") + ask.id;
        if (Button(draw, take.c_str(), T("Accept", "Принять"), ImVec2(right_x + list_w - 2 * button_w - S(8.0f), y),
                   ImVec2(button_w, row_h - S(6.0f)), lobby.member_count < lobby.team_size, true)) {
            bbcoop_discord_answer(ask.id, 1);
        }
        if (Button(draw, refuse.c_str(), T("Decline", "Отклонить"), ImVec2(right_x + list_w - button_w, y),
                   ImVec2(button_w, row_h - S(6.0f)))) {
            bbcoop_discord_answer(ask.id, 0);
        }
    }
    if (!lobby.in_team) {
        const float ask_w = S(170.0f);
        for (int i = 0; i < lobby.open_count && right_rows < rows; ++i, ++right_rows, y += row_h) {
            const bbcoop_lobby_open& team = lobby.open_teams[i];
            const std::string count = std::to_string(team.members) + "/" + std::to_string(lobby.team_size);
            const char* state = team.started ? T("In the hunt", "На охоте") : "";
            MenuArt::Nine(draw, MenuArt::Row, ImVec2(right_x - S(6.0f), y - S(2.0f)),
                          ImVec2(right_x + list_w + S(4.0f), y + row_h - S(4.0f)), 10.0f, S(6.0f), 0.7f);
            const float count_x = right_x + list_w - ask_w - S(18.0f) - ImGui::CalcTextSize(count.c_str()).x;
            const float state_x = count_x - (state[0] ? ImGui::CalcTextSize(state).x + S(14.0f) : 0.0f);
            const std::string name = std::string(team.name) + T("'s team", " — команда");
            draw->AddText(ImVec2(right_x + S(8.0f), y + S(8.0f)), Plain(),
                          Fit(name.c_str(), state_x - right_x - S(20.0f)).c_str());
            if (state[0]) {
                draw->AddText(ImVec2(state_x, y + S(8.0f)), Dim(), state);
            }
            draw->AddText(ImVec2(count_x, y + S(8.0f)), Gold(), count.c_str());
            const std::string id = std::string("askjoin") + team.id;
            // An open team is joined at once; one that asks waits on its leader.
            const char* label = team.open    ? T("Join", "Вступить")
                                : team.asked ? T("Asked", "Отправлено")
                                             : T("Ask to join", "Попроситься");
            if (Button(draw, id.c_str(), label, ImVec2(right_x + list_w - ask_w, y), ImVec2(ask_w, row_h - S(6.0f)),
                       true, !team.asked)) {
                bbcoop_lobby_request(team.asked && !team.open ? BBCOOP_TEAM_ASK_CANCEL : BBCOOP_TEAM_ASK_JOIN,
                                     team.id);
            }
        }
    }
    ImGui::PopFont();

    // The buttons: the team, Begin the hunt, the world.
    ImGui::PushFont(MenuArt::Font(), 24.0f);
    const float bw = S(BbPartyLayout::TeamButtonWidth), bh = S(54.0f);
    // Kaniel 2026-10-19: high enough for the line under them and the key guide over the ornament.
    const float by = win.y + size.y - S(180.0f);
    // Kaniel 2026-10-25: over the game a fourth, the team's duel. Kaniel 2026-10-29: the death mode,
    // how the team is joined and invaders went to the team settings (SettingsPage).
    const int buttons = lobby.menu ? 4 : 3;
    float bx = win.x + (size.x - (buttons * bw + (buttons - 1) * gap)) * 0.5f;
    // The leader hosts the hunt: it leaves only once it is alone in it (its game leaving would
    // end the others' session).
    const bool leader_hosts = lobby.leader && lobby.in_hunt && lobby.member_count > 1;
    if (!lobby.in_team) {
        if (Button(draw, "create", T("Create a team", "Создать команду"), ImVec2(bx, by), ImVec2(bw, bh),
                   lobby.signed_in != 0, false, BbUiSfx::Sound::BellHost)) {
            bbcoop_lobby_request(BBCOOP_TEAM_CREATE, "");
        }
    } else if (Button(draw, "leave", T("Leave the team", "Покинуть команду"), ImVec2(bx, by), ImVec2(bw, bh),
                      !leader_hosts, false, BbUiSfx::Sound::BellCancel)) {
        bbcoop_lobby_request(BBCOOP_TEAM_LEAVE, "");
    }
    bx += bw + gap;
    if (lobby.menu) {
        // Kaniel 2026-10-16, the team menu in game: join the hunt from here (this save, where it
        // stands), and close back to the game's menu.
        if (focus.fresh) {
            focus.fresh = false;
            focus.id = lobby.playing && lobby.in_team && !lobby.in_hunt ? "hunt" : "close";
        }
        // Invasions: a player in no team invades another team's world from here instead (a red
        // phantom), and leaves the search or the invasion the same way.
        bbcoop_invasion invasion{};
        const bool invading = bbcoop_invasion_view(&invasion) != 0 && invasion.role == BBCOOP_INVASION_INVADER &&
                              invasion.phase != BBCOOP_INVASION_ENDED;
        if (!lobby.in_team && lobby.playing) {
            const char* invade =
                invading ? T("Leave the invasion", "Покинуть вторжение") : T("Invade a hunt", "Вторгнуться в охоту");
            if (Button(draw, "invade", invade, ImVec2(bx, by), ImVec2(bw, bh), lobby.signed_in != 0, false,
                       invading ? BbUiSfx::Sound::BellCancel : BbUiSfx::Sound::InvasionOmen)) {
                bbcoop_invade(invading ? 0 : 1);
            }
        } else {
            const char* hunt = lobby.in_hunt ? T("In the hunt", "На охоте") : T("Join the hunt", "Вступить в охоту");
            if (Button(draw, "hunt", hunt, ImVec2(bx, by), ImVec2(bw, bh),
                       lobby.playing && lobby.in_team && !lobby.in_hunt, true, BbUiSfx::Sound::Confirm)) {
                BbUiSfx::Play(BbUiSfx::Sound::BellHost);
                bbcoop_team_join_hunt("");
            }
        }
        bx += bw + gap;
        // Kaniel 2026-10-25: a duel with the team members here (they answer in the world), or the
        // end of the one this player is in. Either goes back to the game.
        bbcoop_duel duel{};
        bbcoop_duel_view(&duel);
        if (duel.may_cancel) {
            if (Button(draw, "duel", T("End the duel", "Завершить дуэль"), ImVec2(bx, by), ImVec2(bw, bh), true,
                       false, BbUiSfx::Sound::BellCancel)) {
                bbcoop_duel_cancel();
                bbcoop_team_menu(0);
            }
        } else if (Button(draw, "duel", T("Duel", "Дуэль"), ImVec2(bx, by), ImVec2(bw, bh),
                          duel.may_propose != 0, false, BbUiSfx::Sound::Count)) {
            OpenDuelSetup(); // Amanises 2026-10-29: free for all or teams first
        }
        bx += bw + gap;
        if (Button(draw, "close", T("Close", "Закрыть"), ImVec2(bx, by), ImVec2(bw, bh), true, false,
                   BbUiSfx::Sound::Count)) {
            bbcoop_team_menu(0);
        }
        ImGui::PopFont();
        MenuHint(draw, win, size, by + bh + S(20.0f), leader_hosts);
        SettleFocus();
        ImGui::End();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor();
        return;
    }
    // Kaniel 2026-10-20: no Ready to press (a member's screen says it is ready by itself) and no
    // Play alone (alone is a team of one). The leader begins as soon as the members are in: one
    // still choosing goes in once its screen is up. In no team (the server out of reach too)
    // Begin plays this save alone.
    bool everyone_in = lobby.started != 0;
    if (!everyone_in) {
        everyone_in = true;
        for (int i = 0; i < lobby.member_count; ++i) {
            const bbcoop_lobby_entry& m = lobby.members[i];
            if (std::strcmp(m.id, lobby.me) != 0 && (!m.ready || m.state == BBCOOP_LOBBY_OFFLINE)) {
                everyone_in = false;
            }
        }
    }
    // Into a team (an invitation accepted): the focus goes to Begin.
    if (lobby.in_team && !focus.was_in_team) {
        focus.fresh = true;
    }
    focus.was_in_team = lobby.in_team != 0;
    if (focus.fresh && lobby.in_team) {
        focus.fresh = false;
        focus.id = "go";
    } else if (focus.id.empty()) {
        focus.id = "friends"; // in no team, as before the settings button came first
    }
    if (Button(draw, "go", T("Begin the hunt", "Начать охоту"), ImVec2(bx, by), ImVec2(bw, bh),
               !lobby.in_team || lobby.leader, true, BbUiSfx::Sound::Confirm)) {
        if (lobby.in_team) {
            BbUiSfx::Play(BbUiSfx::Sound::BellHost);
        }
        bbcoop_team_choose(lobby.in_team ? BBCOOP_TEAM_GO_START : BBCOOP_TEAM_GO_ALONE);
    }
    bx += bw + gap;
    ImGui::PopFont();
    // Kaniel 2026-10-17: the world the hunt plays, one of the server's (any team plays any of them,
    // each kept apart). Its leader (or a player in no team yet: the team it makes takes it) opens
    // the list to choose it; the others see which it is. Kaniel 2026-10-20: in the third button's
    // place, its name under what the button does (the date is in the list).
    if (lobby.in_team || lobby.signed_in) {
        const bbcoop_lobby_world* chosen =
            lobby.world >= 0 && lobby.world < lobby.world_count ? &lobby.worlds[lobby.world] : nullptr;
        const char* world = chosen && chosen->name[0] ? chosen->name : T("A new world", "Новый мир");
        const bool pick = CanPickWorld();
        const ImVec2 at(bx, by), end(bx + bw, by + bh);
        bool lit = false;
        if (pick) {
            if (Button(draw, "world", "", at, ImVec2(bw, bh), true, false, BbUiSfx::Sound::Count)) {
                OpenWorldPicker();
            }
            lit = focus.id == "world";
        } else if (!MenuArt::Nine(draw, MenuArt::Row, at, end, 12.0f, S(9.0f), 0.5f)) {
            draw->AddRect(at, end, Gold(0.15f), S(2.0f), 0, S(1.2f));
        }
        const float fit = bw - S(24.0f);
        ImGui::PushFont(MenuArt::Font(), 16.0f);
        const std::string caption =
            Fit(pick ? T("Choose a world", "Выбрать мир") : T("The world", "Мир"), fit);
        ImVec2 cs = ImGui::CalcTextSize(caption.c_str());
        draw->AddText(ImVec2(bx + (bw - cs.x) * 0.5f, by + S(6.0f)), Gold(pick ? 0.85f : 0.6f), caption.c_str());
        ImGui::PopFont();
        ImGui::PushFont(MenuArt::Font(), 21.0f);
        const std::string name = Fit(world, fit);
        cs = ImGui::CalcTextSize(name.c_str());
        draw->AddText(ImVec2(bx + (bw - cs.x) * 0.5f, by + S(26.0f)), lit ? Bright() : Plain(pick ? 1.0f : 0.8f),
                      name.c_str());
        ImGui::PopFont();
    }

    // The server's last refusal, the hint and the controls.
    ImGui::PushFont(MenuArt::Font(), 18.0f);
    const char* hint = lobby.leader && everyone_in
                           ? T("Everyone is in: begin the hunt together.", "Все на месте: начните охоту вместе.")
                       : lobby.leader ? T("Begin when you like: hunters still choosing join the hunt at once.",
                                          "Начинайте, когда захотите: кто ещё выбирает, сразу вступит в охоту.")
                       : lobby.in_team ? T("The leader begins the hunt; you join it at once.",
                                           "Лидер начинает охоту; вы сразу вступите в неё.")
                                       : T("Your character plays its own world alone.",
                                           "Ваш персонаж играет в своём мире один.");
    const char* line = lobby.notice[0] ? lobby.notice : hint;
    ts = ImGui::CalcTextSize(line);
    draw->AddText(ImVec2(win.x + (size.x - ts.x) * 0.5f, by + bh + S(20.0f)),
                  lobby.notice[0] ? ImU32(IM_COL32(220, 150, 110, 255)) : Plain(0.8f), line);
    ImGui::PopFont();
    {
        // As the game's own key guide: the buttons' icons, then what they do.
        ImGui::PushFont(MenuArt::Font(), 18.0f);
        // Kaniel 2026-10-29: the host rules went to the team settings (they ran into this line).
        const Keys::Hint keys[] = {{"Dpad", "Arrows", T("Move", "Выбор")},
                                   {"Cross", "Enter", T("Choose", "Нажать")},
                                   {"Triangle", "", T("Team settings", "Настройки команды")},
                                   {"L3+R3", "Insert", T("Settings", "Настройки")}};
        Keys::Guide(draw, keys, win.x + S(36.0f), win.x + size.x - S(36.0f),
                    win.y + size.y - S(BbKeyGuide::BottomClearance));
        ImGui::PopFont();
    }

    SettleFocus();
    ImGui::End();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

} // namespace Team

// Kaniel 2026-10-14: the team loading screen, as in League of Legends but in Bloodborne's colours:
// each hunter's name, its stage and a bar, over the whole screen until every member is in the
// team's session (bbcoop_team_load_view); the hunt opens for everyone at once.

namespace Joining {
bool open = false; // present thread: as Visible() read it last
bbcoop_team_load load{};

/// The drawn look (no game art): plain cards and bars.
void PlainScreen() {
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    draw->AddRectFilled(ImVec2(0, 0), display, IM_COL32(6, 5, 4, 255));
    const ImU32 gold = Ui::Gold();
    const ImU32 dim = IM_COL32(140, 128, 110, 255);
    ImFont* font = MenuArt::Font();
    const float unit = display.y / 40.0f;
    const auto centred = [&](const char* text, float size, float y, ImU32 colour) {
        const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
        draw->AddText(font, size, ImVec2((display.x - extent.x) * 0.5f, y), colour, text);
    };
    centred(Team::T("The Hunt Begins", "Охота начинается"), unit * 1.6f, display.y * 0.16f, gold);
    // The cards across the middle 16:9 part of a wider screen (21:9, 32:9), not its whole width.
    const float wide = std::min(display.x, display.y * 16.0f / 9.0f), side = (display.x - wide) * 0.5f;
    const float left = side + wide * 0.18f, right = side + wide * 0.82f;
    draw->AddLine(ImVec2(left, display.y * 0.24f), ImVec2(right, display.y * 0.24f), dim, 1.0f);
    const float card_w = (right - left) / BBCOOP_LOBBY_TEAM;
    const int count = std::clamp(load.count, 1, static_cast<int>(BBCOOP_LOBBY_TEAM));
    const float start = (display.x - card_w * count) * 0.5f;
    for (int i = 0; i < load.count && i < BBCOOP_LOBBY_TEAM; ++i) {
        const bbcoop_team_load_row& row = load.rows[i];
        const float x0 = start + card_w * i + unit * 0.5f, x1 = start + card_w * (i + 1) - unit * 0.5f;
        const float y0 = display.y * 0.30f, y1 = display.y * 0.72f;
        draw->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(20, 17, 14, 255), 2.0f);
        draw->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), row.self ? gold : dim, 2.0f, 0, row.self ? 2.0f : 1.0f);
        const ImVec2 name_size = font->CalcTextSizeA(unit * 1.1f, FLT_MAX, 0.0f, row.name);
        draw->AddText(font, unit * 1.1f, ImVec2((x0 + x1 - name_size.x) * 0.5f, y0 + (y1 - y0) * 0.45f), gold,
                      row.name);
        const float bx0 = x0 + unit, bx1 = x1 - unit, by = y0 + (y1 - y0) * 0.84f;
        draw->AddRectFilled(ImVec2(bx0, by), ImVec2(bx1, by + unit * 0.45f), IM_COL32(40, 34, 28, 255));
        draw->AddRectFilled(ImVec2(bx0, by),
                            ImVec2(bx0 + (bx1 - bx0) * std::clamp(row.percent, 0, 100) / 100.0f, by + unit * 0.45f),
                            row.stage == BBCOOP_LOAD_READY ? IM_COL32(150, 40, 30, 255) : gold);
    }
}

const char* StageText(int stage) {
    return stage == BBCOOP_LOAD_READY     ? Team::T("Ready", "Готов")
           : stage == BBCOOP_LOAD_JOINING ? Team::T("Joining the hunt", "Присоединяется")
           : stage == BBCOOP_LOAD_LOADING ? Team::T("Loading", "Загрузка")
                                          : Team::T("Waiting", "Ожидание");
}

/// Kaniel 2026-10-14: as the game's own loading screen (black, the Bloodborne word, the menus'
/// cards and font), each hunter's card with its rune, name, stage and the game's own HP bar as
/// its progress; it opens for all of them at once. Kaniel 2026-10-15: it covers the whole screen,
/// the input and the sound (bbcoop_sound_held) until every guest's character has spawned; no
/// more top bar once this game's own world is in.
void Screen() {
    const Ui::GreyAccent grey; // Kaniel 2026-10-18: the souls counter's grey, not gold
    if (!MenuArt::Has(MenuArt::Card)) {
        PlainScreen();
        return;
    }
    const ImVec2 display = ImGui::GetIO().DisplaySize;
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    draw->AddRectFilled(ImVec2(0, 0), display, IM_COL32(0, 0, 0, 255));
    // The menus' wall under it all, as the team screen has it (Kaniel 2026-10-17: the same
    // background as the party view; the co-op art's night city looked out of place); the Bloodborne
    // word above the cards.
    if (MenuArt::Cover(draw, MenuArt::Wall, ImVec2(0, 0), display, 1.0f)) {
        MenuArt::Vignette(draw, ImVec2(0, 0), display, 0.75f);
    }
    const float u = display.y / 1080.0f; // 1080p pixels
    ImFont* font = MenuArt::Font();
    const auto text = [&](const char* s, float size, ImVec2 at, ImU32 colour, float align) {
        const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, s);
        at.x = std::floor(at.x - extent.x * align);
        draw->AddText(font, size, ImVec2(at.x + 2.0f * u, at.y + 2.0f * u), IM_COL32(0, 0, 0, 200), s);
        draw->AddText(font, size, at, colour, s);
    };
    const float mid = display.x * 0.5f;
    if (MenuArt::Has(MenuArt::Logo)) {
        const ImVec2 logo = MenuArt::SizeOf(MenuArt::Logo);
        const float lw = 640.0f * u, lh = lw * logo.y / logo.x;
        MenuArt::Draw(draw, MenuArt::Logo, ImVec2(mid - lw * 0.5f, 120.0f * u), ImVec2(mid + lw * 0.5f, 120.0f * u + lh),
                      0.85f);
    }
    text(Team::T("The Hunt Begins", "Охота начинается"), 40.0f * u, ImVec2(mid, 290.0f * u),
         IM_COL32(222, 214, 196, 255), 0.5f);
    if (MenuArt::Has(MenuArt::HeaderOrnament)) {
        const ImVec2 o = MenuArt::SizeOf(MenuArt::HeaderOrnament);
        const float ow = 420.0f * u, oh = ow * o.y / o.x;
        MenuArt::Draw(draw, MenuArt::HeaderOrnament, ImVec2(mid - ow * 0.5f, 342.0f * u),
                      ImVec2(mid + ow * 0.5f, 342.0f * u + oh), 0.8f);
    }
    // The cards.
    const int count = std::clamp(load.count, 1, static_cast<int>(BBCOOP_LOBBY_TEAM));
    const float card_w = 300.0f * u, card_h = 420.0f * u, gap = 36.0f * u;
    // Kaniel 2026-10-18: more room between the title's scrollwork and the cards (420 before).
    const float x_start = mid - (card_w * count + gap * (count - 1)) * 0.5f, y0 = 480.0f * u;
    for (int i = 0; i < load.count && i < BBCOOP_LOBBY_TEAM; ++i) {
        const bbcoop_team_load_row& row = load.rows[i];
        const float x0 = x_start + i * (card_w + gap), x1 = x0 + card_w, cx = (x0 + x1) * 0.5f;
        const bool ready = row.stage == BBCOOP_LOAD_READY;
        Ui::HunterCard(draw, ImVec2(x0, y0), ImVec2(x1, y0 + card_h), row.self != 0);
        const float slot = 110.0f * u, sy = y0 + 40.0f * u;
        MenuArt::Draw(draw, ready ? MenuArt::SlotSelected : MenuArt::Slot, ImVec2(cx - slot * 0.5f, sy),
                      ImVec2(cx + slot * 0.5f, sy + slot));
        const float rune = slot * 0.58f;
        MenuArt::Rune(draw, i, ImVec2(cx - rune * 0.5f, sy + (slot - rune) * 0.5f),
                      ImVec2(cx + rune * 0.5f, sy + (slot + rune) * 0.5f), row.stage == BBCOOP_LOAD_WAITING ? 0.4f : 1.0f);
        if (ready && CoopArt::Has()) {
            CoopArt::Centred(draw, CoopArt::Piece::MarkReady, ImVec2(x1 - 34.0f * u, y0 + 34.0f * u), 38.0f * u,
                             0.95f);
        }
        text(row.name, 30.0f * u, ImVec2(cx, y0 + 180.0f * u), IM_COL32(222, 214, 196, 255), 0.5f);
        text(StageText(row.stage), 22.0f * u, ImVec2(cx, y0 + 228.0f * u),
             ready ? Ui::Gold() : IM_COL32(150, 142, 128, 255), 0.5f);
        // Progress on the game's own HP bar (red fill in its framed track).
        const float bar_w = card_w - 52.0f * u, bar_h = 17.0f * u, bx = cx - bar_w * 0.5f, by = y0 + 300.0f * u;
        const float fill = std::clamp(row.percent, 0, 100) / 100.0f;
        if (!Party::GameHpBar(draw, ImVec2(bx, by), bar_w, bar_h, fill, 1.0f)) {
            draw->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bar_w, by + bar_h), IM_COL32(40, 34, 28, 255));
            draw->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bar_w * fill, by + bar_h), IM_COL32(150, 40, 30, 255));
        }
        char percent[8];
        std::snprintf(percent, sizeof(percent), "%d%%", std::clamp(row.percent, 0, 100));
        text(percent, 22.0f * u, ImVec2(cx, by + 30.0f * u), IM_COL32(170, 160, 140, 255), 0.5f);
    }
    // The divider and the line under it.
    const ImVec2 d = MenuArt::SizeOf(MenuArt::Divider);
    if (d.x > 0.0f) {
        const float dw = 520.0f * u, dh = dw * d.y / d.x, dy = y0 + card_h + 50.0f * u;
        MenuArt::Draw(draw, MenuArt::Divider, ImVec2(mid - dw * 0.5f, dy), ImVec2(mid + dw * 0.5f, dy + dh), 0.8f);
    }
    text(Team::T("The hunt opens for everyone once all hunters are ready",
                 "Охота начнётся, когда все охотники будут готовы"),
         22.0f * u, ImVec2(mid, y0 + card_h + 100.0f * u), IM_COL32(150, 142, 128, 255), 0.5f);
}
} // namespace Joining

// Party death (bbcoop.h): the other members down the left side, under the game's own bars, after
// Elden Ring Nightreign's party list; whom an attack would revive; this player's own down in the
// middle of the screen. Drawn shapes in the menu's colours; the HP bars are the game's own, from
// the player's game files (bbport_game_art.h), with drawn ones when those can't be read. No art
// from either game is shipped.
namespace Party {

bbcoop_panel panel{}; // present thread: as Visible() read it last
bool shown = false;
BbPartyLayout::Rect game{}; // present thread: the game's frame on screen, as Render() got it
/// How far the game's HUD groups moved toward the frame's edges (another aspect ratio than 16:9):
/// the list and the supplies stay beside the player's bars.
BbPartyLayout::Shift shift{};

bool Read() {
    shown = bbcoop_party_panel(&panel) != 0;
    return shown;
}

// The game's gauge art (BbGameArt::LoadGaugeArt) as an ImGui texture, read once the panel first
// shows; null when the game's files don't have it.
ImTextureData* gauge = nullptr;
bool gauge_tried = false;

// The party icons as an ImGui texture (a row of BbPartyIcons::Size squares), made once; null if the
// embedded atlas does not decode (the plain shapes are drawn then).
ImTextureData* icons = nullptr;

void LoadIcons() {
    const auto atlas = BbPartyIcons::Decode(bb_party_icons, size_t(bb_party_icons_end - bb_party_icons));
    if (!atlas) {
        std::printf("Overlay: the party icons did not decode; drawing plain shapes\n");
        return;
    }
    icons = IM_NEW(ImTextureData)();
    icons->Create(ImTextureFormat_RGBA32, atlas->width, atlas->height);
    std::memcpy(icons->GetPixels(), atlas->rgba.data(), atlas->rgba.size());
    ImGui::RegisterUserTexture(icons);
}

void LoadGauge() {
    if (gauge_tried) {
        return;
    }
    gauge_tried = true;
    LoadIcons();
    std::vector<std::uint8_t> file = MenuArt::ReadGameFile("menu/common.tpf.dcx");
    if (file.empty()) {
        return;
    }
    const auto art = BbGameArt::LoadGaugeArt(file);
    if (!art) {
        std::printf("Overlay: the game's HP bar art was not found in common.tpf.dcx; drawing its own\n");
        return;
    }
    gauge = IM_NEW(ImTextureData)();
    gauge->Create(ImTextureFormat_RGBA32, art->width, art->height);
    std::memcpy(gauge->GetPixels(), art->rgba.data(), art->rgba.size());
    ImGui::RegisterUserTexture(gauge);
    std::printf("Overlay: party HP bars use the game's own art (%dx%d)\n", art->width,
                art->height);
}

/// A part of the gauge art drawn into [p0, p1] with explicit tint (supports SDR & HDR10 PQ).
void GaugePartTinted(ImDrawList* draw, ImVec2 p0, ImVec2 p1, float sx0, float sy0, float sx1,
                     float sy1, ImU32 tint) {
    const float w = float(gauge->Width), h = float(gauge->Height);
    draw->AddImage(gauge->GetTexRef(), p0, p1, ImVec2(sx0 / w, sy0 / h), ImVec2(sx1 / w, sy1 / h),
                   tint);
}

/// A part of the gauge art drawn into [p0, p1].
void GaugePart(ImDrawList* draw, ImVec2 p0, ImVec2 p1, float sx0, float sy0, float sx1, float sy1,
               float alpha) {
    GaugePartTinted(draw, p0, p1, sx0, sy0, sx1, sy1,
                    ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, alpha)));
}

bool GameHpBarTinted(ImDrawList* draw, ImVec2 b0, float width, float height, float fill,
                     ImU32 frame_tint, ImU32 fill_tint) {
    if (gauge == nullptr) {
        return false;
    }
    using BbGameArt::GaugeFill;
    using BbGameArt::GaugeFrame;
    using BbGameArt::GaugeFrameCap;
    const float s = height / float(GaugeFrame.y1 - GaugeFrame.y0), cap = GaugeFrameCap * s;
    const float x1 = b0.x + width, y1 = b0.y + height;
    const float fy0 = float(GaugeFrame.y0), fy1 = float(GaugeFrame.y1);
    GaugePartTinted(draw, b0, ImVec2(b0.x + cap, y1), float(GaugeFrame.x0), fy0,
                    float(GaugeFrame.x0 + GaugeFrameCap), fy1, frame_tint);
    GaugePartTinted(draw, ImVec2(b0.x + cap, b0.y), ImVec2(x1 - cap, y1),
                    float(GaugeFrame.x0 + GaugeFrameCap), fy0, float(GaugeFrame.x1 - GaugeFrameCap),
                    fy1, frame_tint);
    GaugePartTinted(draw, ImVec2(x1 - cap, b0.y), ImVec2(x1, y1),
                    float(GaugeFrame.x1 - GaugeFrameCap), fy0, float(GaugeFrame.x1), fy1,
                    frame_tint);
    // The fill sits inside the track as in the game's HUD: 6 px in from its left end, 4 from its
    // right, centred top to bottom.
    const float fill_h = float(GaugeFill.y1 - GaugeFill.y0) * s;
    const float left = b0.x + 6.0f * s, right = x1 - 4.0f * s;
    const float top = b0.y + (height - fill_h) * 0.5f;
    if (fill > 0.0f) {
        const float cut = std::clamp(fill, 0.0f, 1.0f);
        GaugePartTinted(draw, ImVec2(left, top), ImVec2(left + (right - left) * cut, top + fill_h),
                        float(GaugeFill.x0), float(GaugeFill.y0),
                        float(GaugeFill.x0) + float(GaugeFill.x1 - GaugeFill.x0) * cut,
                        float(GaugeFill.y1), fill_tint);
    }
    return true;
}

/// The game's HP bar at `b0`, `width` wide, `fill` of it red: its framed track (end caps kept,
/// the middle stretched) and the red fill cut where the HP ends, as the game's own bar shrinks.
/// False when the game's art is not loaded.
bool GameHpBar(ImDrawList* draw, ImVec2 b0, float width, float height, float fill, float alpha) {
    const ImU32 tint = ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, alpha));
    return GameHpBarTinted(draw, b0, width, height, fill, tint, tint);
}

ImU32 Rgba(float r, float g, float b, float a) {
    return ImGui::GetColorU32(ImVec4(r, g, b, a));
}

float Alpha(ImU32 color) {
    return float((color >> IM_COL32_A_SHIFT) & 0xFF) / 255.0f;
}

/// Text with a soft shadow (readable over bright scenes); `align` 0.5 centres it on `at`.
void Text(ImDrawList* draw, ImFont* font, float size, ImVec2 at, ImU32 color, const char* text,
          float align = 0.0f) {
    const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
    at.x = std::floor(at.x - extent.x * align);
    const float shadow = std::max(1.0f, size * 0.07f);
    draw->AddText(font, size, ImVec2(at.x + shadow, at.y + shadow),
                  Rgba(0, 0, 0, 0.8f * Alpha(color)), text);
    draw->AddText(font, size, at, color, text);
}

// The party palette, as the game's HUD: bone white, ash, iron and blood.
ImU32 Bone(float alpha = 1.0f) {
    return Rgba(0.86f, 0.84f, 0.78f, alpha);
}
ImU32 Blood(float alpha = 1.0f) {
    return Rgba(0.77f, 0.16f, 0.13f, alpha);
}
ImU32 Iron(float alpha = 1.0f) {
    return Rgba(0.23f, 0.21f, 0.20f, alpha);
}

/// One of the party icons, `size` square, centred on `centre`. False without the icons.
bool Icon(ImDrawList* draw, BbPartyIcons::Icon icon, ImVec2 centre, float size, float alpha) {
    if (icons == nullptr) {
        return false;
    }
    const float h = size * 0.5f;
    draw->AddImage(icons->GetTexRef(), ImVec2(centre.x - h, centre.y - h),
                   ImVec2(centre.x + h, centre.y + h), ImVec2(BbPartyIcons::U0(icon), 0.0f),
                   ImVec2(BbPartyIcons::U1(icon), 1.0f),
                   ImGui::GetColorU32(ImVec4(1.0f, 1.0f, 1.0f, alpha)));
    return true;
}

/// The red share of a ring (an icon's, in its 128 units), filling clockwise from the top.
void RingShare(ImDrawList* draw, ImVec2 centre, float size, BbPartyIcons::Ring ring, float share,
               float alpha) {
    if (share <= 0.0f) {
        return;
    }
    const float unit = size / float(BbPartyIcons::Size);
    const float top = -IM_PI * 0.5f;
    draw->PathArcTo(centre, ring.radius * unit, top, top + 2.0f * IM_PI * std::min(share, 1.0f),
                    64);
    draw->PathStroke(Blood(alpha), 0, ring.width * unit);
}

/// The revive ring: Bloodborne's metallic HUD ring + crimson progress arc and percentage in its middle.
void ReviveRing(ImDrawList* draw, ImVec2 centre, float radius, u32 landed, u32 needed,
                float alpha) {
    const float share = bbcoop_revive_share(landed, needed), size = radius * 2.0f;
    using GPiece = BbGrimoireArt::Piece;
    if (BbGrimoireArt::Has(GPiece::HudRingMetal)) {
        draw->AddCircleFilled(centre, radius * 0.90f, Rgba(0.03f, 0.02f, 0.02f, 0.84f * alpha), 48);
        if (BbGrimoireArt::Has(GPiece::CrimsonGlow)) {
            const float gr = radius * 1.15f;
            BbGrimoireArt::DrawPiece(draw, GPiece::CrimsonGlow, ImVec2(centre.x - gr, centre.y - gr),
                                     ImVec2(centre.x + gr, centre.y + gr), alpha * (0.35f + 0.45f * share));
        }
        const float mr = radius * 0.96f;
        BbGrimoireArt::DrawPiece(draw, GPiece::HudRingMetal, ImVec2(centre.x - mr, centre.y - mr),
                                 ImVec2(centre.x + mr, centre.y + mr), alpha * 0.92f);
        if (share > 0.0f) {
            const float top = -IM_PI * 0.5f;
            draw->PathArcTo(centre, radius * 0.82f, top, top + 2.0f * IM_PI * std::min(share, 1.0f), 64);
            draw->PathStroke(Blood(alpha), 0, std::max(2.0f, radius * 0.14f));
        }
    } else if (!Icon(draw, BbPartyIcons::Icon::ReviveRing, centre, size, alpha)) {
        draw->AddCircleFilled(centre, radius, Rgba(0.03f, 0.03f, 0.03f, 0.85f * alpha));
        draw->AddCircle(centre, radius * 0.75f, Iron(alpha), 0, radius * 0.19f);
        RingShare(draw, centre, size, BbPartyIcons::ReviveRing, share, alpha);
    } else {
        RingShare(draw, centre, size, BbPartyIcons::ReviveRing, share, alpha);
    }
    char text[8];
    std::snprintf(text, sizeof(text), "%d%%", int(std::lround(share * 100.0f)));
    const float font = radius * 0.42f;
    Text(draw, serif_font, font, ImVec2(centre.x, centre.y - font * 0.55f), Bone(alpha), text, 0.5f);
}

/// Revive progress as text: the share of the damage dealt.
int RevivePercent(u32 landed, u32 needed) {
    return int(std::lround(bbcoop_revive_share(landed, needed) * 100.0f));
}

// The pad inputs party death names (runtime_pad.c's order).
constexpr int InputCircle = 1, InputSquare = 2, InputL1 = 4, InputR1 = 5, InputR2 = 7, InputL3 = 8;

using Ui::Keys::IconSet;

/// The game's key guide icon of runtime_pad.c's `input` (the launcher's Xbox or keyboard one for
/// those players), when it was read from the game's files.
std::optional<MenuArt::Piece> InputIcon(int input) {
    const auto piece = MenuArt::KeyIcon(BbGameArt::KeyGuideTexture(input));
    return piece && MenuArt::Has(*piece) ? piece : std::nullopt;
}

/// The first of a binding text's entries ("Space, Return" -> "Space").
std::string FirstBinding(int input, int pad) {
    std::string text;
    if (pad) {
        int pa = -1;
        switch (input) {
        case InputCircle: pa = BbSettings::PadDodgeSprintCircle; break;
        case InputSquare: pa = BbSettings::PadItemSquare; break;
        case InputL1:     pa = BbSettings::PadTransformL1; break;
        case InputR1:     pa = BbSettings::PadAttackR1; break;
        case InputR2:     pa = BbSettings::PadStrongR2; break;
        case InputL3:     pa = BbSettings::PadJumpSortL3; break;
        default: break;
        }
        if (pa >= 0) text = BbSettings::GetPadBinding(pa);
    } else {
        int ka = -1;
        switch (input) {
        case InputCircle: ka = BbSettings::KeyDodge; break;
        case InputSquare: ka = BbSettings::KeyItemSquare; break;
        case InputL1:     ka = BbSettings::KeyTransformL1; break;
        case InputR1:     ka = BbSettings::KeyAttackR1; break;
        case InputR2:     ka = BbSettings::KeyStrongR2; break;
        case InputL3:     ka = BbSettings::KeyJumpL3; break;
        default: break;
        }
        if (ka >= 0) text = BbSettings::GetKeyBinding(ka);
    }
    const auto comma = text.find(',');
    if (comma != std::string::npos) text.resize(comma);
    while (!text.empty() && text.back() == ' ') text.pop_back();
    return text;
}

/// The button glyph for `input` with its left edge and middle at `at`, `height` tall: the icon set's
/// own (PlayStation shapes, Xbox letters, or the bound key on a key cap). Returns its width.
/// A shoulder button's or trigger's label in the player's icon set; null for any other button.
const char* ShoulderLabel(const std::string& pad) {
    if (pad.find("shoulder") == std::string::npos && pad.find("trigger") == std::string::npos) {
        return nullptr;
    }
    const bool right = pad.rfind("right", 0) == 0, trigger = pad.find("trigger") != std::string::npos;
    if (IconSet() == 's') {
        return right ? (trigger ? "ZR" : "R") : (trigger ? "ZL" : "L");
    }
    return IconSet() == 'x' ? (right ? (trigger ? "RT" : "RB") : (trigger ? "LT" : "LB"))
                            : (right ? (trigger ? "R2" : "R1") : (trigger ? "L2" : "L1"));
}

/// How wide ButtonGlyph draws `input` at `height`: a key or a shoulder button's label may be wider
/// than the round face buttons.
float ButtonGlyphWidth(int input, float height) {
    if (InputIcon(input)) {
        return height;
    }
    if (IconSet() == 'k') {
        const std::string key = FirstBinding(input, 0);
        const char* label = key.empty() ? "?" : key.c_str();
        return std::max(sans_font->CalcTextSizeA(height * 0.62f, FLT_MAX, 0.0f, label).x + height * 0.5f,
                        height);
    }
    const std::string pad = FirstBinding(input, 1);
    if (const char* label = ShoulderLabel(pad)) {
        return sans_font->CalcTextSizeA(height * 0.6f, FLT_MAX, 0.0f, label).x + height * 0.6f;
    }
    return height;
}

float ButtonGlyph(ImDrawList* draw, int input, ImVec2 at, float height, float alpha) {
    // Kaniel 2026-10-19: the game's own icon (the drawn one below only when it could not be read).
    if (const auto piece = InputIcon(input)) {
        MenuArt::Draw(draw, *piece, ImVec2(at.x, at.y - height * 0.5f), ImVec2(at.x + height, at.y + height * 0.5f),
                      alpha);
        return height;
    }
    const char set = IconSet();
    const float r = height * 0.5f;
    const ImU32 ink = Bone(alpha), ground = Rgba(0.05f, 0.04f, 0.04f, 0.85f * alpha);
    if (set == 'k') {
        const std::string key = FirstBinding(input, 0);
        const char* label = key.empty() ? "?" : key.c_str();
        const float size = height * 0.62f;
        const float w = std::max(sans_font->CalcTextSizeA(size, FLT_MAX, 0.0f, label).x + height * 0.5f,
                                 height);
        draw->AddRectFilled(ImVec2(at.x, at.y - r), ImVec2(at.x + w, at.y + r), ground, height * 0.18f);
        draw->AddRect(ImVec2(at.x, at.y - r), ImVec2(at.x + w, at.y + r), Bone(0.7f * alpha),
                      height * 0.18f, 0, std::max(1.0f, height * 0.06f));
        draw->AddText(sans_font, size, ImVec2(at.x + height * 0.25f, at.y - size * 0.55f),
                      ink, label);
        return w;
    }
    const std::string pad = FirstBinding(input, 1);
    const ImVec2 centre(at.x + r, at.y);
    if (const char* label = ShoulderLabel(pad)) {
        const float size = height * 0.6f;
        const float w = sans_font->CalcTextSizeA(size, FLT_MAX, 0.0f, label).x + height * 0.6f;
        draw->AddRectFilled(ImVec2(at.x, at.y - r), ImVec2(at.x + w, at.y + r), ground, r);
        draw->AddRect(ImVec2(at.x, at.y - r), ImVec2(at.x + w, at.y + r), Bone(0.7f * alpha), r, 0,
                      std::max(1.0f, height * 0.06f));
        draw->AddText(sans_font, size, ImVec2(at.x + height * 0.3f, at.y - size * 0.55f), ink, label);
        return w;
    }
    draw->AddCircleFilled(centre, r, ground);
    draw->AddCircle(centre, r, Bone(0.7f * alpha), 0, std::max(1.0f, height * 0.06f));
    const char face = pad == "a" ? 'a' : pad == "b" ? 'b' : pad == "x" ? 'x' : pad == "y" ? 'y' : 0;
    if (set == 'x' || face == 0) {
        const char label[2] = {face ? char(face - 'a' + 'A') : '?', 0};
        const float size = height * 0.7f;
        const float w = sans_font->CalcTextSizeA(size, FLT_MAX, 0.0f, label).x;
        draw->AddText(sans_font, size, ImVec2(centre.x - w * 0.5f, centre.y - size * 0.55f),
                      face == 'b' ? Blood(alpha) : ink, label);
        return height;
    }
    // PlayStation: Cross (a), Circle (b), Square (x), Triangle (y), in the game's white.
    const float s = r * 0.5f, line = std::max(1.5f, height * 0.09f);
    if (face == 'a') {
        draw->AddLine(ImVec2(centre.x - s, centre.y - s), ImVec2(centre.x + s, centre.y + s), ink, line);
        draw->AddLine(ImVec2(centre.x + s, centre.y - s), ImVec2(centre.x - s, centre.y + s), ink, line);
    } else if (face == 'b') {
        draw->AddCircle(centre, s, ink, 0, line);
    } else if (face == 'x') {
        draw->AddRect(ImVec2(centre.x - s * 0.9f, centre.y - s * 0.9f),
                      ImVec2(centre.x + s * 0.9f, centre.y + s * 0.9f), ink, 0.0f, 0, line);
    } else {
        draw->AddTriangle(ImVec2(centre.x, centre.y - s), ImVec2(centre.x + s, centre.y + s * 0.75f),
                          ImVec2(centre.x - s, centre.y + s * 0.75f), ink, line);
    }
    return height;
}

/// A line of words with a button glyph between `before` and `after`, centred on `mid`.
void TextWithGlyph(ImDrawList* draw, ImFont* font, float size, float mid, float y, ImU32 color,
                   const char* before, int input, const char* after) {
    const float gap = size * 0.35f, glyph_h = size * 1.25f;
    const float w0 = font->CalcTextSizeA(size, FLT_MAX, 0.0f, before).x;
    const float w1 = font->CalcTextSizeA(size, FLT_MAX, 0.0f, after).x;
    // The glyph's width depends on what it shows: measured by drawing it off screen first.
    ImDrawList scratch(ImGui::GetDrawListSharedData());
    scratch.AddDrawCmd();
    const float glyph_w = ButtonGlyph(&scratch, input, ImVec2(-10000.0f, -10000.0f), glyph_h, 0.0f);
    float x = mid - (w0 + gap + glyph_w + gap + w1) * 0.5f;
    Text(draw, font, size, ImVec2(x, y), color, before);
    x += w0 + gap;
    ButtonGlyph(draw, input, ImVec2(x, y + size * 0.55f), glyph_h, Alpha(color));
    x += glyph_w + gap;
    Text(draw, font, size, ImVec2(x, y), color, after);
}

void SupplyCounts(ImDrawList* draw, float right, float cy, float unit, uint32_t vials,
                  uint32_t bullets, float alpha);

void MemberList(ImDrawList* draw, float pulse) {
    using Ui::S;
    using Ui::T;
    const float x = BbPartyLayout::ListLeft(game, base_scale, shift), height = S(54.0f), gap = S(10.0f),
                bar = S(240.0f);
    float y = BbPartyLayout::ListTop(game, shift);
    char line[64];
    for (int i = 0; i < panel.member_count; ++i) {
        const bbcoop_panel_member& member = panel.members[i];
        const bool down = member.vital == BBCOOP_VITAL_DOWN;
        const bool dead = member.vital == BBCOOP_VITAL_DEAD || member.vital == BBCOOP_VITAL_SPECTATE;
        const float a = member.here ? 1.0f : 0.55f;
        const ImU32 clear = Rgba(0.0f, 0.0f, 0.0f, 0.0f);
        // A shade fading out to the right behind the row: red while down. No edge lines.
        const float mid_y = y + height * 0.5f;
        const ImU32 frame = down ? Rgba(0.46f, 0.04f, 0.06f, (0.55f + 0.20f * pulse) * a)
                                 : Rgba(0.03f, 0.03f, 0.03f, 0.62f * a);
        draw->AddRectFilledMultiColor(ImVec2(x + S(8.0f), y), ImVec2(x + S(330.0f), y + height),
                                      frame, clear, clear, frame);
        // Authentic Bloodborne HUD emblems decoded from common.tpf.dcx (zero custom SVG art):
        // crimson diamond skull while downed (+ revive progress arc), Messenger-on-Skull while dead,
        // Lit Lantern on another map, and FromSoftware Tricorne Hunter Cloak while alive.
        const ImVec2 icon(x + S(34.0f), mid_y);
        const float icon_size = S(46.0f);
        const float ih = icon_size * 0.5f;
        const ImVec2 ip0(icon.x - ih, icon.y - ih), ip1(icon.x + ih, icon.y + ih);
        using BbPartyIcons::Icon;
        using GPiece = BbGrimoireArt::Piece;
        if (down && BbGrimoireArt::Has(GPiece::HudBloodSkull)) {
            if (BbGrimoireArt::Has(GPiece::CrimsonGlow)) {
                const float gh = ih * 1.25f;
                BbGrimoireArt::DrawPiece(draw, GPiece::CrimsonGlow,
                                         ImVec2(icon.x - gh, icon.y - gh),
                                         ImVec2(icon.x + gh, icon.y + gh), a * (0.45f + 0.30f * pulse));
            }
            const float sh = ih * 0.88f;
            BbGrimoireArt::DrawPiece(draw, GPiece::HudBloodSkull,
                                     ImVec2(icon.x - sh * 0.93f, icon.y - sh),
                                     ImVec2(icon.x + sh * 0.93f, icon.y + sh), a);
            const float share = bbcoop_revive_share(member.landed, member.needed);
            if (share > 0.0f) {
                const float top = -IM_PI * 0.5f;
                draw->PathArcTo(icon, ih * 0.96f, top, top + 2.0f * IM_PI * std::min(share, 1.0f), 48);
                draw->PathStroke(Blood(a * (0.82f + 0.18f * pulse)), 0, S(2.8f));
            }
        } else if (dead && BbGrimoireArt::Has(GPiece::HudMsgSkull)) {
            if (BbGrimoireArt::Has(GPiece::SlotBg)) {
                BbGrimoireArt::DrawPiece(draw, GPiece::SlotBg, ip0, ip1, a * 0.80f);
            }
            const float pad = S(3.0f);
            BbGrimoireArt::DrawPiece(draw, GPiece::HudMsgSkull,
                                     ImVec2(ip0.x + pad, ip0.y + pad),
                                     ImVec2(ip1.x - pad, ip1.y - pad), a * 0.82f,
                                     IM_COL32(185, 180, 172, 255));
        } else if (!down && !dead && !member.here && BbGrimoireArt::Has(GPiece::IconLampLit)) {
            if (BbGrimoireArt::Has(GPiece::SlotBg)) {
                BbGrimoireArt::DrawPiece(draw, GPiece::SlotBg, ip0, ip1, a * 0.90f);
            }
            const float pad = S(3.0f);
            BbGrimoireArt::DrawPiece(draw, GPiece::IconLampLit,
                                     ImVec2(ip0.x + pad, ip0.y + pad),
                                     ImVec2(ip1.x - pad, ip1.y - pad), a);
        } else if (!down && !dead && member.here && BbGrimoireArt::Has(GPiece::HudHunterCloak)) {
            if (BbGrimoireArt::Has(GPiece::SlotBg)) {
                BbGrimoireArt::DrawPiece(draw, GPiece::SlotBg, ip0, ip1, a * 0.95f);
            }
            const float pad = S(3.0f);
            BbGrimoireArt::DrawPiece(draw, GPiece::HudHunterCloak,
                                     ImVec2(ip0.x + pad, ip0.y + pad),
                                     ImVec2(ip1.x - pad, ip1.y - pad), a);
            draw->AddRect(ip0, ip1, Rgba(0.68f, 0.65f, 0.58f, 0.38f * a), 0.0f, 0, S(1.0f));
        } else if (down && Party::Icon(draw, Icon::Downed, icon, icon_size, a)) {
            RingShare(draw, icon, icon_size, BbPartyIcons::DownedRing,
                      bbcoop_revive_share(member.landed, member.needed),
                      a * (0.80f + 0.20f * pulse));
        } else if (dead && Party::Icon(draw, Icon::Fallen, icon, icon_size, a)) {
        } else if (!down && !dead &&
                   Party::Icon(draw, member.here ? Icon::Hunter : Icon::Elsewhere, icon,
                               icon_size, a)) {
        } else if (down) {
            ReviveRing(draw, icon, S(21.0f), member.landed, member.needed,
                       a * (0.80f + 0.20f * pulse));
        } else if (dead) {
            const float r = S(7.0f);
            draw->AddLine(ImVec2(icon.x - r, icon.y - r), ImVec2(icon.x + r, icon.y + r),
                          Ui::Dim(a), S(2.0f));
            draw->AddLine(ImVec2(icon.x + r, icon.y - r), ImVec2(icon.x - r, icon.y + r),
                          Ui::Dim(a), S(2.0f));
        } else {
            const float r = S(7.0f);
            draw->AddQuadFilled(ImVec2(icon.x, icon.y - r), ImVec2(icon.x + r, icon.y),
                                ImVec2(icon.x, icon.y + r), ImVec2(icon.x - r, icon.y), Bone(a));
        }
        const float text_x = x + S(64.0f);
        const char* name = member.name[0] != '\0' ? member.name : T("Hunter", "Охотник");
        const ImU32 name_color = down   ? Rgba(1.0f, 0.86f, 0.82f, a)
                                 : dead ? Ui::Dim(a)
                                        : Rgba(0.95f, 0.94f, 0.92f, a);
        Text(draw, serif_font, S(21.0f), ImVec2(text_x, y + S(4.0f)), name_color, name);
        SupplyCounts(draw, text_x + bar, y + S(15.0f), base_scale, member.vials, member.bullets, a);
        if (!member.here) {
            const float name_w = serif_font->CalcTextSizeA(S(21.0f), FLT_MAX, 0.0f, name).x;
            Text(draw, sans_font, S(13.0f), ImVec2(text_x + name_w + S(10.0f), y + S(10.0f)),
                 Ui::Dim(0.95f), T("elsewhere", "в другом месте"));
        }
        const float status_y = y + S(33.0f);
        if (down) {
            std::snprintf(line, sizeof(line), "%s  %d%%", T("Down", "Повержен"),
                          RevivePercent(member.landed, member.needed));
            Text(draw, sans_font, S(14.0f), ImVec2(text_x, status_y - S(3.0f)),
                 Rgba(1.0f, 0.52f, 0.46f, a), line);
        } else if (dead) {
            Text(draw, sans_font, S(14.0f), ImVec2(text_x, status_y - S(3.0f)), Ui::Dim(a),
                 T("Dead", "Погиб"));
        } else if (const float fill =
                       member.hp_max > 0
                           ? std::clamp(float(member.hp) / float(member.hp_max), 0.0f, 1.0f)
                           : 0.0f;
                   !GameHpBar(draw, ImVec2(text_x, status_y - S(3.0f)), bar, S(13.0f), fill, a)) {
            // The game's art could not be read: HP red, the rest grey, framed in a thin line.
            const ImVec2 b0(text_x, status_y), b1(text_x + bar, status_y + S(7.0f));
            const float split = b0.x + bar * fill;
            draw->AddRectFilled(ImVec2(b0.x - S(1.0f), b0.y - S(1.0f)),
                                ImVec2(b1.x + S(1.0f), b1.y + S(1.0f)),
                                Rgba(0.0f, 0.0f, 0.0f, 0.75f * a));
            draw->AddRectFilledMultiColor(
                ImVec2(split, b0.y), b1, Rgba(0.36f, 0.36f, 0.38f, 0.8f * a),
                Rgba(0.30f, 0.30f, 0.32f, 0.8f * a), Rgba(0.22f, 0.22f, 0.24f, 0.8f * a),
                Rgba(0.26f, 0.26f, 0.28f, 0.8f * a));
            draw->AddRectFilledMultiColor(
                b0, ImVec2(split, b1.y), Rgba(0.50f, 0.07f, 0.06f, a), Rgba(0.80f, 0.20f, 0.14f, a),
                Rgba(0.60f, 0.10f, 0.08f, a), Rgba(0.38f, 0.04f, 0.04f, a));
            if (fill > 0.0f && fill < 1.0f) {
                draw->AddLine(ImVec2(split, b0.y), ImVec2(split, b1.y),
                              Rgba(1.0f, 0.86f, 0.80f, 0.9f * a), S(1.5f));
            }
            draw->AddRect(ImVec2(b0.x - S(1.0f), b0.y - S(1.0f)),
                          ImVec2(b1.x + S(1.0f), b1.y + S(1.0f)),
                          Rgba(0.80f, 0.80f, 0.84f, 0.45f * a), 0.0f, 0, S(1.0f));
        }
        y += height + gap;
    }
}

/// An attack now would revive someone: the prompt low in the middle, as the game's own prompts.
void RevivePrompt(ImDrawList* draw) {
    using Ui::S;
    using Ui::T;
    const bbcoop_panel_member& member = panel.members[panel.revive_target];
    char line[96];
    std::snprintf(line, sizeof(line), T("strike to revive %s  %d%%", "ударьте, чтобы поднять %s  %d%%"),
                  member.name[0] != '\0' ? member.name : T("Hunter", "Охотник"),
                  RevivePercent(member.landed, member.needed));
    const float size = S(21.0f), mid = game.x + game.w * 0.5f,
                y = BbPartyLayout::RevivePromptY(game);
    const float w = serif_font->CalcTextSizeA(size, FLT_MAX, 0.0f, line).x + S(220.0f);
    const ImU32 band = Rgba(0.0f, 0.0f, 0.0f, 0.62f), clear = Rgba(0.0f, 0.0f, 0.0f, 0.0f);
    draw->AddRectFilledMultiColor(ImVec2(mid - w * 0.5f, y - S(10.0f)), ImVec2(mid, y + S(38.0f)),
                                  clear, band, band, clear);
    draw->AddRectFilledMultiColor(ImVec2(mid, y - S(10.0f)), ImVec2(mid + w * 0.5f, y + S(38.0f)),
                                  band, clear, clear, band);
    Ui::Ornament(draw, mid - w * 0.5f, mid + w * 0.5f, y - S(10.0f));
    Ui::Ornament(draw, mid - w * 0.5f, mid + w * 0.5f, y + S(38.0f));
    // R1 / R2 as the player's own buttons, then the words; the strike icon before them.
    const float glyph_h = size * 1.15f, gap = size * 0.3f;
    ImDrawList scratch(ImGui::GetDrawListSharedData());
    scratch.AddDrawCmd();
    const float g1 = ButtonGlyph(&scratch, InputR1, ImVec2(-10000.0f, -10000.0f), glyph_h, 0.0f);
    const float g2 = ButtonGlyph(&scratch, InputR2, ImVec2(-10000.0f, -10000.0f), glyph_h, 0.0f);
    const float slash = serif_font->CalcTextSizeA(size, FLT_MAX, 0.0f, "/").x;
    const float words = serif_font->CalcTextSizeA(size, FLT_MAX, 0.0f, line).x;
    const float total = g1 + gap + slash + gap + g2 + gap * 2.0f + words;
    float x = mid - total * 0.5f;
    const float glyph_y = y + S(2.0f) + size * 0.55f;
    if (BbGrimoireArt::Has(BbGrimoireArt::Piece::HudWeaponStrike)) {
        const float sh = S(18.0f);
        const ImVec2 sc(x - S(28.0f), y + S(14.0f));
        BbGrimoireArt::DrawPiece(draw, BbGrimoireArt::Piece::HudWeaponStrike,
                                 ImVec2(sc.x - sh, sc.y - sh), ImVec2(sc.x + sh, sc.y + sh), 1.0f);
    } else {
        Icon(draw, BbPartyIcons::Icon::Strike, ImVec2(x - S(30.0f), y + S(14.0f)), S(40.0f), 1.0f);
    }
    x += ButtonGlyph(draw, InputR1, ImVec2(x, glyph_y), glyph_h, 1.0f) + gap;
    Text(draw, serif_font, size, ImVec2(x, y + S(2.0f)), Bone(), "/");
    x += slash + gap;
    x += ButtonGlyph(draw, InputR2, ImVec2(x, glyph_y), glyph_h, 1.0f) + gap * 2.0f;
    Text(draw, serif_font, size, ImVec2(x, y + S(2.0f)), Bone(), line);
}

/// The give-up hold's bar under the downed player's ring: an empty track with a faint frame (so it
/// shows before the button is held), filling while it's held.
void GiveUpBar(ImDrawList* draw, float mid, float ring_y) {
    using namespace BbPartyLayout;
    using Ui::S;
    const float y = ring_y + S(DownBarBelow), w = S(180.0f), h = S(DownBarHeight);
    const ImVec2 b0(mid - w * 0.5f, y), b1(mid + w * 0.5f, y + h);
    draw->AddRectFilled(b0, b1, Rgba(0.0f, 0.0f, 0.0f, 0.6f));
    if (panel.give_up > 0.0f) {
        draw->AddRectFilled(b0, ImVec2(b0.x + w * std::clamp(panel.give_up, 0.0f, 1.0f), b1.y),
                            Blood());
    }
    draw->AddRect(ImVec2(b0.x - S(1.0f), b0.y - S(1.0f)), ImVec2(b1.x + S(1.0f), b1.y + S(1.0f)),
                  Bone(0.45f), 0.0f, 0, S(1.0f));
}

/// This player is down: a red edge around the screen, its revive ring and how to give up.
void OwnDown(ImDrawList* draw, float pulse) {
    using namespace BbPartyLayout;
    using Ui::S;
    using Ui::T;
    // The red edge frames the game's picture (inside any black bars).
    const ImVec2 g0(game.x, game.y), g1(game.x + game.w, game.y + game.h);
    const float edge = game.h * 0.24f;
    const ImU32 red = Rgba(0.30f, 0.0f, 0.0f, 0.50f + 0.12f * pulse);
    const ImU32 clear = Rgba(0.30f, 0.0f, 0.0f, 0.0f);
    draw->AddRectFilledMultiColor(g0, ImVec2(g1.x, g0.y + edge), red, red, clear, clear);
    draw->AddRectFilledMultiColor(ImVec2(g0.x, g1.y - edge), g1, clear, clear, red, red);
    draw->AddRectFilledMultiColor(g0, ImVec2(g0.x + edge, g1.y), red, clear, clear, red);
    draw->AddRectFilledMultiColor(ImVec2(g1.x - edge, g0.y), g1, clear, red, red, clear);

    const float mid = game.x + game.w * 0.5f;
    const ImVec2 centre(mid, DownRingY(game, base_scale));
    ReviveRing(draw, centre, S(DownRingRadius), panel.landed, panel.needed,
               0.85f + 0.15f * pulse);
    // The party HUD's YOU ARE DOWN banner says it in the game's own letters (BB_PARTY_HUD=0: here).
    static const bool hud_banner = [] {
        const char* setting = std::getenv("BB_PARTY_HUD");
        return setting == nullptr || std::string_view{setting} != "0";
    }();
    if (!hud_banner) {
        Text(draw, serif_font, S(30.0f), ImVec2(mid, centre.y + S(DownTitleBelow)), Bone(),
             T("You are down", "Вы повержены"), 0.5f);
    }
    if (panel.native_prompt) { // the game's own prompt says it (CoopPrompt): only the hold's bar here
        GiveUpBar(draw, mid, centre.y);
        return;
    }
    Text(draw, serif_font, S(18.0f), ImVec2(mid, centre.y + S(DownHintBelow)), Ui::Plain(0.9f),
         T("A party member can raise you by striking you",
           "Союзник может поднять вас, нанося вам удары"),
         0.5f);
    // Hold <the dodge button, as the player's icon set shows it> to give up.
    const char* hold = T("Hold", "Удерживайте");
    const char* to_give_up = T("to give up", ", чтобы сдаться");
    const float give_up_w = sans_font->CalcTextSizeA(S(15.0f), FLT_MAX, 0.0f, hold).x +
                            sans_font->CalcTextSizeA(S(15.0f), FLT_MAX, 0.0f, to_give_up).x +
                            S(15.0f) * 2.0f;
    if (BbGrimoireArt::Has(BbGrimoireArt::Piece::HudPoisonSkull)) {
        const float gh = S(14.0f);
        const ImVec2 gc(mid - give_up_w * 0.5f - S(28.0f), centre.y + S(DownGiveUpBelow) + S(9.0f));
        BbGrimoireArt::DrawPiece(draw, BbGrimoireArt::Piece::HudPoisonSkull,
                                 ImVec2(gc.x - gh * 0.93f, gc.y - gh),
                                 ImVec2(gc.x + gh * 0.93f, gc.y + gh), 0.95f);
    } else {
        Icon(draw, BbPartyIcons::Icon::GiveUp,
             ImVec2(mid - give_up_w * 0.5f - S(30.0f), centre.y + S(DownGiveUpBelow) + S(9.0f)),
             S(28.0f), 0.95f);
    }
    TextWithGlyph(draw, sans_font, S(15.0f), mid, centre.y + S(DownGiveUpBelow), Bone(0.85f), hold,
                  InputCircle, to_give_up);
    GiveUpBar(draw, mid, centre.y);
}

/// Words and button glyphs in a row centred on `mid` (each part a glyph when `input` >= 0).
struct GlyphPart {
    const char* words = nullptr;
    int input = -1;
};
void GlyphLine(ImDrawList* draw, ImFont* font, float size, float mid, float y, ImU32 color,
               std::initializer_list<GlyphPart> parts) {
    const float gap = size * 0.35f, glyph_h = size * 1.25f;
    ImDrawList scratch(ImGui::GetDrawListSharedData());
    scratch.AddDrawCmd();
    float total = 0.0f;
    for (const GlyphPart& part : parts) {
        total += (part.input >= 0
                      ? ButtonGlyph(&scratch, part.input, ImVec2(-10000.0f, -10000.0f), glyph_h, 0.0f)
                      : font->CalcTextSizeA(size, FLT_MAX, 0.0f, part.words).x) +
                 gap;
    }
    float x = mid - (total - gap) * 0.5f;
    for (const GlyphPart& part : parts) {
        if (part.input >= 0) {
            x += ButtonGlyph(draw, part.input, ImVec2(x, y + size * 0.55f), glyph_h, Alpha(color)) + gap;
        } else {
            Text(draw, font, size, ImVec2(x, y), color, part.words);
            x += font->CalcTextSizeA(size, FLT_MAX, 0.0f, part.words).x + gap;
        }
    }
}

/// Kaniel 2026-10-25: this player spectates its teammates (the team's death mode): high in the
/// middle, whom it watches and what its buttons do, in the game's letters; the hold's bar under it.
void OwnSpectate(ImDrawList* draw) {
    using Ui::S;
    using Ui::T;
    const float mid = game.x + game.w * 0.5f, y = game.y + game.h * 0.07f;
    const ImU32 band = Rgba(0.0f, 0.0f, 0.0f, 0.55f), clear = Rgba(0.0f, 0.0f, 0.0f, 0.0f);
    const float w = S(560.0f);
    draw->AddRectFilledMultiColor(ImVec2(mid - w * 0.5f, y - S(8.0f)), ImVec2(mid, y + S(70.0f)), clear, band,
                                  band, clear);
    draw->AddRectFilledMultiColor(ImVec2(mid, y - S(8.0f)), ImVec2(mid + w * 0.5f, y + S(70.0f)), band, clear,
                                  clear, band);
    char line[96];
    if (panel.watching) {
        std::snprintf(line, sizeof(line), T("Spectating %s", "Наблюдение: %s"),
                      panel.watching_name[0] != '\0' ? panel.watching_name : T("Hunter", "Охотник"));
    } else {
        std::snprintf(line, sizeof(line), "%s", T("No teammate stands here", "Здесь не стоит ни один союзник"));
    }
    Text(draw, serif_font, S(24.0f), ImVec2(mid, y), Bone(), line, 0.5f);
    GlyphLine(draw, sans_font, S(15.0f), mid, y + S(36.0f), Bone(0.85f),
              {{nullptr, InputL1}, {"/"}, {nullptr, InputR1}, {T("Next teammate", "Следующий союзник")},
               {"   "}, {nullptr, InputCircle},
               {T("hold to wake at your lamp", "удерживайте, чтобы очнуться у своего фонаря")}});
    // The hold's bar, as the downed player's give-up.
    const float bw = S(180.0f), bh = S(4.0f), by = y + S(62.0f);
    const ImVec2 b0(mid - bw * 0.5f, by), b1(mid + bw * 0.5f, by + bh);
    draw->AddRectFilled(b0, b1, Rgba(0.0f, 0.0f, 0.0f, 0.6f));
    if (panel.give_up > 0.0f) {
        draw->AddRectFilled(b0, ImVec2(b0.x + bw * std::clamp(panel.give_up, 0.0f, 1.0f), b1.y), Bone(0.9f));
    }
}

/// The game's HUD shows the prompt (CoopPrompt): only its button, the player's own, where the game's
/// prompt has its button.
void PromptGlyph(ImDrawList* draw) {
    using namespace BbPartyLayout;
    // The game's prompt stays on its 16:9 screen (the middle of a wider or taller frame).
    const Rect stage = Stage(game);
    const float sx = stage.w / 1920.0f, sy = stage.h / 1080.0f;
    const float size = PromptGlyphStageSize * sy;
    const int input = panel.vital == BBCOOP_VITAL_DOWN ? InputCircle : InputR1;
    const float right = stage.x + PromptGlyphStageRight * sx;
    ButtonGlyph(draw, input, ImVec2(right - ButtonGlyphWidth(input, size), stage.y + PromptGlyphStageY * sy),
                size, 1.0f);
}

/// Teammate's Blood Vials and Quicksilver Bullets using Bloodborne's own top-left HUD tiles
/// decoded at runtime from MENU_Common_00091 (common.tpf.dcx), right-aligned at `right`.
void SupplyCounts(ImDrawList* draw, float right, float cy, float unit, uint32_t vials,
                  uint32_t bullets, float alpha) {
    ImFont* font = MenuArt::Font();
    const float size = 20.0f * unit;
    const ImU32 ink = IM_COL32(0xC1, 0xC4, 0xC5, int(235 * alpha)), shade = IM_COL32(0, 0, 0, int(170 * alpha));
    const auto count = [&](uint32_t value) {
        char text[12];
        std::snprintf(text, sizeof(text), "%u", value);
        const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
        const ImVec2 at(std::floor(right - extent.x), std::floor(cy - extent.y * 0.5f));
        draw->AddText(font, size, ImVec2(at.x + 1.5f * unit, at.y + 1.5f * unit), shade, text);
        draw->AddText(font, size, at, ink, text);
        right -= extent.x + 4.0f * unit;
    };
    using GPiece = BbGrimoireArt::Piece;
    const float tile = 19.0f * unit;
    const float half = tile * 0.5f;
    count(bullets);
    if (BbGrimoireArt::Has(GPiece::HudBullet)) {
        const ImVec2 p0(std::floor(right - tile), std::floor(cy - half));
        const ImVec2 p1(p0.x + tile, p0.y + tile);
        BbGrimoireArt::DrawPiece(draw, GPiece::HudBullet, p0, p1, alpha);
        draw->AddRect(p0, p1, IM_COL32(165, 162, 152, int(90 * alpha)), 0.0f, 0, std::max(1.0f, 0.8f * unit));
        right = p0.x - 9.0f * unit;
    } else {
        const float w = 6.0f * unit, h = 13.0f * unit, x0 = right - w, y0 = cy - h * 0.5f;
        draw->AddRectFilled(ImVec2(x0, y0 + w * 0.5f), ImVec2(x0 + w, y0 + h),
                            IM_COL32(150, 154, 160, int(240 * alpha)), 1.0f * unit);
        draw->AddCircleFilled(ImVec2(x0 + w * 0.5f, y0 + w * 0.5f), w * 0.5f,
                              IM_COL32(205, 208, 212, int(250 * alpha)));
        right = x0 - 10.0f * unit;
    }
    count(vials);
    if (BbGrimoireArt::Has(GPiece::HudVial)) {
        const ImVec2 p0(std::floor(right - tile), std::floor(cy - half));
        const ImVec2 p1(p0.x + tile, p0.y + tile);
        BbGrimoireArt::DrawPiece(draw, GPiece::HudVial, p0, p1, alpha);
        draw->AddRect(p0, p1, IM_COL32(165, 162, 152, int(90 * alpha)), 0.0f, 0, std::max(1.0f, 0.8f * unit));
    } else {
        const float r = 5.0f * unit, x = right - r, y = cy + 2.0f * unit;
        draw->AddRectFilled(ImVec2(x - 1.6f * unit, y - r - 6.0f * unit), ImVec2(x + 1.6f * unit, y - r + 1.0f * unit),
                            IM_COL32(170, 170, 176, int(240 * alpha)));
        draw->AddCircleFilled(ImVec2(x, y), r, IM_COL32(150, 24, 22, int(245 * alpha)));
        draw->AddCircle(ImVec2(x, y), r, IM_COL32(205, 208, 212, int(200 * alpha)), 0, 1.0f * unit);
    }
}

/// The game's party list (the party HUD's CoopParty tags, hud_patch.py LIST_X/LIST_Y/LIST_STEP): each
/// member's supplies on its name's line, at its HP bar's end (the tag at (204, 330 + 95 i), its bar
/// from x 109 to about 300 on the 1080p stage).
void Supplies(ImDrawList* draw) {
    using BbPartyLayout::HudX;
    using BbPartyLayout::HudY;
    const float unit = BbPartyLayout::Stage(game).h / 1080.0f;
    for (int i = 0; i < panel.member_count && i < 3; ++i) {
        const float bar_y = 330.0f + 95.0f * float(i) - 0.5f;
        SupplyCounts(draw, HudX(game, 300.0f, shift), HudY(game, bar_y - 20.0f, shift), unit,
                     panel.members[i].vials, panel.members[i].bullets, 1.0f);
    }
}

/// Kaniel 2026-10-25 (the Rot host rule): this player's rot, a small line under the party's
/// list (under the player's own bars when it plays alone): each kind's sum, the game's way.
bbcoop_rot rot{}; // present thread: as Visible() read it last
bool rot_shown = false;

bool ReadRot() {
    rot_shown = bbcoop_rot_view(&rot) != 0;
    return rot_shown;
}

void RotLine(ImDrawList* draw) {
    using Ui::S;
    using Ui::T;
    if (!rot_shown) {
        return;
    }
    int count[6] = {};
    for (int i = 0; i < rot.count; ++i) {
        if (rot.kinds[i] >= 1 && rot.kinds[i] <= 5) {
            ++count[rot.kinds[i]];
        }
    }
    std::string line;
    char part[64];
    std::snprintf(part, sizeof part, T("Rot %d/%d", "Гниль %d/%d"), rot.count, BBCOOP_ROT_MAX);
    line = part;
    const char* names[6] = {"",
                            T("Max HP", "Макс. ОЗ"),
                            T("Max stamina", "Макс. выносл."),
                            T("Stamina use", "Расход выносл."),
                            T("Rally", "Возврат ОЗ"),
                            T("Discovery", "Находки")};
    for (int kind = 1; kind <= 5; ++kind) {
        if (count[kind] == 0) {
            continue;
        }
        if (kind == BBCOOP_ROT_DISCOVERY) {
            std::snprintf(part, sizeof part, "   %s -%d", names[kind], 10 * count[kind]);
        } else {
            const int step = kind == BBCOOP_ROT_RALLY ? 15 : 10;
            std::snprintf(part, sizeof part, "   %s %s%d%%", names[kind],
                          kind == BBCOOP_ROT_STAMINA_USE ? "+" : "-", step * count[kind]);
        }
        line += part;
    }
    float y = BbPartyLayout::ListTop(game, shift);
    if (shown && panel.member_count > 0) {
        y = panel.native_list
                ? HudY(game, 330.0f + 95.0f * float(panel.member_count) - 30.0f, shift)
                : y + float(panel.member_count) * S(64.0f);
    }
    const float x = BbPartyLayout::ListLeft(game, base_scale, shift) + S(8.0f);
    Text(draw, sans_font, S(15.0f), ImVec2(x, y), Rgba(0.86f, 0.52f, 0.46f, 0.95f), line.c_str());
}

/// Kaniel 2026-10-25: a team duel's countdown, and the line a defeated duelist keeps until it ends
/// (the game's own banners say the defeat and the win).
void DuelLine(ImDrawList* draw) {
    using Ui::S;
    using Ui::T;
    bbcoop_duel duel{};
    bbcoop_duel_view(&duel);
    const float mid = game.x + game.w * 0.5f, y = game.y + game.h * 0.22f;
    if (duel.countdown_shown) {
        // Kaniel 2026-10-25: 3, 2, 1 with a bar filling to the fight, then the fight's start, in
        // the game's own letters and its HUD's whites (no banner).
        ImFont* font = MenuArt::Font();
        if (duel.countdown_fight) {
            Text(draw, font, S(60.0f), ImVec2(mid, y), Bone(), T("Fight", "Бой"), 0.5f);
        } else {
            char number[8];
            std::snprintf(number, sizeof(number), "%d", duel.countdown_number);
            Text(draw, font, S(22.0f), ImVec2(mid, y - S(34.0f)), Bone(0.85f),
                 T("The duel begins", "Дуэль начинается"), 0.5f);
            if (duel.teams && duel.team != 0) {
                // Amanises 2026-10-29: whose side this player is on, in its team's colour.
                const std::string side = std::string(T("Your team:", "Ваша команда:")) + " " +
                                         Team::DuelTeamName(duel.team);
                Text(draw, font, S(22.0f), ImVec2(mid, y + S(100.0f)), Team::DuelTeamColor(duel.team), side.c_str(),
                     0.5f);
            }
            Text(draw, font, S(72.0f), ImVec2(mid, y), Bone(), number, 0.5f);
        }
        const float w = S(320.0f), h = S(10.0f), by = y + S(86.0f);
        const float fill = std::clamp(duel.countdown_fill, 0.0f, 1.0f);
        if (!GameHpBar(draw, ImVec2(mid - w * 0.5f, by), w, h, fill, 0.92f)) {
            const ImVec2 b0(mid - w * 0.5f, by), b1(mid + w * 0.5f, by + S(4.0f));
            draw->AddRectFilled(b0, b1, Rgba(0.0f, 0.0f, 0.0f, 0.6f));
            draw->AddRectFilled(b0, ImVec2(b0.x + w * fill, b1.y), Bone(0.9f));
            draw->AddRect(ImVec2(b0.x - S(1.0f), b0.y - S(1.0f)), ImVec2(b1.x + S(1.0f), b1.y + S(1.0f)),
                          Bone(0.45f), 0.0f, 0, S(1.0f));
        }
        if (BbGrimoireArt::Has(BbGrimoireArt::Piece::DividerOrn)) {
            const float dh = S(22.0f), dw = dh * (356.0f / 32.0f);
            BbGrimoireArt::DrawPiece(draw, BbGrimoireArt::Piece::DividerOrn,
                                     ImVec2(mid - dw * 0.5f, by + h + S(2.0f)),
                                     ImVec2(mid + dw * 0.5f, by + h + S(2.0f) + dh), 0.65f);
        }
    } else if (duel.part == BBCOOP_DUEL_OUT) {
        Text(draw, serif_font, S(22.0f), ImVec2(mid, y), Bone(0.85f),
             T("Defeated: the duel goes on without you", "Вы побеждены: дуэль идёт без вас"), 0.5f);
    }
}

/// Kaniel 2026-10-25: how to open the co-op menu (and that duels are in it), on the left under the
/// party list, in the game's letters and button icons: a while once the player is in its team's
/// hunt (the party HUD comes after a gap), then it fades out (BbKeyGuide::CoopHintAlpha).
void CoopHint(ImDrawList* draw) {
    using Ui::S;
    using Ui::T;
    static double since = -1.0, last = -1.0;
    const double now = ImGui::GetTime();
    if (last < 0.0 || now - last > 5.0) {
        since = now;
    }
    last = now;
    const float alpha = BbKeyGuide::CoopHintAlpha(now - since);
    if (alpha <= 0.0f) {
        return;
    }
    const float unit = BbPartyLayout::Stage(game).h / 1080.0f;
    const float x = BbPartyLayout::HudX(game, 61.0f, shift), y = BbPartyLayout::HudY(game, 640.0f, shift);
    const bool keyboard = Ui::Keys::IconSet() == 'k';
    const float icon = 30.0f * unit;
    ImFont* font = MenuArt::Font();
    const float w = Ui::Keys::Glyphs(draw, keyboard ? "F2" : "L3+R3", keyboard, ImVec2(x, y), icon, alpha);
    float tx = x + w + 8.0f * unit;
    if (!keyboard) {
        // The Insert menu, then Square: the co-op team screen.
        Text(draw, font, 20.0f * unit, ImVec2(tx, y - 11.0f * unit), Bone(0.9f * alpha), ",", 0.0f);
        tx += 10.0f * unit;
        tx += Ui::Keys::Glyphs(draw, "Square", false, ImVec2(tx, y), icon, alpha) + 8.0f * unit;
    }
    Text(draw, font, 22.0f * unit, ImVec2(tx, y - 12.0f * unit), Bone(alpha), T("Co-op menu", "Кооп-меню"), 0.0f);
    Text(draw, font, 17.0f * unit, ImVec2(x, y + 22.0f * unit), Bone(0.75f * alpha),
         T("Your team, invites and duels", "Ваша команда, приглашения и дуэли"), 0.0f);
}

void Draw() {
    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    const float pulse = 0.5f + 0.5f * std::sin(float(ImGui::GetTime()) * 4.0f);
    RotLine(draw);
    DuelLine(draw);
    CoopHint(draw);
    if (!panel.native_list) { // else the game's HUD shows it (the party HUD's CoopParty tags)
        MemberList(draw, pulse);
    } else if (!panel.native_supplies) { // else the HUD's own vial and bullet show them
        Supplies(draw);
    }
    if (panel.vital == BBCOOP_VITAL_SPECTATE) {
        OwnSpectate(draw);
    } else if (panel.vital == BBCOOP_VITAL_DOWN) {
        OwnDown(draw, pulse);
    } else if (panel.revive_target >= 0 && panel.revive_target < panel.member_count &&
               !panel.native_prompt) {
        RevivePrompt(draw);
    }
    if (panel.native_prompt) {
        PromptGlyph(draw);
    }
}

} // namespace Party

/// Kaniel 2026-10-25: the free camera flies: low in the middle, how to fly it and how to come back.
namespace FreeCamera {
bool flying = false; // present thread: as Visible() read it last

void Draw(float x, float y, float w, float h) {
    using Ui::S;
    using Ui::T;
    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    const float mid = x + w * 0.5f, top = y + h * 0.88f;
    Party::Text(draw, serif_font, S(20.0f), ImVec2(mid, top), Party::Bone(0.9f), T("Free camera", "Свободная камера"),
                0.5f);
    if (Ui::Keys::IconSet() == 'k') {
        Party::Text(draw, sans_font, S(14.0f), ImVec2(mid, top + S(30.0f)), Party::Bone(0.8f),
                    T("F7: back to your hunter", "F7: назад к охотнику"), 0.5f);
    } else {
        Party::GlyphLine(draw, sans_font, S(14.0f), mid, top + S(30.0f), Party::Bone(0.8f),
                         {{nullptr, Party::InputL3}, {"+"}, {nullptr, Party::InputSquare},
                          {T("or F7: back to your hunter", "или F7: назад к охотнику")}});
    }
}
} // namespace FreeCamera

/// Kaniel 2026-10-24: team pings (defined after the compass, which draws them too).
namespace Pings {
extern bbcoop_pings view;
bool OnCompass();
void OnStrip(ImDrawList* draw, float mid, float half, float y);
void OnRing(ImDrawList* draw, ImVec2 mid, float r);
} // namespace Pings

/// Kaniel 2026-10-17: the teammate compass. A thin strip turned with the camera (ticks every 15
/// degrees of the world, a notch for straight ahead) with each party member on this map as a
/// marker in its colour, its initial and its distance under it; one behind sits at the strip's end
/// with an arrow. In the ring position the markers go round the middle of the screen instead, at
/// their bearing (ahead is up).
namespace Compass {

bbcoop_compass view{}; // present thread: as Visible() read it last
bool shown = false;
BbPartyLayout::Rect game{};

bool Read() {
    shown = BbSettings::Get().compass && bbcoop_compass_view(&view) != 0;
    if (!BbSettings::Get().bloodstains) {
        view.has_stain = 0; // Kaniel 2026-10-20: the Insert menu turned the bloodstains off
    }
    shown = shown && (view.count > 0 || view.has_stain);
    // Kaniel 2026-10-24: the team's pings on this map are on it too, alone if need be.
    if (BbSettings::Get().compass && !shown && Pings::OnCompass()) {
        view = {};
        view.heading = Pings::view.heading;
        shown = true;
    }
    return shown;
}

/// Kaniel 2026-10-17 (after a play test): the compass in the light gray of the game's own counters
/// (the souls at the top right), not gold, and a bit transparent: everything of it is drawn at
/// Opacity. A downed member's marker stays red.
constexpr float Opacity = 0.78f;
ImU32 Gray(float alpha) {
    return Party::Rgba(0.85f, 0.85f, 0.82f, alpha * Opacity);
}
ImU32 Faded(float r, float g, float b, float alpha) {
    return Party::Rgba(r, g, b, alpha * Opacity);
}

/// The first letter of a name (UTF-8: a whole character), "?" for none.
std::string Initial(const char* name) {
    if (name == nullptr || name[0] == '\0') {
        return "?";
    }
    if (name[0] >= 'a' && name[0] <= 'z') {
        return std::string(1, char(name[0] - 'a' + 'A')); // a Latin one in capitals
    }
    size_t length = 1;
    const auto lead = static_cast<unsigned char>(name[0]);
    if (lead >= 0xF0) {
        length = 4;
    } else if (lead >= 0xE0) {
        length = 3;
    } else if (lead >= 0xC0) {
        length = 2;
    }
    size_t end = 0;
    while (end < length && name[end] != '\0') {
        ++end;
    }
    return std::string(name, end);
}

/// Kaniel 2026-10-17: the members' portraits on the markers, as the overlay's own textures: one
/// per marker place, made once and filled again only when the member or its picture changes.
struct PortraitTexture {
    ImTextureData* texture = nullptr;
    std::string member;
    uint32_t id = 0;
    bool has = false;
};
PortraitTexture portraits[BBCOOP_COMPASS_MARKERS];

/// The markers' portrait textures brought up to date: before NewFrame, which hands new textures and
/// their uploads to the backend.
/// A slot's texture brought up to date with the member's (board name's) portrait.
void RefreshPortrait(PortraitTexture& slot, const char* board) {
    uint32_t id = 0;
    bbcoop_member_portrait(board, nullptr, 0, &id); // the id alone: no pixels asked for
    if (slot.member == board && slot.id == id) {
        return;
    }
    slot.member = board;
    slot.id = id;
    slot.has = false;
    static std::vector<uint8_t> rgba(size_t{BBCOOP_PORTRAIT_SIDE} * BBCOOP_PORTRAIT_SIDE * 4);
    if (id != 0 && bbcoop_member_portrait(board, rgba.data(), rgba.size(), &id)) {
        if (slot.texture == nullptr) {
            slot.texture = IM_NEW(ImTextureData)();
            slot.texture->Create(ImTextureFormat_RGBA32, BBCOOP_PORTRAIT_SIDE, BBCOOP_PORTRAIT_SIDE);
            ImGui::RegisterUserTexture(slot.texture);
        }
        std::memcpy(slot.texture->GetPixels(), rgba.data(), rgba.size());
        if (slot.texture->Status == ImTextureStatus_OK || slot.texture->Status == ImTextureStatus_WantUpdates) {
            ImTextureDataQueueUpload(slot.texture, 0, 0, BBCOOP_PORTRAIT_SIDE, BBCOOP_PORTRAIT_SIDE);
        }
        slot.has = true;
    }
}

void RefreshPortraits() {
    for (int place = 0; place < view.count; ++place) {
        RefreshPortrait(portraits[place], view.markers[place].board);
    }
}

/// The marker's portrait texture, or null when the member has none (its initial is drawn then).
ImTextureData* Portrait(int place, const bbcoop_compass_marker& marker) {
    const PortraitTexture& slot = portraits[place];
    return slot.has && slot.member == marker.board ? slot.texture : nullptr;
}

void DrawCompassChevron(ImDrawList* draw, ImVec2 at, float r, int arrow, float alpha, ImU32 fallback_col) {
    using Ui::S;
    if (arrow == 0) return;
    if (BbGrimoireArt::Has(BbGrimoireArt::Piece::HudChevron)) {
        const float cw = S(7.5f), ch = S(14.0f);
        const float cx = at.x + float(arrow) * (r + S(8.0f));
        BbGrimoireArt::DrawPiece(draw, BbGrimoireArt::Piece::HudChevron,
                                 ImVec2(cx - cw * 0.5f, at.y - ch * 0.5f),
                                 ImVec2(cx + cw * 0.5f, at.y + ch * 0.5f),
                                 alpha * Opacity, IM_COL32_WHITE, arrow < 0);
    } else {
        const float x = at.x + float(arrow) * (r + S(5.0f)), h = S(6.0f);
        draw->AddTriangleFilled(ImVec2(x, at.y - h), ImVec2(x + float(arrow) * h, at.y), ImVec2(x, at.y + h),
                                fallback_col);
    }
}

/// A member's marker centred on `at` using authentic Bloodborne HUD medallions from common.tpf.dcx.
void Marker(ImDrawList* draw, ImVec2 at, int place, const bbcoop_compass_marker& marker, int arrow) {
    using Ui::S;
    using GPiece = BbGrimoireArt::Piece;
    const bool down = marker.vital == BBCOOP_VITAL_DOWN, dead = marker.vital == BBCOOP_VITAL_DEAD;
    const float pulse = 0.5f + 0.5f * std::sin(float(ImGui::GetTime()) * 4.0f);
    const float r = down ? S(17.0f) : S(14.0f);
    const ImU32 color = down ? Party::Blood((0.75f + 0.25f * pulse) * Opacity) : Gray(dead ? 0.5f : 1.0f);
    draw->AddCircleFilled(ImVec2(at.x + S(1.0f), at.y + S(1.5f)), r + S(2.0f), Faded(0, 0, 0, 0.55f), 32);
    using BbPartyIcons::Icon;
    if (down && BbGrimoireArt::Has(GPiece::HudBloodSkull)) {
        if (BbGrimoireArt::Has(GPiece::CrimsonGlow)) {
            const float gr = r * 1.45f;
            BbGrimoireArt::DrawPiece(draw, GPiece::CrimsonGlow, ImVec2(at.x - gr, at.y - gr),
                                     ImVec2(at.x + gr, at.y + gr), (0.45f + 0.30f * pulse) * Opacity);
        }
        const float sh = r * 1.10f;
        BbGrimoireArt::DrawPiece(draw, GPiece::HudBloodSkull,
                                 ImVec2(at.x - sh * 0.93f, at.y - sh),
                                 ImVec2(at.x + sh * 0.93f, at.y + sh), Opacity);
        const float top = -IM_PI * 0.5f;
        draw->PathArcTo(at, r + S(2.5f), top, top + 2.0f * IM_PI * std::clamp(marker.revive, 0.0f, 1.0f), 48);
        draw->PathStroke(Party::Blood((0.85f + 0.15f * pulse) * Opacity), 0, S(2.6f));
    } else if (dead && BbGrimoireArt::Has(GPiece::HudMsgSkull)) {
        const float sh = r * 1.05f;
        BbGrimoireArt::DrawPiece(draw, GPiece::HudMsgSkull, ImVec2(at.x - sh, at.y - sh),
                                 ImVec2(at.x + sh, at.y + sh), 0.72f * Opacity, IM_COL32(190, 185, 178, 255));
    } else if (down && Party::Icon(draw, Icon::Downed, at, r * 2.6f, Opacity)) {
        Party::RingShare(draw, at, r * 2.6f, BbPartyIcons::DownedRing, marker.revive,
                         (0.8f + 0.2f * pulse) * Opacity);
    } else if (dead && Party::Icon(draw, Icon::Fallen, at, r * 2.6f, 0.6f * Opacity)) {
    } else {
        draw->AddCircleFilled(at, r, Faded(0.05f, 0.04f, 0.04f, 0.88f), 32);
        if (ImTextureData* face = dead ? nullptr : Portrait(place, marker)) {
            const float f = r - S(1.5f);
            draw->AddImage(face->GetTexRef(), ImVec2(at.x - f, at.y - f), ImVec2(at.x + f, at.y + f), ImVec2(0, 0),
                          ImVec2(1, 1), Faded(1, 1, 1, 1));
        } else if (!dead && BbGrimoireArt::Has(GPiece::HudHunterCloak)) {
            const float f = r * 0.82f;
            BbGrimoireArt::DrawPiece(draw, GPiece::HudHunterCloak, ImVec2(at.x - f, at.y - f),
                                     ImVec2(at.x + f, at.y + f), Opacity);
        } else {
            const std::string initial = Initial(marker.name[0] != '\0' ? marker.name : Ui::T("Hunter", "Охотник"));
            const float size = S(17.0f);
            const ImVec2 extent = serif_font->CalcTextSizeA(size, FLT_MAX, 0.0f, initial.c_str());
            Party::Text(draw, serif_font, size, ImVec2(at.x, at.y - extent.y * 0.5f),
                        Gray(dead ? 0.5f : 1.0f), initial.c_str(), 0.5f);
        }
        if (BbGrimoireArt::Has(GPiece::HudRingMetal)) {
            const float rr = r * 1.18f;
            BbGrimoireArt::DrawPiece(draw, GPiece::HudRingMetal, ImVec2(at.x - rr, at.y - rr),
                                     ImVec2(at.x + rr, at.y + rr), Opacity);
        } else {
            draw->AddCircle(at, r, color, 32, S(2.0f));
        }
        if (down) {
            const float top = -IM_PI * 0.5f;
            draw->PathArcTo(at, r + S(3.0f), top, top + 2.0f * IM_PI * std::clamp(marker.revive, 0.0f, 1.0f), 48);
            draw->PathStroke(Party::Blood(0.9f * Opacity), 0, S(3.0f));
        }
    }
    DrawCompassChevron(draw, at, r, arrow, 0.95f, color);
    char line[40];
    if (down) {
        std::snprintf(line, sizeof(line), marker.distance < 10.0f ? "%d%%  %.1f m" : "%d%%  %.0f m",
                      int(std::lround(std::clamp(marker.revive, 0.0f, 1.0f) * 100.0f)), marker.distance);
    } else {
        std::snprintf(line, sizeof(line), marker.distance < 10.0f ? "%.1f m" : "%.0f m", marker.distance);
    }
    Party::Text(draw, sans_font, S(13.0f), ImVec2(at.x, at.y + r + S(3.0f)),
                down ? Faded(1.0f, 0.52f, 0.46f, 1.0f) : Gray(dead ? 0.6f : 0.95f), line, 0.5f);
}

/// Kaniel 2026-10-20: fallback geometric drop when common.tpf.dcx is unavailable.
void Drop(ImDrawList* draw, ImVec2 at, float r, ImU32 color, ImU32 shadow) {
    const ImVec2 belly(at.x, at.y + r * 0.28f);
    const float round = r * 0.62f;
    draw->AddCircleFilled(ImVec2(at.x + Ui::S(1.0f), at.y + Ui::S(1.5f)), r + Ui::S(2.0f), shadow, 24);
    draw->AddCircleFilled(belly, round, color, 24);
    draw->AddTriangleFilled(ImVec2(at.x, at.y - r), ImVec2(at.x + round * 0.93f, belly.y - round * 0.37f),
                            ImVec2(at.x - round * 0.93f, belly.y - round * 0.37f), color);
}

/// This player's bloodstain on the compass: authentic Blood Dreg icon + distance.
void StainMarker(ImDrawList* draw, ImVec2 at, const bbcoop_compass_stain& stain, int arrow) {
    using Ui::S;
    const float r = S(13.0f);
    if (BbGrimoireArt::Has(BbGrimoireArt::Piece::HudBloodDreg)) {
        draw->AddCircleFilled(ImVec2(at.x + S(1.0f), at.y + S(1.5f)), r, Faded(0, 0, 0, 0.45f), 24);
        BbGrimoireArt::DrawPiece(draw, BbGrimoireArt::Piece::HudBloodDreg,
                                 ImVec2(at.x - r, at.y - r), ImVec2(at.x + r, at.y + r), Opacity * 0.95f);
    } else {
        Drop(draw, at, S(11.0f), Gray(0.95f), Faded(0, 0, 0, 0.45f));
    }
    DrawCompassChevron(draw, at, r * 0.85f, arrow, 0.9f, Gray(0.9f));
    char line[48];
    std::snprintf(line, sizeof(line), stain.distance < 10.0f ? "%.1f m" : "%.0f m", stain.distance);
    Party::Text(draw, sans_font, S(12.0f), ImVec2(at.x, at.y + r + S(2.0f)), Gray(0.85f), line, 0.5f);
}

void Strip(ImDrawList* draw, float y) {
    using Ui::S;
    constexpr float Pi = 3.14159265f;
    const float mid = game.x + game.w * 0.5f, half = S(280.0f);
    // Soft smoke backdrop fading out cleanly to both ends.
    const ImU32 shade = Faded(0.02f, 0.02f, 0.02f, 0.52f), clear = Party::Rgba(0, 0, 0, 0);
    draw->AddRectFilledMultiColor(ImVec2(mid - half, y - S(12.0f)), ImVec2(mid, y + S(12.0f)), clear, shade,
                                  shade, clear);
    draw->AddRectFilledMultiColor(ImVec2(mid, y - S(12.0f)), ImVec2(mid + half, y + S(12.0f)), shade, clear,
                                  clear, shade);
    // Authentic Bloodborne gothic filigree arch ornament subtly crowning the top compass strip.
    if (BbGrimoireArt::Has(BbGrimoireArt::Piece::HudCompassArch)) {
        const float aw = S(420.0f), ah = S(32.0f);
        BbGrimoireArt::DrawPiece(draw, BbGrimoireArt::Piece::HudCompassArch,
                                 ImVec2(mid - aw * 0.5f, y - ah + S(4.0f)),
                                 ImVec2(mid + aw * 0.5f, y + S(4.0f)), Opacity * 0.65f);
    }
    // The baseline, fading out to both ends, as Bloodborne's HUD borders.
    const int pieces = 24;
    for (int i = 0; i < pieces; ++i) {
        const float t0 = float(i) / pieces, t1 = float(i + 1) / pieces;
        const float a = 0.78f * std::sin(Pi * (t0 + t1) * 0.5f);
        draw->AddLine(ImVec2(mid - half + 2 * half * t0, y), ImVec2(mid - half + 2 * half * t1, y), Gray(a),
                      S(1.0f));
    }
    // Ticks at every 15 degrees of the world's headings, turning with the camera; every 45 longer.
    const float step = Pi / 12.0f;
    for (int k = -24; k <= 24; ++k) {
        const float world = std::round(view.heading / step) * step + k * step;
        float bearing = std::remainder(world - view.heading, 2 * Pi);
        if (std::abs(bearing) > Pi / 2) {
            continue;
        }
        const float x = mid + half * bearing / (Pi / 2);
        const bool major = std::lround(world / step) % 3 == 0;
        const float a = 0.75f * std::cos(bearing);
        const float h = major ? S(6.0f) : S(3.5f);
        draw->AddLine(ImVec2(x, y - h), ImVec2(x, y + h), Gray(a), S(major ? 1.5f : 1.0f));
    }
    // Straight-ahead center pointer: crisp gothic diamond with subtle lantern glow.
    const float dn = S(4.5f);
    const float cy = y - S(11.0f);
    draw->AddQuadFilled(ImVec2(mid, cy - dn), ImVec2(mid + dn, cy), ImVec2(mid, cy + dn), ImVec2(mid - dn, cy),
                        Gray(0.95f));
    // The bloodstain first: the members' markers go over it.
    if (view.has_stain) {
        const bbcoop_compass_stain& stain = view.stain;
        StainMarker(draw, ImVec2(mid + half * stain.x, y), stain, stain.pinned ? (stain.x < 0.0f ? -1 : 1) : 0);
    }
    Pings::OnStrip(draw, mid, half, y);
    for (int i = 0; i < view.count; ++i) {
        const bbcoop_compass_marker& marker = view.markers[i];
        const int arrow = marker.pinned ? (marker.x < 0.0f ? -1 : 1) : 0;
        Marker(draw, ImVec2(mid + half * marker.x, y), i, marker, arrow);
    }
}

void Ring(ImDrawList* draw) {
    using Ui::S;
    const ImVec2 mid(game.x + game.w * 0.5f, game.y + game.h * 0.5f);
    const float r = S(150.0f);
    draw->AddCircle(mid, r, Gray(0.18f), 96, S(1.0f));
    if (view.has_stain) {
        const bbcoop_compass_stain& stain = view.stain;
        StainMarker(draw, ImVec2(mid.x + r * std::sin(stain.bearing), mid.y - r * std::cos(stain.bearing)), stain, 0);
    }
    Pings::OnRing(draw, mid, r);
    for (int i = 0; i < view.count; ++i) {
        const bbcoop_compass_marker& marker = view.markers[i];
        const ImVec2 at(mid.x + r * std::sin(marker.bearing), mid.y - r * std::cos(marker.bearing));
        Marker(draw, at, i, marker, 0);
    }
}

void Draw() {
    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    using Ui::S;
    switch (BbSettings::Get().compass_position.load()) {
    case BbSettings::CompassBottom:
        Strip(draw, game.y + game.h - S(150.0f));
        break;
    case BbSettings::CompassReticle:
        Ring(draw);
        break;
    default:
        Strip(draw, game.y + S(52.0f));
        break;
    }
}

} // namespace Compass

/// Kaniel 2026-10-24: team pings. Each member's ping (this player's own too) as a small mark in the
/// compass's light gray, a ring round a dot (the game has no icon of its own for one), with the
/// sender's character name and how far it is: over its spot in the world while it is in the
/// picture, at the picture's edge with a chevron its way while it is not; on the compass (this
/// map's); on the map (every map's, the area named when it is not this player's). It fades out over
/// its last moment.
namespace Pings {

bbcoop_pings view{}; // present thread: as Visible() read it last
bool shown = false;
BbPartyLayout::Rect game{};

bool Read() {
    const bool on = BbSettings::Get().team_pings;
    bbcoop_set_team_pings(on ? 1 : 0);
    shown = on && bbcoop_pings_view(&view) != 0;
    if (!shown) {
        view = {};
    }
    return shown;
}

bool OnCompass() {
    if (!shown || !view.has_heading) {
        return false;
    }
    for (int i = 0; i < view.count; ++i) {
        if (view.pings[i].here) {
            return true;
        }
    }
    return false;
}

const char* NameOf(const bbcoop_ping& ping) {
    return ping.name[0] != '\0' ? ping.name : Ui::T("Hunter", "Охотник"); // never an online id
}

float Alpha(const bbcoop_ping& ping) {
    return std::clamp(ping.seconds_left / 1.5f, 0.0f, 1.0f);
}

/// Kaniel 2026-10-24 (after the first pictures: "Bolder + dark outline"): everything of a ping
/// has a soft dark edge, so it reads on a bright scene too.
ImU32 Edge(float alpha) {
    return Compass::Faded(0.02f, 0.02f, 0.02f, 0.9f * alpha);
}

/// Authentic Bloodborne metallic echo ring + subtle warm glow for 3D & compass pings.
void Mark(ImDrawList* draw, ImVec2 at, float r, float alpha) {
    using Ui::S;
    using GPiece = BbGrimoireArt::Piece;
    if (BbGrimoireArt::Has(GPiece::HudRingMetal)) {
        if (BbGrimoireArt::Has(GPiece::AmberGlow)) {
            const float gr = r * 1.9f;
            BbGrimoireArt::DrawPiece(draw, GPiece::AmberGlow, ImVec2(at.x - gr, at.y - gr),
                                     ImVec2(at.x + gr, at.y + gr), alpha * 0.55f);
        }
        const float mr = r * 1.35f;
        BbGrimoireArt::DrawPiece(draw, GPiece::HudRingMetal, ImVec2(at.x - mr, at.y - mr),
                                 ImVec2(at.x + mr, at.y + mr), alpha * 0.95f);
        const float d = r * 0.42f;
        draw->AddQuadFilled(ImVec2(at.x, at.y - d), ImVec2(at.x + d, at.y), ImVec2(at.x, at.y + d),
                            ImVec2(at.x - d, at.y), Compass::Gray(alpha));
    } else {
        draw->AddCircle(at, r, Edge(alpha), 32, S(6.0f));
        draw->AddCircleFilled(at, r * 0.32f + S(1.5f), Edge(alpha), 16);
        draw->AddCircle(at, r, Compass::Gray(alpha), 32, S(3.0f));
        draw->AddCircleFilled(at, r * 0.32f, Compass::Gray(alpha), 16);
    }
}

/// A chevron beside a mark of radius `r`, pointing `angle` (radians on the screen, 0 right).
void Chevron(ImDrawList* draw, ImVec2 at, float r, float angle, float alpha) {
    using Ui::S;
    const ImVec2 dir(std::cos(angle), std::sin(angle)), side(-dir.y, dir.x);
    const float h = S(7.0f);
    const ImVec2 base(at.x + dir.x * (r + S(5.0f)), at.y + dir.y * (r + S(5.0f)));
    const ImVec2 a(base.x + side.x * h, base.y + side.y * h), b(base.x + dir.x * h, base.y + dir.y * h),
        c(base.x - side.x * h, base.y - side.y * h);
    draw->AddTriangle(a, b, c, Edge(alpha), S(3.0f));
    draw->AddTriangleFilled(a, b, c, Compass::Gray(0.95f * alpha));
}

/// A ping's words in the gray with a dark edge all round; `align` as Party::Text's.
void Words(ImDrawList* draw, float size, ImVec2 at, float alpha, const char* text, float align) {
    const ImVec2 extent = sans_font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
    at.x = std::floor(at.x - extent.x * align);
    const float d = std::max(1.0f, size * 0.1f);
    for (const ImVec2 off : {ImVec2(-d, 0), ImVec2(d, 0), ImVec2(0, -d), ImVec2(0, d), ImVec2(-d, -d), ImVec2(d, -d),
                             ImVec2(-d, d), ImVec2(d, d)}) {
        draw->AddText(sans_font, size, ImVec2(at.x + off.x, at.y + off.y), Edge(alpha), text);
    }
    draw->AddText(sans_font, size, at, Compass::Gray(0.97f * alpha), text);
}

/// Its words: the sender's name and how far it is (`distance`), else the area it is in (may be "").
std::string Label(const bbcoop_ping& ping, bool distance, const std::string& area) {
    char line[128];
    bbcoop_ping_label(NameOf(ping), distance ? 1 : 0, ping.distance, area.c_str(), line, sizeof(line));
    return line;
}

/// In the world: this map's pings over their spots, or at the picture's edge.
void Draw() {
    using Ui::S;
    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    for (int i = 0; i < view.count; ++i) {
        const bbcoop_ping& ping = view.pings[i];
        if (!ping.here || !ping.on_screen) {
            continue;
        }
        const float alpha = Alpha(ping), r = S(10.0f);
        ImVec2 at(game.x + ping.screen_x * game.w, game.y + ping.screen_y * game.h);
        // Pinned at the top, it stays under the compass and the counters there (the second
        // pictures: it sat on the compass's strip).
        if (ping.pinned) {
            at.y = std::max(at.y, game.y + S(115.0f));
        }
        Mark(draw, at, r, alpha);
        if (ping.pinned) {
            Chevron(draw, at, r, ping.arrow, alpha);
        }
        // Its words over it; under it while its arrow points up (the arrow takes the place over it).
        const std::string line = Label(ping, true, "");
        const bool under = ping.pinned && std::sin(ping.arrow) < -0.3f;
        Words(draw, S(17.0f), ImVec2(at.x, under ? at.y + r + S(5.0f) : at.y - r - S(26.0f)), alpha, line.c_str(), 0.5f);
    }
}

/// On the compass: the mark, its words over the strip (the members' go under it).
void OnCompassAt(ImDrawList* draw, ImVec2 at, const bbcoop_ping& ping, int arrow) {
    using Ui::S;
    const float alpha = Alpha(ping), r = S(8.0f);
    Mark(draw, at, r, alpha);
    if (arrow != 0) {
        Chevron(draw, at, r, arrow < 0 ? 3.14159265f : 0.0f, alpha);
    }
    const std::string line = Label(ping, true, "");
    Words(draw, S(15.0f), ImVec2(at.x, at.y - r - S(23.0f)), alpha, line.c_str(), 0.5f);
}

void OnStrip(ImDrawList* draw, float mid, float half, float y) {
    for (int i = 0; shown && i < view.count; ++i) {
        const bbcoop_ping& ping = view.pings[i];
        if (ping.here) {
            OnCompassAt(draw, ImVec2(mid + half * ping.strip_x, y), ping,
                        ping.strip_pinned ? (ping.strip_x < 0.0f ? -1 : 1) : 0);
        }
    }
}

void OnRing(ImDrawList* draw, ImVec2 mid, float r) {
    for (int i = 0; shown && i < view.count; ++i) {
        const bbcoop_ping& ping = view.pings[i];
        if (ping.here) {
            OnCompassAt(draw, ImVec2(mid.x + r * std::sin(ping.bearing), mid.y - r * std::cos(ping.bearing)), ping, 0);
        }
    }
}

} // namespace Pings

/// Kaniel 2026-10-17: a cutscene every party member on the map sees is skipped once all of them
/// voted (Options, CutsceneVote): how many want to, low in the picture while someone does.
namespace SkipVote {

int want = 0, watching = 0; // present thread: as Visible() read it last
bool shown = false;
BbPartyLayout::Rect game{};

bool Read() {
    shown = bbcoop_cutscene_vote(&want, &watching) != 0;
    return shown;
}

void Draw() {
    using Ui::S;
    using Ui::T;
    char line[96];
    std::snprintf(line, sizeof line, T("%d of %d want to skip", "%d из %d хотят пропустить"), want,
                  watching);
    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    const BbPartyLayout::Rect stage = BbPartyLayout::Stage(game); // the game's 16:9 screen
    const float mid = stage.x + stage.w * 0.5f, y = stage.y + stage.h * 0.86f;
    ImFont* font = MenuArt::Font();
    const float w = S(380.0f);
    const ImU32 band = Party::Rgba(0.02f, 0.02f, 0.02f, 0.56f), clear = Party::Rgba(0, 0, 0, 0);
    draw->AddRectFilledMultiColor(ImVec2(mid - w * 0.5f, y - S(10.0f)), ImVec2(mid, y + S(32.0f)),
                                  clear, band, band, clear);
    draw->AddRectFilledMultiColor(ImVec2(mid, y - S(10.0f)), ImVec2(mid + w * 0.5f, y + S(32.0f)),
                                  band, clear, clear, band);
    Party::Text(draw, font, S(20.0f), ImVec2(mid, y), Ui::Plain(0.95f), line, 0.5f);
    if (BbGrimoireArt::Has(BbGrimoireArt::Piece::DividerOrn)) {
        const float dh = S(20.0f), dw = dh * (356.0f / 32.0f);
        BbGrimoireArt::DrawPiece(draw, BbGrimoireArt::Piece::DividerOrn,
                                 ImVec2(mid - dw * 0.5f, y + S(26.0f)),
                                 ImVec2(mid + dw * 0.5f, y + S(26.0f) + dh), 0.70f);
    }
    // Kaniel 2026-10-19: which button votes, as the game's icon.
    const Ui::Keys::Hint keys[] = {{"Options", nullptr, T("Skip", "Пропустить")}};
    ImGui::PushFont(font, 18.0f);
    Ui::Keys::Guide(draw, keys, stage.x, stage.x + stage.w, y + S(62.0f));
    ImGui::PopFont();
}

} // namespace SkipVote

/// Invasions (docs/INVASIONS.md): "An invader approaches" with its countdown to the invaded team,
/// the search and the trip to the invader, and how it ended, high in the picture in the party's
/// blood red.
namespace Invasion {

bbcoop_invasion view{}; // present thread: as Visible() read it last
bool shown = false;
BbPartyLayout::Rect game{};

bool Read() {
    shown = bbcoop_invasion_view(&view) != 0;
    return shown;
}

/// How it ended, as the side that reads it sees it.
const char* EndLine() {
    using Ui::T;
    switch (view.reason) {
    case BBCOOP_INVASION_INVADER_DIED:
        return view.role == BBCOOP_INVASION_TARGET ? T("Invader defeated", "Захватчик повержен")
                                                   : T("You were defeated", "Вы повержены");
    case BBCOOP_INVASION_TARGET_KILLED:
    case BBCOOP_INVASION_PARTY_WIPED:
        return view.role == BBCOOP_INVASION_TARGET ? T("The invader prevailed", "Захватчик победил")
                                                   : T("Your prey has fallen", "Ваша добыча пала");
    case BBCOOP_INVASION_NOT_FOUND:
        return T("No world to invade was found", "Мир для вторжения не найден");
    case BBCOOP_INVASION_REFUSED:
        return T("The server refused the invasion", "Сервер отказал во вторжении");
    default:
        return T("The invasion is over", "Вторжение окончено");
    }
}

void Draw() {
    using Ui::S;
    using Ui::T;
    char line[160];
    const bool target = view.role == BBCOOP_INVASION_TARGET;
    switch (view.phase) {
    case BBCOOP_INVASION_SEARCHING:
        std::snprintf(line, sizeof line, "%s", T("Looking for a world to invade", "Поиск мира для вторжения"));
        break;
    case BBCOOP_INVASION_APPROACHING:
        std::snprintf(line, sizeof line,
                      target ? T("An invader approaches: %d", "Приближается захватчик: %d")
                             : T("Invading in %d", "Вторжение через %d"),
                      view.seconds);
        break;
    case BBCOOP_INVASION_ACTIVE:
        std::snprintf(line, sizeof line,
                      target ? T("Invaded by %s", "Вторжение: %s") : T("Invading the world of %s", "Вторжение в мир: %s"),
                      view.name);
        break;
    case BBCOOP_INVASION_RETURNING:
        std::snprintf(line, sizeof line, "%s", T("Returning home", "Возвращение домой"));
        break;
    default:
        std::snprintf(line, sizeof line, "%s", EndLine());
        break;
    }
    ImDrawList* draw = ImGui::GetBackgroundDrawList();
    ImFont* font = MenuArt::Font();
    const float mid = game.x + game.w * 0.5f, y = game.y + game.h * 0.16f;
    const float sz = S(26.0f);
    const ImVec2 ts = font->CalcTextSizeA(sz, FLT_MAX, 0.0f, line);
    const float bw = ts.x + S(160.0f);
    const ImU32 band = Party::Rgba(0.04f, 0.01f, 0.01f, 0.65f), clear = Party::Rgba(0, 0, 0, 0);
    draw->AddRectFilledMultiColor(ImVec2(mid - bw * 0.5f, y - S(10.0f)), ImVec2(mid, y + ts.y + S(14.0f)),
                                  clear, band, band, clear);
    draw->AddRectFilledMultiColor(ImVec2(mid, y - S(10.0f)), ImVec2(mid + bw * 0.5f, y + ts.y + S(14.0f)),
                                  band, clear, clear, band);
    using GPiece = BbGrimoireArt::Piece;
    if (BbGrimoireArt::Has(GPiece::CrimsonGlow)) {
        const float gr = S(58.0f);
        BbGrimoireArt::DrawPiece(draw, GPiece::CrimsonGlow,
                                 ImVec2(mid - ts.x * 0.5f - S(26.0f) - gr * 0.5f, y + ts.y * 0.5f - gr * 0.5f),
                                 ImVec2(mid - ts.x * 0.5f - S(26.0f) + gr * 0.5f, y + ts.y * 0.5f + gr * 0.5f), 0.55f);
    }
    if (BbGrimoireArt::Has(GPiece::IconSinister)) {
        const float bh = S(32.0f);
        const float bx = mid - ts.x * 0.5f - S(26.0f);
        const float by = y + ts.y * 0.5f;
        BbGrimoireArt::DrawPiece(draw, GPiece::IconSinister,
                                 ImVec2(bx - bh * 0.5f, by - bh * 0.5f),
                                 ImVec2(bx + bh * 0.5f, by + bh * 0.5f), 0.95f);
    }
    Party::Text(draw, font, sz, ImVec2(mid, y), Party::Blood(0.96f), line, 0.5f);
    if (BbGrimoireArt::Has(GPiece::DividerOrn)) {
        const float dh = S(26.0f), dw = dh * (356.0f / 32.0f);
        BbGrimoireArt::DrawPiece(draw, GPiece::DividerOrn,
                                 ImVec2(mid - dw * 0.5f, y + ts.y + S(6.0f)),
                                 ImVec2(mid + dw * 0.5f, y + ts.y + S(6.0f) + dh), 0.72f,
                                 IM_COL32(215, 110, 100, 255));
    }
}

} // namespace Invasion

/// Kaniel 2026-10-17: the map screen (an Elden Ring style map). The area's picture
/// (BbMapCharts, drawn from the game's map files) on the menus' wall, framed in the game's card
/// art: this player as an arrow turned with the camera, the party members on this map at their
/// spots (their portraits ringed in the compass's light gray, not gold), the lamps lit as small
/// lamps; beside it the area's lit lamps and where each member is. L1 / R1 go through the areas
/// with a lit lamp, Cross on a lamp asks to travel there (BBCOOP_MAP_* says when it can't).
/// Opened by M, the Insert menu's row or the System menu's "Map"; Circle, Escape or M closes it.
namespace Map {
using namespace Ui;

bbcoop_map view{};
bool open = false;
bool was_open = false;
int shut_reads = 0; // frames while shut: the view is read every 120th

struct State {
    uint32_t shown = 0;      // the area on screen
    float cx = 0, cz = 0;    // the world spot in the middle of the picture
    float zoom = 0;          // screen pixels a metre (0: fit the area on first sight)
    int focus = 0;           // the focused lamp row
    int32_t asking = 0;      // the lamp a travel question is open for
    bool ask_yes = true;
    std::string notice;      // why a trip did not start
    double notice_until = 0;
    bool fresh = true;       // just opened: the player's area, centred on the player
    bool placed = false;     // the first reading since it opened came (or a moment passed)
    double opened = 0;
    // Kaniel 2026-10-18 (as Elden Ring's): the cursor over the picture, moved by the left stick (or
    // the mouse); the lit lamp under it, if any (its warp point).
    ImVec2 cursor{-1.0f, -1.0f};
    int32_t hover = 0;
    // Kaniel 2026-10-18 ("sometimes roofs, sometimes floors"): 0 by itself (floors while a roof
    // is over the player), 1 roofs, 2 floors (R3 or F switches).
    int floors = 0;
    // Kaniel 2026-10-19 ("3d map ... as an optional feature"): the picture as a landscape seen
    // from an angle (L3 or V): turned `yaw` radians from north, tilted `pitch` from the ground
    // (pi/2 straight down), round the height `cy` of the middle.
    bool three_d = false;
    float yaw = 0.0f, pitch = 0.87f, cy = NAN;
    // Kaniel 2026-10-19 ("can we prerender it?", "we need just one side"): the side the 3D view
    // is seen from (BbMapArt::ViewOf): from the south, looking north.
    int side = 1;
};
State state;
bool three_d_kept = false; // the 3D view stays on the next time the map opens
bool sides_ready = false;  // the 3D view's pictures of its side are there (else the flat map shows)
bool live_ready = false;   // the live 3D view has the shown area on the GPU
/// The map is shown angled: the 3D view is on and its pictures (or meshes) are there.
bool Angled() {
    return state.three_d && (sides_ready || live_ready);
}
bool Live() {
    return BbSettings::Get().map_3d == BbSettings::Map3dLive;
}

/// An area's picture as a texture.
struct ChartTexture {
    uint32_t map = 0;
    std::shared_ptr<const BbMapArt::Chart> chart;
    ImTextureData* texture = nullptr;
};
/// Kaniel 2026-10-17 ("one big map"), 2026-10-19 ("every map should be just one picture"): the
/// pictures of every area the screen goes through, drawn so far, on one atlas (AtlasOffset).
std::map<uint32_t, ChartTexture> charts;
/// Kaniel 2026-10-19 ("can we prerender it?"): the 3D view's pictures of those areas from the
/// side it is seen from (and the side it turns from), by `map | side`.
std::map<uint32_t, ChartTexture> sides;
std::vector<ImTextureData*> dying;

/// The shown area's picture once it is there; the areas drawn with it (WorldAreas, below).
const ChartTexture* Shown();
std::vector<uint32_t> WorldAreas();

/// The areas of one world share the game's coordinates (their MSBs place them where they stand in
/// it), so the map draws them together: the waking world (Hemwick, Old Yharnam, the Cathedral Ward
/// blocks, Cainhurst, the Forbidden Woods, Yahar'gul, Byrgenwerth), the Nightmare of Mensis, the
/// Nightmare Frontier with the Hunter's Nightmare; the Dream and anything else alone.
int WorldOf(uint32_t map) {
    switch (map >> 24) {
    case 0x16:
    case 0x17:
    case 0x18:
    case 0x19:
    case 0x1b:
    case 0x1c:
    case 0x20:
        return 1;
    case 0x1a:
        return 2;
    case 0x21:
    case 0x22:
    case 0x23:
    case 0x24:
        return 3;
    default:
        return 100 + int(map >> 16);
    }
}

/// Kaniel 2026-10-19 ("every map should be just one picture"): where each world lies on the one
/// picture, in metres added to its own coordinates. The worlds share no coordinates with each
/// other (each is a dream of its own), so they are laid side by side with 150 m between them:
/// the waking world (x -575 to 495, z -492 to 782) in the middle, the Nightmare Frontier and the
/// Hunter's Nightmare (x -770 to 221, z -997 to 47) east of it, the Nightmare of Mensis (x -215
/// to 223, z -122 to 176) north of those, the Hunter's Dream and the Abandoned Old Workshop west.
struct Place {
    float dx = 0.0f, dz = 0.0f;
};
Place AtlasOffset(uint32_t map) {
    switch (WorldOf(map)) {
    case 1:
        return {};
    case 3:
        return {1414.0f, 620.0f};
    case 2:
        return {859.0f, 939.0f};
    default:
        break;
    }
    switch (map >> 16) {
    case 0x1500: // the Hunter's Dream
        return {-793.0f, 145.0f};
    case 0x1501: // the Abandoned Old Workshop
        return {-891.0f, -165.0f};
    default: // anything else (a chalice's): south-west of the waking world
        return {-900.0f, -800.0f};
    }
}

Compass::PortraitTexture portraits[BBCOOP_MAP_MEMBERS];

ImU32 Gray(float alpha = 1.0f) {
    return Party::Rgba(0.85f, 0.85f, 0.82f, alpha);
}
ImU32 LampLight(float alpha = 1.0f) {
    return Party::Rgba(1.0f, 0.80f, 0.48f, alpha);
}

/// Kaniel 2026-10-18 (fog of war, as Elden Ring's): only what this character has walked near (40 m
/// round its walked cells), round its lit lamps and where it stands shows. Kaniel 2026-10-18 ("only
/// dark fog, not even hidden area of map"): the rest is see-through, so only the screen's dark
/// backing shows there, not even the area's outline. An area whose main bosses are down shows
/// whole. The picture's pixels into `out`.
bool rebuild = false; // the map opened: the pictures are made again with the fog as it is now
/// The height the pictures show the floors at (BbMapArt::FloorView: the player's feet), NaN while
/// they show the roofs.
float drawn_floors = NAN;
void Fogged(const BbMapArt::Chart& chart, uint32_t map, std::uint8_t* out) {
    std::memcpy(out, chart.rgba.data(), chart.rgba.size());
    if (!std::isnan(drawn_floors)) {
        BbMapArt::FloorView(chart, drawn_floors, out);
    }
    if (!BbSettings::Get().map_fog) {
        return; // Kaniel 2026-10-19: the fog turned off in the settings, the whole map shows
    }
    for (int i = 0; i < view.cleared_count; ++i) {
        if (view.cleared[i] == (map & 0xFFFF0000u)) {
            return;
        }
    }
    // The reveal on a coarse grid (2 m), softened, then sampled for each pixel.
    constexpr float Grid = 2.0f, Reveal = 40.0f;
    const float w_m = float(chart.width) / chart.ppm, h_m = float(chart.height) / chart.ppm;
    const int gw = int(w_m / Grid) + 2, gh = int(h_m / Grid) + 2;
    std::vector<float> seen(std::size_t(gw) * std::size_t(gh), 0.0f);
    const auto disc = [&](float x, float z, float radius) {
        const float gx = (x - chart.x0) / Grid, gz = (chart.z1 - z) / Grid, r = radius / Grid;
        for (int y = std::max(0, int(gz - r - 1)); y <= std::min(gh - 1, int(gz + r + 1)); ++y) {
            for (int xx = std::max(0, int(gx - r - 1)); xx <= std::min(gw - 1, int(gx + r + 1)); ++xx) {
                const float d = std::sqrt((float(xx) - gx) * (float(xx) - gx) + (float(y) - gz) * (float(y) - gz));
                const float v = std::clamp((r - d) / (r * 0.35f), 0.0f, 1.0f); // soft rim
                float& cell = seen[std::size_t(y) * std::size_t(gw) + std::size_t(xx)];
                cell = std::max(cell, v);
            }
        }
    };
    static std::vector<int16_t> cells(2 * 65536);
    const int count = bbcoop_map_explored(map, cells.data(), 65536);
    for (int i = 0; i < count; ++i) {
        disc((float(cells[size_t(i) * 2]) + 0.5f) * BBCOOP_MAP_CELL, (float(cells[size_t(i) * 2 + 1]) + 0.5f) * BBCOOP_MAP_CELL,
             Reveal);
    }
    for (int i = 0; i < view.lamp_count; ++i) {
        if (view.lamps[i].lit && view.lamps[i].map == (map & 0xFFFF0000u)) {
            disc(view.lamps[i].x, view.lamps[i].z, 60.0f);
        }
    }
    if (view.has_me && view.map == map) {
        disc(view.x, view.z, Reveal);
    }
    for (int y = 0; y < chart.height; ++y) {
        const float gz = (float(y) / chart.ppm) / Grid;
        for (int x = 0; x < chart.width; ++x) {
            const float gx = (float(x) / chart.ppm) / Grid;
            const int ix = std::min(gw - 2, int(gx)), iz = std::min(gh - 2, int(gz));
            const float fx = gx - float(ix), fz = gz - float(iz);
            const auto at = [&](int a, int b) { return seen[std::size_t(b) * std::size_t(gw) + std::size_t(a)]; };
            const float v = (at(ix, iz) * (1 - fx) + at(ix + 1, iz) * fx) * (1 - fz) +
                            (at(ix, iz + 1) * (1 - fx) + at(ix + 1, iz + 1) * fx) * fz;
            std::uint8_t* px = out + (std::size_t(y) * std::size_t(chart.width) + std::size_t(x)) * 4;
            px[3] = std::uint8_t(float(px[3]) * v);
        }
    }
}

/// Textures for the frame ahead: the shown area's picture once it is drawn, the members'
/// portraits. Before NewFrame, which hands new textures to the backend. (While the screen is shut,
/// Visible asks for the picture of the player's own area, so it is ready when it opens.)
void Refresh() {
    for (auto it = dying.begin(); it != dying.end();) {
        if ((*it)->Status == ImTextureStatus_Destroyed) {
            ImGui::UnregisterUserTexture(*it);
            IM_DELETE(*it);
            it = dying.erase(it);
        } else {
            ++it;
        }
    }
    if (!open) {
        return;
    }
    // Kaniel 2026-10-18 ("sometimes roofs, sometimes floors"): floors where the player stands
    // under a roof (indoors, under a bridge), roofs in the open; R3 or F picks the other.
    float floors = NAN;
    if (view.has_me) {
        bool want = state.floors == 2;
        if (state.floors == 0) {
            const auto mine = BbMapCharts::Get(view.map);
            want = mine && BbMapArt::UnderRoof(*mine, view.x, view.y, view.z);
        }
        floors = want ? view.y : NAN;
    }
    const bool same_floors = std::isnan(floors) ? std::isnan(drawn_floors)
                                                : !std::isnan(drawn_floors) && std::abs(floors - drawn_floors) < 1.0f;
    static bool drawn_fog = true; // the fog setting the pictures were made with
    if (drawn_fog != BbSettings::Get().map_fog) {
        drawn_fog = BbSettings::Get().map_fog;
        rebuild = true;
    }
    if ((rebuild || !same_floors) && view.lamp_count > 0) { // once the first reading since opening is in
        if (!same_floors) {
            drawn_floors = floors;
            if (std::isnan(floors)) {
                std::printf("Map: shows the roofs\n");
            } else {
                std::printf("Map: shows the floors at %.1f m\n", floors);
            }
        }
        rebuild = false;
        for (auto& [map, c] : charts) {
            if (c.texture != nullptr) {
                c.texture->WantDestroyNextFrame = true;
                dying.push_back(c.texture);
            }
        }
        charts.clear();
    }
    for (int i = 0; i < view.member_count; ++i) {
        Compass::RefreshPortrait(portraits[i], view.members[i].board);
    }
    // Every area the screen goes through, as they are drawn (the shown area's asked for first).
    const auto world = WorldAreas();
    for (auto it = charts.begin(); it != charts.end();) {
        if (std::find(world.begin(), world.end(), it->first) == world.end()) {
            if (it->second.texture != nullptr) {
                it->second.texture->WantDestroyNextFrame = true;
                dying.push_back(it->second.texture);
            }
            it = charts.erase(it);
        } else {
            ++it;
        }
    }
    std::vector<uint32_t> order{state.shown};
    for (const uint32_t map : world) {
        if (map != state.shown) {
            order.push_back(map);
        }
    }
    for (const uint32_t map : order) {
        if (map == 0 || charts.contains(map)) {
            continue;
        }
        auto chart = BbMapCharts::Get(map);
        if (!chart) {
            continue;
        }
        ChartTexture& slot = charts[map];
        slot = {map, chart, IM_NEW(ImTextureData)()};
        slot.texture->Create(ImTextureFormat_RGBA32, chart->width, chart->height);
        Fogged(*chart, map, static_cast<std::uint8_t*>(slot.texture->GetPixels()));
        ImGui::RegisterUserTexture(slot.texture);
    }
    // The 3D view's pictures: of the areas drawn above, from its side and the one it turns from;
    // the others go.
    for (auto it = sides.begin(); it != sides.end();) {
        const int side = int(it->first & 7u);
        const bool wanted = state.three_d && charts.contains(it->first & ~7u) && side == state.side;
        if (!wanted) {
            if (it->second.texture != nullptr) {
                it->second.texture->WantDestroyNextFrame = true;
                dying.push_back(it->second.texture);
            }
            it = sides.erase(it);
        } else {
            ++it;
        }
    }
    if (!BbSettings::Get().map_3d) {
        state.three_d = false;
    }
    const bool live = BbSettings::Get().map_3d == BbSettings::Map3dLive;
    // Only build and upload 3D meshes once 3D view is actually toggled on, keeping 2D mode
    // zero-cost in VRAM/CPU while allowing instant V / L3 3D activation right from the map.
    if (live && state.three_d) {
        for (const uint32_t map : order) {
            if (map != 0 && charts.contains(map) && !BbMap3d::Has(map)) {
                if (const auto mesh = BbMapCharts::GetMesh(map)) {
                    const Place p = AtlasOffset(map);
                    BbMap3d::Upload(map, mesh, charts[map].chart, p.dx, p.dz);
                }
            }
        }
    } else if (!live) {
        BbMap3d::Clear();
    }
    // Kaniel 2026-10-19 ("now it shows this state with boxes"): with the 3D map on, the areas on
    // screen are drawn for it ahead, while the flat map is up.
    if (BbSettings::Get().map_3d == BbSettings::Map3dPrerendered) {
        for (const uint32_t map : order) {
            if (map != 0 && charts.contains(map)) {
                BbMapCharts::Get(map | uint32_t(state.side));
            }
        }
    }
    if (state.three_d && !live) {
        for (const uint32_t map : order) {
            {
                const uint32_t key = map | uint32_t(state.side);
                if (map == 0 || !charts.contains(map) || sides.contains(key)) {
                    continue;
                }
                auto chart = BbMapCharts::Get(key);
                if (!chart) {
                    continue;
                }
                ChartTexture& slot = sides[key];
                slot = {map, chart, IM_NEW(ImTextureData)()};
                slot.texture->Create(ImTextureFormat_RGBA32, chart->width, chart->height);
                std::memcpy(slot.texture->GetPixels(), chart->rgba.data(), chart->rgba.size());
                ImGui::RegisterUserTexture(slot.texture);
            }
        }
    }
    sides_ready = false;
    for (const auto& [key, side_chart] : sides) {
        sides_ready = sides_ready || (int(key & 7u) == state.side && side_chart.texture != nullptr);
    }
    // The live view is ready once the area shown is on the GPU.
    live_ready = live && BbMap3d::Has(state.shown);
}

const ChartTexture* Shown() {
    const auto found = charts.find(state.shown);
    return found != charts.end() && found->second.texture != nullptr ? &found->second : nullptr;
}

std::string AreaName(uint32_t map) {
    std::string name = BbMapCharts::AreaName(bbcoop_map_area_name_id(map));
    if (name.empty()) {
        char fallback[24];
        std::snprintf(fallback, sizeof(fallback), "m%02u_%02u", (map >> 24) & 0xFF, (map >> 16) & 0xFF);
        name = fallback;
    }
    return name;
}

/// The areas the screen goes through: each with a lit lamp, and the player's own. Kaniel 2026-10-19
/// ("I lifted fog of war. why don't I see the whole map? only yaharnam"): with the fog off, every
/// area with a lamp, lit or not.
std::vector<uint32_t> Areas() {
    std::vector<uint32_t> areas;
    const auto add = [&](uint32_t map) {
        if (map != 0 && std::find(areas.begin(), areas.end(), map) == areas.end()) {
            areas.push_back(map);
        }
    };
    add(view.map);
    const bool fog = BbSettings::Get().map_fog;
    for (int i = 0; i < view.lamp_count; ++i) {
        if (view.lamps[i].lit || !fog) {
            add(view.lamps[i].map);
        }
    }
    std::sort(areas.begin(), areas.end());
    return areas;
}

/// The areas drawn with the shown one: all of Areas(), each world where AtlasOffset puts it.
std::vector<uint32_t> WorldAreas() {
    std::vector<uint32_t> world = Areas();
    if (std::find(world.begin(), world.end(), state.shown) == world.end() && state.shown != 0) {
        world.push_back(state.shown);
    }
    // Kaniel 2026-10-24: the areas the team's pings are on.
    for (int i = 0; i < Pings::view.count; ++i) {
        const uint32_t map = Pings::view.pings[i].map;
        if (map != 0 && std::find(world.begin(), world.end(), map) == world.end()) {
            world.push_back(map);
        }
    }
    return world;
}

/// The shown area's lit lamps, in their order.
std::vector<const bbcoop_map_lamp*> LitLamps() {
    std::vector<const bbcoop_map_lamp*> lamps;
    for (int i = 0; i < view.lamp_count; ++i) {
        if (view.lamps[i].lit && view.lamps[i].map == state.shown) {
            lamps.push_back(&view.lamps[i]);
        }
    }
    return lamps;
}

const char* BlockText(int block) {
    switch (block) {
    case BBCOOP_MAP_NOT_LIT:
        return T("That lamp is not lit", "Эта лампа не зажжена");
    case BBCOOP_MAP_NOT_IN_WORLD:
        return T("Not now", "Не сейчас");
    case BBCOOP_MAP_DOWN:
        return T("Not while you are down", "Нельзя, пока вы повержены");
    case BBCOOP_MAP_BOSS:
        return T("Not during a boss fight", "Нельзя во время битвы с боссом");
    case BBCOOP_MAP_TRAVELLING:
        return T("Already travelling", "Уже в пути");
    default:
        return "";
    }
}

/// The view's transform: atlas (x, z) to the screen inside `box`; in the 3D view the spot turned
/// by the yaw and seen from the pitch, its height `y` (metres; NaN: the middle's) lifting it.
struct Frame {
    ImVec2 p0, p1;
    ImVec2 Mid() const { return ImVec2((p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f); }
    ImVec2 Screen(float x, float z, float y = NAN) const {
        const ImVec2 m = Mid();
        if (!Angled()) {
            return ImVec2(m.x + (x - state.cx) * state.zoom, m.y - (z - state.cz) * state.zoom);
        }
        const float dx = x - state.cx, dz = z - state.cz;
        const float c = std::cos(state.yaw), s = std::sin(state.yaw);
        const float u = dx * c - dz * s, v = dx * s + dz * c; // right, ahead
        const float up = std::isnan(y) ? 0.0f : y - (std::isnan(state.cy) ? 0.0f : state.cy);
        return ImVec2(m.x + u * state.zoom,
                      m.y - (v * std::sin(state.pitch) + up * std::cos(state.pitch)) * state.zoom);
    }
    /// An area's own spot, where its world lies on the atlas.
    ImVec2 At(uint32_t map, float x, float z, float y = NAN) const {
        const Place p = AtlasOffset(map);
        return Screen(x + p.dx, z + p.dz, y);
    }
    /// A move of the picture by (sx, sy) screen pixels, in atlas metres.
    std::array<float, 2> Metres(float sx, float sy) const {
        if (!Angled()) {
            return {sx / state.zoom, -sy / state.zoom};
        }
        const float u = sx / state.zoom, v = -sy / state.zoom / std::max(0.2f, std::sin(state.pitch));
        const float c = std::cos(state.yaw), s = std::sin(state.yaw);
        return {u * c + v * s, -u * s + v * c};
    }
};

/// The zoom that fits the whole picture in the frame.
float FitZoom(const Frame& frame, const BbMapArt::Chart& chart) {
    const float w = float(chart.width) / chart.ppm, h = float(chart.height) / chart.ppm;
    return std::min((frame.p1.x - frame.p0.x) / w, (frame.p1.y - frame.p0.y) / h) * 0.95f;
}

void CentreOnChart(uint32_t map, const BbMapArt::Chart& chart) {
    const Place p = AtlasOffset(map);
    state.cx = chart.x0 + float(chart.width) / chart.ppm * 0.5f + p.dx;
    state.cz = chart.z1 - float(chart.height) / chart.ppm * 0.5f + p.dz;
}

/// The atlas's extent of the pictures drawn so far: x0, x1, z0, z1.
std::array<float, 4> AtlasExtent() {
    float x0 = FLT_MAX, x1 = -FLT_MAX, z0 = FLT_MAX, z1 = -FLT_MAX;
    for (const auto& [map, c] : charts) {
        const BbMapArt::Chart& chart = *c.chart;
        const Place p = AtlasOffset(map);
        x0 = std::min(x0, chart.x0 + p.dx), x1 = std::max(x1, chart.x0 + float(chart.width) / chart.ppm + p.dx);
        z0 = std::min(z0, chart.z1 - float(chart.height) / chart.ppm + p.dz), z1 = std::max(z1, chart.z1 + p.dz);
    }
    return {x0, x1, z0, z1};
}

/// The picture's top (BbMapArt::Chart::Storeys) at an atlas spot; NaN where nothing is drawn.
float TopAt(float x, float z) {
    for (const auto& [map, c] : charts) {
        const BbMapArt::Chart& chart = *c.chart;
        const BbMapArt::Chart::Storeys& s = chart.storeys;
        const Place p = AtlasOffset(map);
        const auto [px, py] = chart.PixelOf(x - p.dx, z - p.dz);
        const int cx = int(std::floor(px)) / BbMapArt::Chart::FloorCell, cy = int(std::floor(py)) / BbMapArt::Chart::FloorCell;
        if (px >= 0 && py >= 0 && cx < s.width && cy < s.height) {
            const int16_t top = s.roof[size_t(cy) * size_t(s.width) + size_t(cx)];
            if (top != BbMapArt::Chart::NoHeight) {
                return float(top) / 10.0f;
            }
        }
    }
    return NAN;
}

/// Kaniel 2026-10-24: the boxes (x0, y0, x1, y1) of the names drawn on the picture this frame, for
/// the pings' words to keep off.
std::vector<float> name_boxes;
void NoteName(ImFont* font, float size, ImVec2 at, const char* text, float align) {
    const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
    const float x0 = at.x - extent.x * align;
    name_boxes.insert(name_boxes.end(), {x0, at.y, x0 + extent.x, at.y + extent.y});
}

/// A small lamp: its post and its glowing head; `focused` rings it.
void LampMark(ImDrawList* draw, ImVec2 at, bool focused, float pulse) {
    const float r = S(7.0f);
    draw->AddCircleFilled(at, r * 2.4f, LampLight(0.10f + 0.06f * pulse), 24);
    draw->AddRectFilled(ImVec2(at.x - S(1.2f), at.y), ImVec2(at.x + S(1.2f), at.y + r * 1.6f), Party::Iron(0.95f));
    draw->AddCircleFilled(at, r, Party::Rgba(0.10f, 0.07f, 0.05f, 0.9f), 20);
    draw->AddCircleFilled(at, r * 0.68f, LampLight(0.95f), 20);
    if (focused) {
        draw->AddCircle(at, r * 2.0f + S(2.0f) * pulse, Gold(0.95f), 32, S(2.0f));
    }
}

/// This player: an arrow turned to the camera's heading (0 north, turning right toward east).
void PlayerMark(ImDrawList* draw, ImVec2 at) {
    const float h = view.has_heading ? view.heading : 0.0f;
    const ImVec2 dir(std::sin(h), -std::cos(h)), side(-dir.y, dir.x);
    const float len = S(15.0f), wid = S(9.0f);
    const ImVec2 tip(at.x + dir.x * len, at.y + dir.y * len);
    const ImVec2 back(at.x - dir.x * len * 0.45f, at.y - dir.y * len * 0.45f);
    const ImVec2 l(back.x - dir.x * S(4.0f) + side.x * wid, back.y - dir.y * S(4.0f) + side.y * wid);
    const ImVec2 r(back.x - dir.x * S(4.0f) - side.x * wid, back.y - dir.y * S(4.0f) - side.y * wid);
    draw->AddCircleFilled(at, S(15.0f), Party::Rgba(0, 0, 0, 0.35f), 24);
    draw->AddQuadFilled(tip, l, back, r, Party::Rgba(0.97f, 0.96f, 0.92f, 1.0f));
    draw->AddQuad(tip, l, back, r, Party::Rgba(0.05f, 0.04f, 0.03f, 0.9f), S(1.5f));
}

/// A party member: its portrait (or initial) in a dark disc, ringed in light gray; red while down.
void MemberMark(ImDrawList* draw, ImVec2 at, int index, bool label = true) {
    const bbcoop_map_member& m = view.members[index];
    const bool down = m.vital == BBCOOP_VITAL_DOWN, dead = m.vital == BBCOOP_VITAL_DEAD;
    const float r = S(13.0f);
    draw->AddCircleFilled(ImVec2(at.x + S(1.0f), at.y + S(1.5f)), r + S(1.5f), Party::Rgba(0, 0, 0, 0.55f), 32);
    draw->AddCircleFilled(at, r, Party::Rgba(0.06f, 0.05f, 0.05f, 0.92f), 32);
    const char* name = m.name[0] != '\0' ? m.name : Ui::T("Hunter", "Охотник"); // never an online id
    const Compass::PortraitTexture& face = portraits[index];
    if (face.has && face.member == m.board && !dead) {
        const float f = r - S(1.0f);
        draw->AddImage(face.texture->GetTexRef(), ImVec2(at.x - f, at.y - f), ImVec2(at.x + f, at.y + f));
    } else {
        const std::string initial = Compass::Initial(name);
        const float size = S(17.0f);
        const ImVec2 extent = serif_font->CalcTextSizeA(size, FLT_MAX, 0.0f, initial.c_str());
        Party::Text(draw, serif_font, size, ImVec2(at.x, at.y - extent.y * 0.5f), Gray(dead ? 0.5f : 1.0f),
                    initial.c_str(), 0.5f);
    }
    draw->AddCircle(at, r, down ? Party::Blood(0.95f) : Gray(dead ? 0.5f : 1.0f), 32, S(2.0f));
    if (label) {
        Party::Text(draw, sans_font, S(14.0f), ImVec2(at.x, at.y + r + S(3.0f)), Gray(0.95f), name, 0.5f);
        NoteName(sans_font, S(14.0f), ImVec2(at.x, at.y + r + S(3.0f)), name, 0.5f);
    }
}

/// Kaniel 2026-10-20: this player's bloodstain: the compass's drop and its echoes under it.
void StainMark(ImDrawList* draw, const bbcoop_map_stain& stain, ImVec2 at) {
    const float r = S(12.0f);
    Compass::Drop(draw, at, r, Gray(0.95f), Party::Rgba(0, 0, 0, 0.55f));
    char echoes[16];
    std::snprintf(echoes, sizeof(echoes), "%d", int(stain.echoes));
    Party::Text(draw, sans_font, S(13.0f), ImVec2(at.x, at.y + r + S(3.0f)), Gray(0.9f), echoes, 0.5f);
}

/// The picture with its marks, inside the game's card art.
void DrawPicture(ImDrawList* draw, const Frame& frame, const std::vector<const bbcoop_map_lamp*>& lamps,
                 float pulse) {
    MenuArt::Nine(draw, MenuArt::Card, ImVec2(frame.p0.x - S(14.0f), frame.p0.y - S(14.0f)),
                  ImVec2(frame.p1.x + S(14.0f), frame.p1.y + S(14.0f)), 14.0f, S(12.0f), 0.95f);
    draw->AddRectFilled(frame.p0, frame.p1, Party::Rgba(0.045f, 0.040f, 0.035f, 0.92f));
    draw->PushClipRect(frame.p0, frame.p1, true);
    name_boxes.clear();
    if (const ChartTexture* shown = Shown()) {
        // The world's other areas under the shown one, a little darker; the shown one over them.
        const auto picture = [&](const ChartTexture& c, float tone) {
            const BbMapArt::Chart& chart = *c.chart;
            const ImVec2 a = frame.At(c.map, chart.x0, chart.z1);
            const ImVec2 b = frame.At(c.map, chart.x0 + float(chart.width) / chart.ppm,
                                      chart.z1 - float(chart.height) / chart.ppm);
            draw->AddImage(c.texture->GetTexRef(), a, b, ImVec2(0, 0), ImVec2(1, 1), Party::Rgba(tone, tone, tone, 1.0f));
        };
        // Kaniel 2026-10-19 ("can we prerender it?"): each area's picture from the side the 3D
        // view is seen from, placed by the view's own frame (BbMapArt::ToView) and its world's
        // place on the atlas.
        const auto side_picture = [&](int side, float alpha) {
            const BbMapArt::ObliqueView seen = BbMapArt::ViewOf(side);
            const float c = std::cos(seen.yaw), s = std::sin(seen.yaw), sp = std::sin(seen.pitch),
                        cp = std::cos(seen.pitch);
            const float cy = std::isnan(state.cy) ? 0.0f : state.cy;
            const float uc = state.cx * c - state.cz * s, wc = (state.cx * s + state.cz * c) * sp + cy * cp;
            std::vector<std::pair<float, const ChartTexture*>> drawn;
            for (const auto& [key, side_chart] : sides) {
                if (int(key & 7u) == side && side_chart.texture != nullptr) {
                    const BbMapArt::Chart& chart = *side_chart.chart;
                    // Far areas first: the top of a picture lies furthest away.
                    drawn.push_back({chart.z1, &side_chart});
                }
            }
            std::sort(drawn.begin(), drawn.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            const ImVec2 m = frame.Mid();
            for (const auto& [far, side_chart] : drawn) {
                const BbMapArt::Chart& chart = *side_chart->chart;
                const Place p = AtlasOffset(side_chart->map);
                const float du = p.dx * c - p.dz * s, dw = (p.dx * s + p.dz * c) * sp;
                const ImVec2 a(m.x + (chart.x0 + du - uc) * state.zoom, m.y - (chart.z1 + dw - wc) * state.zoom);
                const ImVec2 b(a.x + float(chart.width) / chart.ppm * state.zoom,
                               a.y + float(chart.height) / chart.ppm * state.zoom);
                const float tone = side_chart->map == state.shown ? 1.0f : 0.62f;
                draw->AddImage(side_chart->texture->GetTexRef(), a, b, ImVec2(0, 0), ImVec2(1, 1),
                               Party::Rgba(tone, tone, tone, alpha));
            }
            return !drawn.empty();
        };
        bool sides_shown = state.three_d && !Live() && side_picture(state.side, 1.0f);
        if (state.three_d && Live() && live_ready) {
            // Kaniel 2026-10-19 (live 3D): the models drawn this frame on the GPU, with this camera.
            ImVec2 uv1(1, 1);
            const ImTextureRef live_picture = BbMap3d::Request(
                BbMap3d::Camera{frame.p0.x, frame.p0.y, frame.p1.x, frame.p1.y, state.cx,
                                std::isnan(state.cy) ? 0.0f : state.cy, state.cz, state.yaw, state.pitch, state.zoom},
                uv1);
            if (live_picture.GetTexID() != ImTextureID_Invalid) {
                draw->AddImage(live_picture, frame.p0, frame.p1, ImVec2(0, 0), uv1);
                sides_shown = true;
            }
        }
        const bool preparing = state.three_d && !sides_shown;
        if (preparing) {
            // Hide the 2D flat map cleanly while switching to 3D so the loading text never
            // overlaps the 2D chart or its markers.
            ImGui::PushFont(MenuArt::Font(), 24.0f);
            const uint32_t fail_key = Live() ? (state.shown | 7u) : (state.shown | uint32_t(state.side));
            const bool failed_3d = BbMapCharts::Failed(fail_key);
            const std::string text = failed_3d
                ? std::string(T("3D view unavailable for this area", "3D-вид недоступен для этой области"))
                : std::string(T("Preparing the 3D view", "Готовится 3D-вид")) +
                      std::string(int(ImGui::GetTime() * 2.0) % 4, '.');
            const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
            const ImVec2 m = frame.Mid();
            draw->AddText(ImVec2(m.x - ts.x * 0.5f, m.y - ts.y * 0.5f), failed_3d ? Dim() : Plain(0.88f), text.c_str());
            ImGui::PopFont();
        } else {
            if (!sides_shown) {
                for (const auto& [map, c] : charts) {
                    if (map != state.shown && c.texture != nullptr) {
                        picture(c, 0.62f);
                    }
                }
                picture(*shown, 1.0f);
            }
            // Zoomed out: each area's name over its middle.
            if (state.zoom < S(1.2f) && charts.size() > 1) {
                for (const auto& [map, c] : charts) {
                    const BbMapArt::Chart& chart = *c.chart;
                    const ImVec2 at = frame.At(map, chart.x0 + float(chart.width) / chart.ppm * 0.5f,
                                               chart.z1 - float(chart.height) / chart.ppm * 0.5f);
                    Party::Text(draw, MenuArt::Font(), S(map == state.shown ? 24.0f : 20.0f), at,
                                map == state.shown ? Bright() : Plain(0.8f), AreaName(map).c_str(), 0.5f);
                    NoteName(MenuArt::Font(), S(map == state.shown ? 24.0f : 20.0f), at, AreaName(map).c_str(), 0.5f);
                }
            }
            // Kaniel 2026-10-18: the places the game names (Iosefka's Clinic, the Healing Church
            // Workshop) where their floors lie, once close enough to read.
            if (state.zoom >= S(1.0f)) {
                for (const auto& [map, c] : charts) {
                    for (const BbMapArt::Chart::Label& label : c.chart->labels) {
                        const std::string name = BbMapCharts::AreaName(label.name_id);
                        if (!name.empty()) {
                            // A little under its middle: a lamp's name sits over the lamp there.
                            const ImVec2 at = frame.At(map, label.x, label.z, TopAt(label.x + AtlasOffset(map).dx,
                                                                                    label.z + AtlasOffset(map).dz));
                            Party::Text(draw, MenuArt::Font(), S(17.0f), ImVec2(at.x, at.y + S(22.0f)), Plain(0.85f),
                                        name.c_str(), 0.5f);
                            NoteName(MenuArt::Font(), S(17.0f), ImVec2(at.x, at.y + S(22.0f)), name.c_str(), 0.5f);
                        }
                    }
                }
            }
            // The lamps lit in the other areas, then the shown area's (focusable).
            for (int i = 0; i < view.lamp_count; ++i) {
                const bbcoop_map_lamp& lamp = view.lamps[i];
                if (lamp.lit && lamp.map != state.shown && charts.contains(lamp.map)) {
                    LampMark(draw, frame.At(lamp.map, lamp.x, lamp.z, lamp.y), false, 0.0f);
                }
            }
            for (size_t i = 0; i < lamps.size(); ++i) {
                LampMark(draw, frame.At(lamps[i]->map, lamps[i]->x, lamps[i]->z, lamps[i]->y), int(i) == state.focus, pulse);
            }
            // Kaniel 2026-10-20: this player's bloodstain on its map, under the members.
            if (BbSettings::Get().bloodstains && view.has_stain && charts.contains(view.stain.map)) {
                StainMark(draw, view.stain, frame.At(view.stain.map, view.stain.x, view.stain.z, view.stain.y));
            }
            for (int i = 0; i < view.member_count; ++i) {
                const bbcoop_map_member& m = view.members[i];
                if (m.has_at && m.map != 0) {
                    MemberMark(draw, frame.At(m.map, m.x, m.z, m.y), i);
                }
            }
            if (view.has_me && view.map != 0) {
                PlayerMark(draw, frame.At(view.map, view.x, view.z, view.y));
            }
            // The lamp under the cursor (else the list's): ringed, its name over it.
            const bbcoop_map_lamp* named = nullptr;
            for (int i = 0; i < view.lamp_count; ++i) {
                if (view.lamps[i].warp_point == state.hover) {
                    named = &view.lamps[i];
                }
            }
            if (named == nullptr && state.focus >= 0 && state.focus < int(lamps.size())) {
                named = lamps[size_t(state.focus)];
            }
            if (named != nullptr) {
                const ImVec2 at = frame.At(named->map, named->x, named->z, named->y);
                LampMark(draw, at, true, pulse);
                const std::string name = BbMapCharts::LampName(named->name_id);
                Party::Text(draw, MenuArt::Font(), S(20.0f), ImVec2(at.x, at.y - S(40.0f)), Bright(), name.c_str(), 0.5f);
                NoteName(MenuArt::Font(), S(20.0f), ImVec2(at.x, at.y - S(40.0f)), name.c_str(), 0.5f);
            }
            // Kaniel 2026-10-24: the team's pings, on every map, drawn last: their words go off the
            // place names (one on another area than this player's names it).
            for (int i = 0; i < Pings::view.count; ++i) {
                const bbcoop_ping& ping = Pings::view.pings[i];
                if (!charts.contains(ping.map)) {
                    continue;
                }
                const float alpha = Pings::Alpha(ping), r = S(11.0f), size = S(17.0f);
                const ImVec2 at = frame.At(ping.map, ping.x, ping.z, ping.y);
                Pings::Mark(draw, at, r, alpha);
                const std::string line = Pings::Label(ping, false, ping.map != view.map ? AreaName(ping.map) : std::string{});
                const ImVec2 extent = sans_font->CalcTextSizeA(size, FLT_MAX, 0.0f, line.c_str());
                float box[4];
                bbcoop_ping_label_place(at.x, at.y, r, extent.x, extent.y, name_boxes.data(), int(name_boxes.size() / 4),
                                        S(4.0f), box);
                Pings::Words(draw, size, ImVec2(box[0], box[1]), alpha, line.c_str(), 0.0f);
                name_boxes.insert(name_boxes.end(), box, box + 4);
            }
            // The cursor: a ring with four ticks, in the compass's light gray.
            if (state.cursor.x >= 0.0f) {
                const ImVec2 c = state.cursor;
                const float r = S(16.0f), t = S(10.0f); // Kaniel 2026-10-19: "a bit bigger"
                const ImU32 ink = Party::Rgba(0, 0, 0, 0.6f), gray = Gray(0.95f);
                for (const auto& [color, width] : {std::pair{ink, S(3.5f)}, {gray, S(1.6f)}}) {
                    draw->AddCircle(c, r, color, 32, width);
                    draw->AddLine(ImVec2(c.x - r - t, c.y), ImVec2(c.x - r + S(2.0f), c.y), color, width);
                    draw->AddLine(ImVec2(c.x + r - S(2.0f), c.y), ImVec2(c.x + r + t, c.y), color, width);
                    draw->AddLine(ImVec2(c.x, c.y - r - t), ImVec2(c.x, c.y - r + S(2.0f)), color, width);
                    draw->AddLine(ImVec2(c.x, c.y + r - S(2.0f)), ImVec2(c.x, c.y + r + t), color, width);
                }
            }
        }
    } else {
        ImGui::PushFont(MenuArt::Font(), 24.0f);
        const bool failed = BbMapCharts::Failed(state.shown);
        const std::string text = failed ? T("No map of this place", "Для этого места нет карты")
                                        : std::string(T("Charting the area", "Составляется карта")) +
                                              std::string(int(ImGui::GetTime() * 2.0) % 4, '.');
        const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
        const ImVec2 m = frame.Mid();
        draw->AddText(ImVec2(m.x - ts.x * 0.5f, m.y - ts.y * 0.5f), failed ? Dim() : Plain(0.85f), text.c_str());
        ImGui::PopFont();
    }
    draw->PopClipRect();
    MenuArt::Vignette(draw, frame.p0, frame.p1, 0.35f);
}

/// The right-hand column: the area's lit lamps (the focused one framed), then the party.
void DrawList(ImDrawList* draw, ImVec2 at, float width, float bottom, const std::vector<const bbcoop_map_lamp*>& lamps) {
    ImGui::PushFont(MenuArt::Font(), 22.0f);
    draw->AddText(at, Gold(), T("Lamps", "Лампы"));
    ImGui::PopFont();
    ListRule(draw, at.x, at.x + width, at.y + S(34.0f));
    float y = at.y + S(46.0f);
    const float row_h = S(40.0f);
    ImGui::PushFont(MenuArt::Font(), 19.0f);
    if (lamps.empty()) {
        draw->AddText(ImVec2(at.x + S(8.0f), y + S(8.0f)), Dim(), T("No lamp lit here", "Здесь нет зажжённых ламп"));
        y += row_h;
    }
    for (size_t i = 0; i < lamps.size() && y + row_h < bottom - S(150.0f); ++i, y += row_h) {
        const ImVec2 p0(at.x - S(6.0f), y - S(2.0f)), p1(at.x + width + S(4.0f), y + row_h - S(4.0f));
        MenuArt::Nine(draw, MenuArt::Row, p0, p1, 10.0f, S(6.0f), 0.8f);
        ImGui::SetCursorScreenPos(p0);
        ImGui::PushID(int(i));
        if (ImGui::InvisibleButton("##lamp", ImVec2(p1.x - p0.x, p1.y - p0.y))) {
            state.focus = int(i);
            state.asking = lamps[i]->warp_point;
            state.ask_yes = true;
            BbUiSfx::Play(BbUiSfx::Sound::Select);
        }
        if (ImGui::IsItemHovered() && ImGui::GetIO().MouseDelta.x * ImGui::GetIO().MouseDelta.x +
                                              ImGui::GetIO().MouseDelta.y * ImGui::GetIO().MouseDelta.y >
                                          0.0f) {
            if (state.focus != int(i)) {
                state.focus = int(i);
                BbUiSfx::Play(BbUiSfx::Sound::Hover);
            }
        }
        ImGui::PopID();
        const bool focused = int(i) == state.focus;
        if (focused) {
            const float in = S(2.0f);
            draw->AddRectFilled(ImVec2(p0.x + in, p0.y + in), ImVec2(p1.x - in, p1.y - in), Gold(0.10f));
            draw->AddRect(ImVec2(p0.x + in, p0.y + in), ImVec2(p1.x - in, p1.y - in), Gold(0.9f), 0.0f, 0, S(1.5f));
        }
        LampMark(draw, ImVec2(at.x + S(14.0f), y + row_h * 0.5f - S(4.0f)), false, 0.0f);
        const std::string name = BbMapCharts::LampName(lamps[i]->name_id);
        draw->AddText(ImVec2(at.x + S(34.0f), y + S(8.0f)), focused ? Bright() : Plain(),
                      Fit(name.c_str(), width - S(40.0f)).c_str());
    }
    ImGui::PopFont();
    // The party: who is where.
    y += S(18.0f);
    if (view.member_count > 0) {
        ImGui::PushFont(MenuArt::Font(), 22.0f);
        draw->AddText(ImVec2(at.x, y), Gold(), T("Hunters", "Охотники"));
        ImGui::PopFont();
        ListRule(draw, at.x, at.x + width, y + S(34.0f));
        y += S(46.0f);
        ImGui::PushFont(MenuArt::Font(), 18.0f);
        for (int i = 0; i < view.member_count && y + row_h < bottom; ++i, y += row_h) {
            const bbcoop_map_member& m = view.members[i];
            MemberMark(draw, ImVec2(at.x + S(14.0f), y + S(10.0f)), i, false);
            const std::string where = m.map == 0 ? T("Away", "Не в мире") : AreaName(m.map);
            const char* name = m.name[0] != '\0' ? m.name : Ui::T("Hunter", "Охотник");
            draw->AddText(ImVec2(at.x + S(38.0f), y + S(1.0f)), Plain(), Fit(name, width * 0.45f).c_str());
            const std::string shown = Fit(where.c_str(), width * 0.5f);
            const float wx = at.x + width - ImGui::CalcTextSize(shown.c_str()).x;
            draw->AddText(ImVec2(wx, y + S(1.0f)), m.map == view.map ? Gray(0.95f) : Dim(), shown.c_str());
        }
        ImGui::PopFont();
    }
}

/// The question before a trip: the lamp's name, Yes and No in the game's rows.
void DrawQuestion(ImDrawList* draw, ImVec2 display, bool yes_pressed, bool no_pressed) {
    const bbcoop_map_lamp* lamp = nullptr;
    for (int i = 0; i < view.lamp_count; ++i) {
        if (view.lamps[i].warp_point == state.asking) {
            lamp = &view.lamps[i];
        }
    }
    if (lamp == nullptr) {
        state.asking = 0;
        return;
    }
    const ImVec2 size(S(640.0f), S(230.0f));
    const ImVec2 p0((display.x - size.x) * 0.5f, (display.y - size.y) * 0.5f), p1(p0.x + size.x, p0.y + size.y);
    draw->AddRectFilled(ImVec2(0, 0), display, Party::Rgba(0, 0, 0, 0.45f));
    HunterCard(draw, p0, p1, false);
    ImGui::PushFont(MenuArt::Font(), 24.0f);
    const std::string name = BbMapCharts::LampName(lamp->name_id);
    ImVec2 ts = ImGui::CalcTextSize(name.c_str());
    draw->AddText(ImVec2((display.x - ts.x) * 0.5f, p0.y + S(44.0f)), Bright(), name.c_str());
    ImGui::PopFont();
    ImGui::PushFont(MenuArt::Font(), 20.0f);
    const char* line = T("Travel to this lamp?", "Отправиться к этой лампе?");
    ts = ImGui::CalcTextSize(line);
    draw->AddText(ImVec2((display.x - ts.x) * 0.5f, p0.y + S(80.0f)), Plain(), line);
    ImGui::PopFont();
    Divider(draw, p0.x + S(40.0f), p1.x - S(40.0f), p0.y + S(122.0f), 0.7f);
    ImGui::PushFont(MenuArt::Font(), 22.0f);
    const float bw = S(200.0f), bh = S(48.0f), gap = S(30.0f);
    const float bx = (display.x - 2 * bw - gap) * 0.5f, by = p1.y - bh - S(36.0f);
    bool choose = yes_pressed, cancel = no_pressed;
    for (int b = 0; b < 2; ++b) {
        const bool yes = b == 0;
        const ImVec2 a(bx + float(b) * (bw + gap), by), e(a.x + bw, a.y + bh);
        MenuArt::Nine(draw, MenuArt::Row, a, e, 12.0f, S(9.0f), 1.0f);
        ImGui::SetCursorScreenPos(a);
        ImGui::PushID(b);
        if (ImGui::InvisibleButton("##ask", ImVec2(bw, bh))) {
            (yes ? choose : cancel) = true;
            state.ask_yes = yes;
        }
        if (ImGui::IsItemHovered()) {
            if (state.ask_yes != yes) {
                state.ask_yes = yes;
                BbUiSfx::Play(BbUiSfx::Sound::Hover);
            }
        }
        ImGui::PopID();
        const bool focused = state.ask_yes == yes;
        if (focused) {
            draw->AddRect(ImVec2(a.x + S(2.0f), a.y + S(2.0f)), ImVec2(e.x - S(2.0f), e.y - S(2.0f)), Gold(0.9f), 0.0f,
                          0, S(1.5f));
        }
        const char* label = yes ? T("Travel", "В путь") : T("Stay", "Остаться");
        ts = ImGui::CalcTextSize(label);
        draw->AddText(ImVec2(a.x + (bw - ts.x) * 0.5f, a.y + (bh - ts.y) * 0.5f), focused ? Bright() : Plain(), label);
    }
    ImGui::PopFont();
    if (choose && state.ask_yes) {
        if (view.block == BBCOOP_MAP_GO) {
            BbUiSfx::Play(BbUiSfx::Sound::TravelWarp);
            bbcoop_map_travel(state.asking);
            bbcoop_map_menu(0);
        } else {
            BbUiSfx::Play(BbUiSfx::Sound::Cancel);
            state.notice = BlockText(view.block);
            state.notice_until = ImGui::GetTime() + 3.0;
        }
        state.asking = 0;
    } else if (cancel || (choose && !state.ask_yes)) {
        BbUiSfx::Play(BbUiSfx::Sound::Cancel);
        state.asking = 0;
    }
}

/// The game's key guide at the bottom: its buttons' icons (a keyboard player's keys as key caps),
/// then what they do, centred on [x0, x1] above `bottom`.
void DrawKeys(ImDrawList* draw, float x0, float x1, float bottom) {
    ImGui::PushFont(MenuArt::Font(), 18.0f);
    // Kaniel 2026-10-19 ("make it opt in"): L3 only while the 3D map is on in the settings.
    std::vector<Keys::Hint> keys = {
        {"L1 R1", "Q E", T("Area", "Область")},
        {"LS", "WASD", T("Move", "Сдвиг")},
        {state.three_d && Live() ? "L2 R2" : "RS", "- =", T("Zoom", "Масштаб")},
        {"Options", "C", T("You", "Вы")},
        {"Square", "RMB", T("Ping", "Метка")},
        {"Triangle", "Tab", T("Whole map", "Вся карта")},
        {"R3", "F", std::isnan(drawn_floors) ? T("Floors", "Этажи") : T("Roofs", "Крыши")},
    };
    if (state.three_d && Live()) {
        keys.insert(keys.begin() + 3, {"RS", "Z X", T("Turn", "Поворот")});
    }
    keys.push_back({"L3", "V", state.three_d ? T("2D", "2D") : T("3D", "3D")});
    keys.push_back({"Cross", "Enter", T("Travel", "В путь")});
    keys.push_back({"Circle", "Esc", T("Close", "Закрыть")});
    Keys::Guide(draw, keys, x0, x1, bottom);
    ImGui::PopFont();
}

/// Kaniel 2026-10-24: a team ping on the spot under `pick` (the cross, or the mouse): on the area
/// drawn there, at its picture's height there (else this player's).
void PingAt(const Frame& frame, ImVec2 pick) {
    const ImVec2 m = frame.Mid();
    const auto [dx, dz] = frame.Metres(pick.x - m.x, pick.y - m.y);
    const float ax = state.cx + dx, az = state.cz + dz;
    std::vector<bbcoop_ping_area> areas;
    for (const auto& [map, c] : charts) {
        const BbMapArt::Chart& chart = *c.chart;
        const Place p = AtlasOffset(map);
        areas.push_back({map, chart.x0 + p.dx, chart.x0 + float(chart.width) / chart.ppm + p.dx,
                         chart.z1 - float(chart.height) / chart.ppm + p.dz, chart.z1 + p.dz, p.dx, p.dz});
    }
    float y = TopAt(ax, az);
    if (std::isnan(y)) {
        y = view.has_me ? view.y : 0.0f;
    }
    if (!bbcoop_ping_map(areas.data(), int(areas.size()), state.shown, ax, az, y)) {
        std::printf("Map: no area under the ping at (%.1f, %.1f)\n", ax, az);
    }
}

bool Pressed(std::initializer_list<ImGuiKey> keys, bool repeat = false) {
    for (const ImGuiKey key : keys) {
        if (ImGui::IsKeyPressed(key, repeat)) {
            return true;
        }
    }
    return false;
}

/// Moving and zooming the picture: the right stick, the arrow-free keys, the mouse.
/// Kaniel 2026-10-19 ("more like elden ring"): the cross stays in the middle; the left stick (or
/// WASD, or a left drag) moves the map under it, the right stick zooms (up: in), as L2 / R2, the
/// wheel and = / - do. In the live 3D view the right stick turns (Z / X) and tilts it (a right drag
/// does both), and only L2 / R2 zoom. Near a lit lamp the map slows and, once the stick lets go, settles
/// with the lamp under the cross.
void MoveView(const Frame& frame) {
    ImGuiIO& io = ImGui::GetIO();
    const float dt = std::min(io.DeltaTime, 0.1f);
    const auto analog = [](ImGuiKey key) { return ImGui::GetKeyData(key)->AnalogValue; };
    float lx = analog(ImGuiKey_GamepadLStickRight) - analog(ImGuiKey_GamepadLStickLeft);
    float ly = analog(ImGuiKey_GamepadLStickDown) - analog(ImGuiKey_GamepadLStickUp);
    const float rx = analog(ImGuiKey_GamepadRStickRight) - analog(ImGuiKey_GamepadRStickLeft);
    const float ry = analog(ImGuiKey_GamepadRStickDown) - analog(ImGuiKey_GamepadRStickUp);
    const bool inside = io.MousePos.x >= frame.p0.x && io.MousePos.x < frame.p1.x && io.MousePos.y >= frame.p0.y &&
                        io.MousePos.y < frame.p1.y;
    const bool live = state.three_d && Live();
    if (state.three_d && !live) {
        // Kaniel 2026-10-19 ("we need just one side"): the prerendered 3D view is seen from the south.
        const BbMapArt::ObliqueView seen = BbMapArt::ViewOf(state.side);
        state.yaw = seen.yaw;
        state.pitch = seen.pitch;
    }
    if (live) {
        // Kaniel 2026-10-19 ("in 3d right stick should rotate, r2/l2 zoom"): sideways turns, up and
        // down tilts.
        const float turn = (ImGui::IsKeyDown(ImGuiKey_X) ? 1.0f : 0.0f) - (ImGui::IsKeyDown(ImGuiKey_Z) ? 1.0f : 0.0f);
        state.yaw += (rx + turn) * 1.8f * dt;
        state.pitch = std::clamp(state.pitch - ry * 0.9f * dt, 0.35f, 1.5707f);
        if (inside && ImGui::IsMouseDragging(ImGuiMouseButton_Right, 2.0f)) {
            state.yaw += io.MouseDelta.x * 0.006f;
            state.pitch = std::clamp(state.pitch + io.MouseDelta.y * 0.004f, 0.35f, 1.5707f);
        }
    }
    lx += (ImGui::IsKeyDown(ImGuiKey_D) ? 1.0f : 0.0f) - (ImGui::IsKeyDown(ImGuiKey_A) ? 1.0f : 0.0f);
    ly += (ImGui::IsKeyDown(ImGuiKey_S) ? 1.0f : 0.0f) - (ImGui::IsKeyDown(ImGuiKey_W) ? 1.0f : 0.0f);
    // The lit lamp nearest the middle, on screen.
    const ImVec2 mid = frame.Mid();
    const bbcoop_map_lamp* near_lamp = nullptr;
    ImVec2 near_at{};
    float near_d = S(56.0f) * S(56.0f);
    for (int i = 0; i < view.lamp_count; ++i) {
        const bbcoop_map_lamp& lamp = view.lamps[i];
        if (!lamp.lit || !charts.contains(lamp.map)) {
            continue;
        }
        const ImVec2 at = frame.At(lamp.map, lamp.x, lamp.z, lamp.y);
        const float d = (at.x - mid.x) * (at.x - mid.x) + (at.y - mid.y) * (at.y - mid.y);
        if (d < near_d) {
            near_d = d, near_lamp = &lamp, near_at = at;
        }
    }
    const bool steering = std::abs(lx) > 0.15f || std::abs(ly) > 0.15f;
    const float speed = S(700.0f) * (near_lamp != nullptr ? 0.55f : 1.0f); // screen pixels a second
    if (steering) {
        const auto [mx, mz] = frame.Metres(lx * speed * dt, ly * speed * dt);
        state.cx += mx;
        state.cz += mz;
    } else if (near_lamp != nullptr && !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        // Let go near a lamp: the map settles with it under the cross.
        const float ease = std::min(1.0f, dt * 10.0f);
        const auto [mx, mz] = frame.Metres((near_at.x - mid.x) * ease, (near_at.y - mid.y) * ease);
        state.cx += mx;
        state.cz += mz;
    }
    if (inside && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 2.0f)) {
        const auto [mx, mz] = frame.Metres(io.MouseDelta.x, io.MouseDelta.y);
        state.cx -= mx;
        state.cz -= mz;
    }
    float zoom = live ? 1.0f : std::pow(2.0f, -ry * dt * 1.6f);
    if (ImGui::IsKeyDown(ImGuiKey_GamepadR2)) {
        zoom *= std::pow(2.0f, dt * 1.5f);
    }
    if (ImGui::IsKeyDown(ImGuiKey_GamepadL2)) {
        zoom /= std::pow(2.0f, dt * 1.5f);
    }
    if (ImGui::IsKeyDown(ImGuiKey_Equal)) {
        zoom *= std::pow(2.0f, dt * 1.5f);
    }
    if (ImGui::IsKeyDown(ImGuiKey_Minus)) {
        zoom /= std::pow(2.0f, dt * 1.5f);
    }
    if (inside && io.MouseWheel != 0.0f) {
        zoom *= std::pow(1.25f, io.MouseWheel);
    }
    state.zoom = std::clamp(state.zoom * zoom, S(0.05f), S(12.0f));
    // The middle stays over the pictures.
    if (!charts.empty()) {
        const auto [x0, x1, z0, z1] = AtlasExtent();
        state.cx = std::clamp(state.cx, x0, x1);
        state.cz = std::clamp(state.cz, z0, z1);
    }
    // The 3D view turns round the ground at the middle (eased, so the picture never jumps).
    if (const float top = TopAt(state.cx, state.cz); !std::isnan(top)) {
        state.cy = std::isnan(state.cy) ? top : state.cy + (top - state.cy) * std::min(1.0f, dt * 4.0f);
    }
}

/// The cross: always in the middle of the picture (a mouse pointing into the picture picks what
/// is under it instead); the lit lamp under it becomes `state.hover`.
void MoveCursor(const Frame& frame) {
    ImGuiIO& io = ImGui::GetIO();
    state.cursor = frame.Mid();
    const bool inside = io.MousePos.x >= frame.p0.x && io.MousePos.x < frame.p1.x && io.MousePos.y >= frame.p0.y &&
                        io.MousePos.y < frame.p1.y;
    static double mouse_moved_at = -10.0;
    if (inside && (io.MouseDelta.x != 0.0f || io.MouseDelta.y != 0.0f)) {
        mouse_moved_at = ImGui::GetTime();
    }
    const ImVec2 pick = inside && ImGui::GetTime() - mouse_moved_at < 2.0 ? io.MousePos : state.cursor;
    state.hover = 0;
    float best = S(30.0f) * S(30.0f);
    for (int i = 0; i < view.lamp_count; ++i) {
        const bbcoop_map_lamp& lamp = view.lamps[i];
        if (!lamp.lit || !charts.contains(lamp.map)) {
            continue;
        }
        const ImVec2 at = frame.At(lamp.map, lamp.x, lamp.z, lamp.y);
        const float d = (at.x - pick.x) * (at.x - pick.x) + (at.y - pick.y) * (at.y - pick.y);
        if (d < best) {
            best = d;
            state.hover = lamp.warp_point;
        }
    }
}

void Screen() {
    ImGuiIO& io = ImGui::GetIO();
    const ImVec2 display = io.DisplaySize;
    const float pulse = 0.5f + 0.5f * std::sin(float(ImGui::GetTime()) * 4.0f);
    const auto areas = Areas();
    if (state.fresh) {
        state = {};
        state.fresh = false;
        state.opened = ImGui::GetTime();
        // Kaniel 2026-10-19 ("use it as default"): with the 3D map on, the map first opens in 3D.
        static bool first_opening = true;
        if (first_opening) {
            first_opening = false;
            three_d_kept = BbSettings::Get().map_3d != BbSettings::Map3dOff;
        }
        state.three_d = three_d_kept;
    }
    // The player's own area once the game thread has read where it stands (a moment after opening).
    if (!state.placed && (view.has_me || ImGui::GetTime() - state.opened > 1.5)) {
        state.placed = true;
        state.shown = view.map != 0 ? view.map : (areas.empty() ? 0 : areas.front());
        state.zoom = 0;
    }
    // Keys first (the question takes them while it is up).
    // The list's up and down: the d-pad and the arrows (the left stick moves the cursor).
    const bool up = Pressed({ImGuiKey_UpArrow, ImGuiKey_GamepadDpadUp}, true);
    const bool down = Pressed({ImGuiKey_DownArrow, ImGuiKey_GamepadDpadDown}, true);
    const bool left = Pressed({ImGuiKey_LeftArrow, ImGuiKey_GamepadDpadLeft}, true);
    const bool right = Pressed({ImGuiKey_RightArrow, ImGuiKey_GamepadDpadRight}, true);
    const bool cross = Pressed({ImGuiKey_Enter, ImGuiKey_KeypadEnter, ImGuiKey_Space, ImGuiKey_GamepadFaceDown});
    const bool asked_before = state.asking != 0; // a question opened this frame takes no keys yet
    const bool circle = Pressed({ImGuiKey_Escape, ImGuiKey_GamepadFaceRight});
    if (state.asking == 0) {
        // Kaniel 2026-10-18: the touchpad (Back, View) that opened it closes it too.
        if (circle || Pressed({ImGuiKey_M, ImGuiKey_GamepadBack})) {
            bbcoop_map_menu(0);
            return;
        }
        if (!areas.empty() && Pressed({ImGuiKey_GamepadL1, ImGuiKey_GamepadR1, ImGuiKey_Q, ImGuiKey_E, ImGuiKey_PageUp,
                                       ImGuiKey_PageDown})) {
            const bool next = Pressed({ImGuiKey_GamepadR1, ImGuiKey_E, ImGuiKey_PageDown});
            auto it = std::find(areas.begin(), areas.end(), state.shown);
            const int at = it == areas.end() ? 0 : int(it - areas.begin());
            const int n = int(areas.size());
            state.shown = areas[size_t(((at + (next ? 1 : -1)) % n + n) % n)];
            state.zoom = 0;
            state.focus = 0;
        }
    }
    const auto lamps = LitLamps();
    if (!lamps.empty()) {
        state.focus = std::clamp(state.focus, 0, int(lamps.size()) - 1);
    }

    ImDrawList* back = ImGui::GetBackgroundDrawList();
    back->AddRectFilled(ImVec2(0, 0), display, IM_COL32(0, 0, 0, 175));
    ImGui::SetNextWindowPos(ImVec2(0, 0), ImGuiCond_Always);
    ImGui::SetNextWindowSize(display, ImGuiCond_Always);
    const bool wall = MenuArt::Has(MenuArt::Wall);
    ImGui::PushStyleColor(ImGuiCol_WindowBg, wall ? ImVec4(0, 0, 0, 0) : ImVec4(0.035f, 0.032f, 0.028f, 1.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::Begin("##bbport_map", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoNav);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    if (wall) {
        MenuArt::Cover(draw, MenuArt::Wall, ImVec2(0, 0), display, 1.0f);
        MenuArt::Vignette(draw, ImVec2(0, 0), display, 0.75f);
    }
    const ImVec2 size(std::min(S(1760.0f), display.x - S(60.0f)), display.y - S(40.0f));
    const ImVec2 win((display.x - size.x) * 0.5f, (display.y - size.y) * 0.5f);
    Divider(draw, win.x + S(24.0f), win.x + size.x - S(24.0f), win.y + S(14.0f));
    Divider(draw, win.x + S(24.0f), win.x + size.x - S(24.0f), win.y + size.y - S(14.0f));

    // The area's name, with L1 and R1 either side when there are others.
    ImGui::PushFont(MenuArt::Font(), 40.0f);
    const std::string title = state.shown != 0 ? AreaName(state.shown) : std::string(T("Map", "Карта"));
    ImVec2 ts = ImGui::CalcTextSize(title.c_str());
    const float mid = win.x + size.x * 0.5f;
    draw->AddText(ImVec2(mid - ts.x * 0.5f, win.y + S(30.0f)), Bright(), title.c_str());
    ImGui::PopFont();
    // Kaniel 2026-10-18: an area whose main bosses are down carries the party list's headstone.
    float title_end = mid + ts.x * 0.5f + S(24.0f);
    for (int i = 0; i < view.cleared_count; ++i) {
        if (view.cleared[i] == (state.shown & 0xFFFF0000u)) {
            Party::Icon(draw, BbPartyIcons::Icon::Fallen, ImVec2(title_end + S(4.0f), win.y + S(54.0f)), S(34.0f), 0.8f);
            title_end += S(30.0f);
        }
    }
    if (areas.size() > 1) { // the buttons to the others: L1 and R1 (Q and E keys) either side
        const bool keyboard = Keys::IconSet() == 'k';
        const char* back = keyboard ? "Q" : "L1";
        const float icon = S(30.0f), y = win.y + S(54.0f);
        const float w = Keys::Glyphs(nullptr, back, keyboard, ImVec2(0, 0), icon, 1.0f);
        Keys::Glyphs(draw, back, keyboard, ImVec2(mid - ts.x * 0.5f - S(24.0f) - w, y), icon, 0.9f);
        Keys::Glyphs(draw, keyboard ? "E" : "R1", keyboard, ImVec2(title_end, y), icon, 0.9f);
    }
    const float ornament = HeaderOrnament(draw, mid, win.y + S(78.0f), 0.9f);

    const float list_w = S(430.0f);
    // Kaniel 2026-10-19: room under the picture for the key guide, clear of the bottom ornament.
    const float top = win.y + S(84.0f) + ornament + S(20.0f), bottom = win.y + size.y - S(100.0f);
    const Frame frame{ImVec2(win.x + S(40.0f), top), ImVec2(win.x + size.x - list_w - S(70.0f), bottom)};
    if (const ChartTexture* shown = Shown(); state.zoom <= 0.0f && shown != nullptr) {
        state.zoom = FitZoom(frame, *shown->chart);
        CentreOnChart(state.shown, *shown->chart);
        if (view.has_me && view.map == state.shown) {
            state.zoom = std::max(state.zoom, S(3.0f)); // the streets round the player
            const Place p = AtlasOffset(view.map);
            state.cx = view.x + p.dx;
            state.cz = view.z + p.dz;
        }
    }
    if (state.asking == 0) {
        if (state.zoom > 0.0f) {
            MoveView(frame);
            // Kaniel 2026-10-19 ("just one picture"): once the middle leaves the named area for
            // another's ground, that one is named and listed.
            const auto under = [&](uint32_t map, const BbMapArt::Chart& chart) {
                const Place p = AtlasOffset(map);
                const auto [px, py] = chart.PixelOf(state.cx - p.dx, state.cz - p.dz);
                return px >= 0 && py >= 0 && px < float(chart.width) && py < float(chart.height) &&
                       chart.rgba[(size_t(py) * size_t(chart.width) + size_t(px)) * 4 + 3] != 0;
            };
            const ChartTexture* named = Shown();
            if (named == nullptr || !under(state.shown, *named->chart)) {
                for (const auto& [map, c] : charts) {
                    if (map != state.shown && under(map, *c.chart)) {
                        state.shown = map;
                        state.focus = 0;
                        break;
                    }
                }
            }
        }
        // Kaniel 2026-10-24: Square (or a right click on the picture, not a drag) pings the spot
        // under the cursor; the player's own spot moved to Options (C stays).
        if (BbSettings::Get().team_pings) {
            const bool right_click = ImGui::IsMouseReleased(ImGuiMouseButton_Right) &&
                                     io.MouseDragMaxDistanceSqr[ImGuiMouseButton_Right] < S(6.0f) * S(6.0f) &&
                                     io.MousePos.x >= frame.p0.x && io.MousePos.x < frame.p1.x &&
                                     io.MousePos.y >= frame.p0.y && io.MousePos.y < frame.p1.y;
            if (Pressed({ImGuiKey_GamepadFaceLeft}) || right_click) {
                PingAt(frame, right_click ? io.MousePos : state.cursor);
            }
        }
        if (Pressed({ImGuiKey_GamepadStart, ImGuiKey_C}) && view.has_me && view.map != 0) {
            const Place p = AtlasOffset(view.map);
            state.cx = view.x + p.dx;
            state.cz = view.z + p.dz;
        }
        if (Pressed({ImGuiKey_GamepadR3, ImGuiKey_F}) && view.has_me) {
            state.floors = std::isnan(drawn_floors) ? 2 : 1;
        }
        // L3 (or V) toggles 3D view right on the map; if map_3d was still Off, auto-enables
        // Live 3D (real-time rotatable mesh) so players can use it in 1 keypress without digging into Insert.
        if (Pressed({ImGuiKey_GamepadL3, ImGuiKey_V})) {
            if (BbSettings::Get().map_3d == BbSettings::Map3dOff) {
                BbSettings::Get().map_3d.store(BbSettings::Map3dLive, std::memory_order_relaxed);
                BbSettings::Save();
                state.three_d = true;
            } else {
                state.three_d = !state.three_d;
            }
            three_d_kept = state.three_d;
            std::printf("Map: %s view\n", state.three_d ? "3D" : "flat");
        }
        // Kaniel 2026-10-17 ("one big map"), 2026-10-19 ("just one picture"): Triangle shows every
        // world drawn so far.
        if (Pressed({ImGuiKey_GamepadFaceUp, ImGuiKey_Tab}) && !charts.empty()) {
            const auto [x0, x1, z0, z1] = AtlasExtent();
            state.zoom = std::min((frame.p1.x - frame.p0.x) / std::max(1.0f, x1 - x0),
                                  (frame.p1.y - frame.p0.y) / std::max(1.0f, z1 - z0)) * 0.95f;
            state.zoom = std::max(state.zoom, S(0.05f));
            state.cx = (x0 + x1) * 0.5f;
            state.cz = (z0 + z1) * 0.5f;
        }
        if (!lamps.empty() && (up || down || left || right)) {
            state.focus = std::clamp(state.focus + ((down || right) ? 1 : -1), 0, int(lamps.size()) - 1);
            const Place p = AtlasOffset(lamps[size_t(state.focus)]->map);
            state.cx = lamps[size_t(state.focus)]->x + p.dx; // the picture follows the focused lamp
            state.cz = lamps[size_t(state.focus)]->z + p.dz;
            state.cursor = frame.Mid(); // and the cursor sits on it
        }
        MoveCursor(frame);
        // Cross (or a click on the picture): the lamp under the cursor, else the list's focused one.
        const bool clicked = ImGui::IsMouseClicked(ImGuiMouseButton_Left) && state.hover != 0 &&
                             io.MousePos.x >= frame.p0.x && io.MousePos.x < frame.p1.x &&
                             io.MousePos.y >= frame.p0.y && io.MousePos.y < frame.p1.y;
        if ((cross || clicked) && state.hover != 0) {
            state.asking = state.hover;
            state.ask_yes = true;
        } else if (cross && !lamps.empty()) {
            state.asking = lamps[size_t(state.focus)]->warp_point;
            state.ask_yes = true;
        }
    }
    DrawPicture(draw, frame, lamps, pulse);
    DrawList(draw, ImVec2(frame.p1.x + S(46.0f), top), list_w, bottom, lamps);
    if (!state.notice.empty() && ImGui::GetTime() < state.notice_until) {
        ImGui::PushFont(MenuArt::Font(), 20.0f);
        ts = ImGui::CalcTextSize(state.notice.c_str());
        draw->AddText(ImVec2(mid - ts.x * 0.5f, bottom + S(8.0f)), IM_COL32(220, 150, 110, 255), state.notice.c_str());
        ImGui::PopFont();
    } else {
        DrawKeys(draw, win.x + S(40.0f), win.x + size.x - S(40.0f), win.y + size.y - S(BbKeyGuide::BottomClearance));
    }
    if (state.asking != 0) {
        if (asked_before && (left || right || up || down)) {
            state.ask_yes = !state.ask_yes;
        }
        DrawQuestion(ImGui::GetForegroundDrawList(), display, asked_before && cross, asked_before && circle);
    }
    ImGui::End();
    ImGui::PopStyleVar();
    ImGui::PopStyleColor();
}

} // namespace Map

/// Kaniel 2026-10-25 (the travel together host rule): "Travel with the team?" over the game when
/// this player's lamp or headstone trip waits for it, a member's trip for the team's vote (Yes or
/// No, with the time left), and a short line while this player's vote waits or after a No.
namespace TeamTravel {
using namespace Ui;

bbcoop_team_travel view{}; // present thread: as Visible() read it last
bool shown = false;
bool yes = true;
int question_seen = 0;

bool Read() {
    const int was = view.question;
    shown = bbcoop_team_travel_view(&view) != 0;
    if (!shown) {
        view = {};
    }
    if (view.question != was) {
        yes = true; // a new question starts on Yes
        question_seen = 0;
    }
    return shown;
}

bool Asking() {
    return shown && view.question != 0;
}

std::string LampName() {
    return view.lamp_name_id >= 0 ? BbMapCharts::LampName(view.lamp_name_id)
                                  : std::string{T("Hunter's Dream", "Сон охотника")};
}

void Draw(ImVec2 display) {
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    char line[160];
    if (!Asking()) {
        // The vote waiting, or why a trip did not go: one line low in the middle.
        if (view.waiting) {
            std::snprintf(line, sizeof line, T("The team votes on the trip: %.0f s", "Команда голосует: %.0f с"),
                          double(view.seconds_left));
        } else if (view.notice == 1) {
            std::snprintf(line, sizeof line, T("%s said no: nobody travels", "%s против: никто не отправляется"),
                          view.from);
        } else if (view.notice == 2) {
            std::snprintf(line, sizeof line, T("%s's trip is off", "Путь %s отменён"), view.from);
        } else {
            return;
        }
        ImGui::PushFont(MenuArt::Font(), 20.0f);
        const ImVec2 ts = ImGui::CalcTextSize(line);
        draw->AddText(ImVec2((display.x - ts.x) * 0.5f, display.y * 0.80f), Plain(0.9f), line);
        ImGui::PopFont();
        return;
    }
    // Keys: left / right (or up / down) pick, Cross chooses, Circle is No. A question that opened
    // this frame takes no keys yet.
    const bool ready = ++question_seen > 1;
    const auto pressed = [](std::initializer_list<ImGuiKey> keys) {
        for (const ImGuiKey key : keys) {
            if (ImGui::IsKeyPressed(key, false)) {
                return true;
            }
        }
        return false;
    };
    if (ready && pressed({ImGuiKey_LeftArrow, ImGuiKey_RightArrow, ImGuiKey_UpArrow, ImGuiKey_DownArrow,
                          ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadDpadUp,
                          ImGuiKey_GamepadDpadDown})) {
        yes = !yes;
        BbUiSfx::Play(BbUiSfx::Sound::Hover);
    }
    bool choose = ready && pressed({ImGuiKey_Enter, ImGuiKey_KeypadEnter, ImGuiKey_Space, ImGuiKey_GamepadFaceDown});
    bool cancel = ready && (pressed({ImGuiKey_Escape, ImGuiKey_GamepadFaceRight}) ||
                            ImGui::IsMouseClicked(ImGuiMouseButton_Right));
    const ImVec2 size(S(680.0f), S(250.0f));
    const ImVec2 p0((display.x - size.x) * 0.5f, (display.y - size.y) * 0.5f), p1(p0.x + size.x, p0.y + size.y);
    draw->AddRectFilled(ImVec2(0, 0), display, Party::Rgba(0, 0, 0, 0.45f));
    HunterCard(draw, p0, p1, false);
    ImGui::PushFont(MenuArt::Font(), 24.0f);
    const std::string name = LampName();
    ImVec2 ts = ImGui::CalcTextSize(name.c_str());
    draw->AddText(ImVec2((display.x - ts.x) * 0.5f, p0.y + S(40.0f)), Bright(), name.c_str());
    ImGui::PopFont();
    ImGui::PushFont(MenuArt::Font(), 20.0f);
    if (view.question == 1) {
        std::snprintf(line, sizeof line, "%s", T("Travel with the team?", "Отправиться всей командой?"));
    } else {
        std::snprintf(line, sizeof line,
                      T("%s calls the team here. Go? (%.0f s)", "%s зовёт команду сюда. Идти? (%.0f с)"),
                      view.from, double(view.seconds_left));
    }
    ts = ImGui::CalcTextSize(line);
    draw->AddText(ImVec2((display.x - ts.x) * 0.5f, p0.y + S(78.0f)), Plain(), line);
    ImGui::PopFont();
    Divider(draw, p0.x + S(40.0f), p1.x - S(40.0f), p0.y + S(122.0f), 0.7f);
    ImGui::PushFont(MenuArt::Font(), 22.0f);
    const float bw = S(220.0f), bh = S(48.0f), gap = S(30.0f);
    const float bx = (display.x - 2 * bw - gap) * 0.5f, by = p1.y - bh - S(40.0f);
    for (int b = 0; b < 2; ++b) {
        const bool is_yes = b == 0;
        const ImVec2 a(bx + float(b) * (bw + gap), by), end(a.x + bw, a.y + bh);
        MenuArt::Nine(draw, MenuArt::Row, a, end, 12.0f, S(9.0f), 1.0f);
        if (ImGui::IsMouseHoveringRect(a, end)) {
            if (yes != is_yes) {
                yes = is_yes;
                BbUiSfx::Play(BbUiSfx::Sound::Hover);
            }
            choose = choose || (ready && ImGui::IsMouseClicked(ImGuiMouseButton_Left));
        }
        const bool focused = yes == is_yes;
        if (focused) {
            draw->AddRect(ImVec2(a.x + S(2.0f), a.y + S(2.0f)), ImVec2(end.x - S(2.0f), end.y - S(2.0f)),
                          Bright(0.8f), 0.0f, 0, S(1.5f));
        }
        const char* label = view.question == 1 ? (is_yes ? T("With the team", "Всей командой") : T("Alone", "Одному"))
                                               : (is_yes ? T("Yes", "Да") : T("No", "Нет"));
        ts = ImGui::CalcTextSize(label);
        draw->AddText(ImVec2(a.x + (bw - ts.x) * 0.5f, a.y + (bh - ts.y) * 0.5f), focused ? Bright() : Plain(), label);
    }
    ImGui::PopFont();
    if (choose || cancel) {
        const bool accepted = choose && yes;
        BbUiSfx::Play(accepted ? BbUiSfx::Sound::TravelWarp : BbUiSfx::Sound::Cancel);
        bbcoop_team_travel_answer(accepted ? 1 : 0);
        view.question = 0; // until the next read
    }
}

} // namespace TeamTravel

int QueryCoopPointer() {
    return modal_open.load(std::memory_order_relaxed) ? 1 : 0;
}

} // namespace

void Init(const Vulkan::Instance& instance, ImFont* sans, const unsigned char* fallback_ttf,
          int fallback_ttf_size) {
    sans_font = sans;
    serif_font = sans;
    fallback_ttf_data = fallback_ttf;
    fallback_ttf_bytes = fallback_ttf_size;
    initialized = true;
    MenuArt::MarkInitTime();
    BbGrimoireArt::SetCommonTpfReader([] { return MenuArt::ReadGameFile("menu/common.tpf.dcx"); });
    bbgpu_add_pointer_query(&QueryCoopPointer);
    // BbMap3d::Init only caches Vulkan handles (zero allocations until Upload()); always init
    // unconditionally because libbbcoop.so loads ~25 ms AFTER BbOverlay::Init completes!
    BbMap3d::Init(instance);
}

void SyncFrame(float scale, bool /*menu_open*/) {
    base_scale = scale;
}

bool UpdateVisible() {
    if (!initialized || !bbcoop_active()) {
        modal_open.store(false, std::memory_order_relaxed);
        loading_cover.store(false, std::memory_order_relaxed);
        return false;
    }
    bbcoop_set_free_camera(BbSettings::Get().free_camera.load(std::memory_order_relaxed) ? 1 : 0);
    FreeCamera::flying = bbcoop_free_camera_on() != 0;
    const bool party = Party::Read();
    const bool pings = Pings::Read();
    const bool compass = Compass::Read();
    const bool skip_vote = SkipVote::Read();
    const bool was_invasion = Invasion::shown;
    const bool invasion = Invasion::Read();
    if (invasion && !was_invasion) {
        BbUiSfx::Play(BbUiSfx::Sound::InvasionOmen);
    }
    const bool rot = Party::ReadRot();
    const bool was_asking = TeamTravel::Asking();
    const bool team_travel = TeamTravel::Read();
    if (TeamTravel::Asking() && !was_asking) {
        TeamTravel::yes = true;
        BbUiSfx::Play(BbUiSfx::Sound::MenuOpen);
    }
    const bool was_team = Team::open;
    const bool offline = BbGameMenu::IsOfflineMode();
    Team::open = !offline && bbcoop_team_screen() != 0 && bbcoop_lobby_view(&Team::lobby) != 0;
    // Play authentic resonant bell chimes for incoming invites or teammates joining even while F2 is closed.
    {
        static int bg_poll_tick = 0;
        static bool bg_seen = false;
        static int prev_invites = 0;
        static int prev_members = 0;
        static bool prev_in_team = false;
        bbcoop_lobby snap{};
        bool have_snap = false;
        if (Team::open) {
            snap = Team::lobby;
            have_snap = true;
        } else if (++bg_poll_tick % 15 == 0 && bbcoop_lobby_view(&snap) != 0) {
            have_snap = true;
        }
        if (have_snap) {
            if (bg_seen) {
                if (snap.invite_count > prev_invites) {
                    BbUiSfx::Play(BbUiSfx::Sound::BellFriend);
                } else if (snap.in_team && prev_in_team && snap.member_count > prev_members) {
                    BbUiSfx::Play(BbUiSfx::Sound::BellFriend);
                }
            }
            bg_seen = true;
            prev_invites = snap.invite_count;
            prev_members = snap.member_count;
            prev_in_team = snap.in_team != 0;

            // Background Ready-Guest auto-launch on the Title Screen: even if a ready guest closed
            // Multiplayer (Esc / F2) while waiting on the Title Menu, launch straight into the hunt
            // the instant the leader starts the team!
            static bool bg_title_launch_fired = false;
            if (!snap.in_team || !snap.started || snap.playing) {
                bg_title_launch_fired = false;
            } else if (!Team::open && !Joining::open && !BbGrimoireLobby::IsAnimatingOut() &&
                       snap.menu && !snap.leader && !bg_title_launch_fired &&
                       BbGameMenu::IsDirectTitleLaunchReady()) {
                bool self_ready = false;
                for (int i = 0; i < snap.member_count; ++i) {
                    if (std::strcmp(snap.members[i].id, snap.me) == 0 && snap.members[i].ready != 0) {
                        self_ready = true;
                        break;
                    }
                }
                if (self_ready) {
                    std::vector<BbGameMenu::SaveSlotInfo> slots;
                    int last_slot = -1;
                    if (BbGameMenu::ReadSaveSlots(slots, last_slot) && !slots.empty()) {
                        const BbGameMenu::SaveSlotInfo* chosen = nullptr;
                        const int pref_slot = BbGrimoireLobby::SelectedSaveSlot();
                        if (pref_slot >= 0) {
                            for (const auto& s : slots) {
                                if (s.slot == pref_slot) {
                                    chosen = &s;
                                    break;
                                }
                            }
                        }
                        if (!chosen) {
                            for (const auto& s : slots) {
                                if (s.slot == last_slot) {
                                    chosen = &s;
                                    break;
                                }
                            }
                        }
                        if (!chosen) chosen = &slots.front();
                        bg_title_launch_fired = true;
                        char payload[128];
                        std::snprintf(payload, sizeof(payload), "%d:join|%s", chosen->slot, chosen->name.c_str());
                        bbcoop_lobby_request(BBCOOP_TEAM_TITLE_LAUNCH, payload);
                        if (BbGameMenu::RequestDirectTitleLaunch(chosen->slot)) {
                            BbUiSfx::Play(BbUiSfx::Sound::BellHost);
                        }
                    }
                }
            }
        }
    }
    if (Team::open != was_team) {
        if (Team::open) {
            if (!BbGrimoireLobby::ConsumeSuppressOpenSfx()) {
                BbUiSfx::Play(BbUiSfx::Sound::MenuOpen);
            }
        } else {
            BbUiSfx::Play(BbUiSfx::Sound::MenuClose);
        }
    }
    if (!Team::open) {
        if (was_team) {
            BbGrimoireLobby::OnClose();
        }
        Team::friends.open = false;
        Team::friends.online_typing = false;
        Team::settings.open = false;
        Team::asking = Team::Ask::None;
        Team::focus.prev_id.clear();
    }
    const bool was_joining = Joining::open;
    Joining::open = bbcoop_team_load_view(&Joining::load) != 0;
    if (Joining::open && !was_joining) {
        BbGrimoireLobby::OnHuntSyncOpen();
        bbcoop_lobby_view(&Team::lobby);
    }
    loading_cover.store(Joining::open, std::memory_order_relaxed);
    Map::was_open = Map::open;
    Map::open = bbcoop_map_screen() != 0;
    if (Map::open != Map::was_open) {
        BbUiSfx::Play(Map::open ? BbUiSfx::Sound::MenuOpen : BbUiSfx::Sound::MenuClose);
    }
    if (Map::open || Map::was_open || ++Map::shut_reads % 120 == 0) {
        bbcoop_map_view(&Map::view, Map::open ? 1 : 0);
        if (!Map::open && Map::view.in_world && Map::view.map != 0) {
            BbMapCharts::Get(Map::view.map);
        }
    }
    if (Map::open && !Map::was_open) {
        Map::state.fresh = true;
        Map::rebuild = true;
    }
    if (Team::open && !was_team) {
        BbGrimoireLobby::OnOpen();
        Team::focus.fresh = true;
        Team::focus.mouse_active = true;
        Team::focus.online_scroll = 0;
    }
    const bool takes = Team::open || Joining::open || Map::open || TeamTravel::Asking();
    modal_open.store(takes, std::memory_order_relaxed);
    return party || compass || pings || skip_vote || invasion || rot || team_travel ||
           Team::open || BbGrimoireLobby::IsAnimatingOut() || Joining::open || Map::open || FreeCamera::flying;
}

bool TakesEvents() {
    return bbcoop_active() && modal_open.load(std::memory_order_relaxed);
}

bool LoadingCover() {
    return bbcoop_active() && loading_cover.load(std::memory_order_relaxed);
}

bool HandleKeyDown(SDL_Keycode key, bool repeat, bool overlay_takes_events, bool prompt_active,
                   bool match_coop_menu, bool match_free_cam, bool (*close_insert_menu)()) {
    if (!initialized || !bbcoop_active() || repeat || prompt_active) {
        return false;
    }
    const auto& s = BbSettings::Get();
    if (!overlay_takes_events && s.team_pings.load(std::memory_order_relaxed)) {
        const int idx = std::clamp(s.ping_key.load(std::memory_order_relaxed), 0, BbSettings::PingKeyCount - 1);
        if (key == SDL_GetKeyFromName(BbSettings::PingKeyNames[idx])) {
            bbcoop_ping_aim();
            return false;
        }
    }
    if (!overlay_takes_events && match_free_cam && s.free_camera.load(std::memory_order_relaxed)) {
        bbcoop_free_camera_toggle();
        return true;
    }
    if (match_coop_menu) {
        if (BbGameMenu::IsOfflineMode() || BbGameMenu::IsTitleCharCreateActive()) {
            return false;
        }
        if (bbcoop_lobby probe; bbcoop_lobby_view(&probe)) {
            if (Team::open) {
                if (Team::lobby.menu) {
                    BbGrimoireLobby::RequestClose();
                } else {
                    BbGrimoireLobby::RequestCancelPreHunt();
                }
            } else if (!Map::open) {
                if (close_insert_menu) close_insert_menu();
                bbcoop_team_menu(2);
            }
            return true;
        }
    }
    if (!overlay_takes_events && key == SDLK_M && Map::view.in_world) {
        bbcoop_map_menu(2);
        return true;
    }
    return false;
}

void PrepareTextures(bool menu_open, bool quit_open) {
    if (!initialized || !bbcoop_active()) {
        return;
    }
    if (Party::shown || Joining::open) {
        Party::LoadGauge();
    }
    if (Team::open || Joining::open || Map::open || Party::shown || Compass::shown ||
        Pings::shown || Invasion::shown || SkipVote::shown || TeamTravel::shown) {
        MenuArt::Load();
    }
    MenuArt::LoadLanguage();
    Map::Refresh();
    if (Compass::shown && !menu_open && !quit_open && !Team::open && !Joining::open && !Map::open) {
        Compass::RefreshPortraits();
    }
}

void EnsureGrimoireArt() {
    if (!initialized) {
        return;
    }
    MenuArt::Load();
}

void EnsureBootArt() {
    if (!initialized) {
        return;
    }
    MenuArt::EnsureFontOnly();
    Party::LoadGauge();
}

bool DrawGameGaugeBar(ImDrawList* draw, ImVec2 b0, float width, float height, float fill,
                      ImU32 frame_tint, ImU32 fill_tint) {
    if (!initialized) {
        return false;
    }
    return Party::GameHpBarTinted(draw, b0, width, height, fill, frame_tint, fill_tint);
}

bool DrawKeyGuideIcon(ImDrawList* draw, std::string_view kg_name, ImVec2 p0, float size,
                      ImU32 tint) {
    if (!initialized) {
        return false;
    }
    const auto piece = MenuArt::KeyIcon(kg_name);
    if (!piece) {
        return false;
    }
    ImTextureData* tex = MenuArt::textures[*piece];
    if (!tex) {
        return false;
    }
    draw->AddImage(tex->GetTexRef(), p0, ImVec2(p0.x + size, p0.y + size), ImVec2(0, 0),
                   ImVec2(1, 1), tint);
    return true;
}

void KickAsyncPreload(bool bypass_delay) {
    if (!initialized) {
        return;
    }
    MenuArt::KickAsyncPreload(bypass_delay);
}

bool IsArtPreloadInFlight() {
    return initialized && MenuArt::IsPreloadInFlight();
}

bool HasReadyAsyncPreload() {
    return initialized && MenuArt::HasReadyAsyncPreload();
}

bool CommitAsyncPreloadIfReady() {
    if (!initialized) {
        return false;
    }
    return MenuArt::CommitAsyncPreloadIfReady();
}

ImFont* GrimoireFont() {
    return MenuArt::Font();
}

void Draw(vk::Rect2D game, bool menu_open, bool quit_open) {
    if (!initialized || !bbcoop_active()) {
        return;
    }
    // Always start HUD overlays at full master alpha (Grimoire fade-out sets < 1.0 later).
    BbGrimoireArt::SetMasterAlpha(1.0f);
    const BbPartyLayout::Rect frame{float(game.offset.x), float(game.offset.y),
                                    float(game.extent.width), float(game.extent.height)};
    BbPartyLayout::Shift hud_shift{};
    BbGuestHooks::HudEdgeShift(hud_shift.dx, hud_shift.dy);
    Party::shift = hud_shift;
    bbcoop_set_hud_shift(hud_shift.dx, hud_shift.dy);

    if (Party::shown && !menu_open) {
        Party::game = frame;
        Party::Draw();
    } else if (Party::rot_shown && !menu_open && !Team::open && !Joining::open && !Map::open) {
        Party::game = frame;
        Party::RotLine(ImGui::GetBackgroundDrawList());
    }
    if (Compass::shown && !menu_open && !quit_open && !Team::open && !Joining::open && !Map::open) {
        Compass::game = frame;
        Compass::Draw();
    }
    if (Pings::shown && !menu_open && !quit_open && !Team::open && !Joining::open && !Map::open) {
        Pings::game = frame;
        Pings::Draw();
    }
    if (FreeCamera::flying && !menu_open && !quit_open && !Team::open && !Joining::open && !Map::open) {
        FreeCamera::Draw(frame.x, frame.y, frame.w, frame.h);
    }
    if (SkipVote::shown && !menu_open && !quit_open && !Team::open && !Joining::open) {
        SkipVote::game = frame;
        SkipVote::Draw();
    }
    if (Invasion::shown && !menu_open && !quit_open && !Team::open && !Joining::open && !Map::open) {
        Invasion::game = frame;
        Invasion::Draw();
    }
    if (Team::open && !menu_open) {
        static const bool use_legacy_ui = []() {
            const char* v = std::getenv("BB_OLD_COOP_UI");
            return v && v[0] == '1';
        }();
        if (use_legacy_ui) {
            Team::Screen();
        } else {
            BbGrimoireLobby::Draw(Team::lobby, MenuArt::Font(), base_scale, Map::view.in_world != 0);
        }
    } else if (BbGrimoireLobby::IsAnimatingOut() && !menu_open) {
        BbGrimoireLobby::DrawClosing(MenuArt::Font(), base_scale);
    }
    if (Joining::open && !menu_open) {
        static const bool use_legacy_ui = []() {
            const char* v = std::getenv("BB_OLD_COOP_UI");
            return v && v[0] == '1';
        }();
        if (use_legacy_ui || !BbGrimoireArt::IsReady()) {
            Joining::Screen();
        } else {
            const auto draw_logo = [](ImDrawList* draw, ImVec2 p0, ImVec2 p1, float alpha) -> bool {
                if (!MenuArt::Has(MenuArt::Logo)) return false;
                const ImVec2 sz = MenuArt::SizeOf(MenuArt::Logo);
                if (sz.x <= 0.0f || sz.y <= 0.0f) return false;
                const float w = p1.x - p0.x;
                const float h = w * (sz.y / sz.x);
                const float cy = (p0.y + p1.y) * 0.5f;
                MenuArt::Draw(draw, MenuArt::Logo, ImVec2(p0.x, cy - h * 0.5f),
                              ImVec2(p1.x, cy + h * 0.5f), alpha);
                return true;
            };
            const auto draw_rune = [](ImDrawList* draw, int idx, ImVec2 p0, ImVec2 p1, float alpha) -> bool {
                MenuArt::Rune(draw, idx, p0, p1, alpha);
                return true;
            };
            BbGrimoireLobby::DrawHuntSyncScreen(Joining::load, Team::lobby, MenuArt::Font(),
                                                Party::GameHpBar, draw_logo, draw_rune);
        }
    }
    if (Map::open && !menu_open && !Team::open && !Joining::open) {
        Map::Screen();
    }
    if (TeamTravel::shown && !menu_open && !quit_open && !Team::open && !Joining::open && !Map::open) {
        TeamTravel::Draw(ImGui::GetIO().DisplaySize);
    }
}

void Draw3dMap(vk::CommandBuffer cmdbuf) {
    if (!initialized || !bbcoop_active()) {
        return;
    }
    BbMap3d::Draw(cmdbuf);
}

void DrawSettingsSection(bool& dirty) {
    if (!bbcoop_active()) {
        return;
    }
    auto& s = BbSettings::Get();
    const auto T = BbSettings::MenuText;
    ImGui::SeparatorText(T("Yharnam Together (Co-op HUD)", "Yharnam Together (Co-op HUD)"));
    ImGui::TextDisabled("%s", T("Hotkeys: F2 = Team Lobby, M = World Map, T = Ping, F7 = Free Camera",
                                "Клавиши: F2 = Лобби, M = Карта, T = Пинг, F7 = Свободная камера"));

    auto toggle = [&](const char* label, std::atomic<bool>& opt) {
        bool v = opt.load(std::memory_order_relaxed);
        if (ImGui::Checkbox(label, &v)) {
            opt.store(v, std::memory_order_relaxed);
            dirty = true;
        }
    };

    toggle(T("Teammate Compass", "Компас союзников"), s.compass);
    if (s.compass.load(std::memory_order_relaxed)) {
        const char* pos_items[] = {T("Top", "Сверху"), T("Bottom", "Снизу"), T("Reticle Ring", "Кольцо по центру")};
        int pos = std::clamp(s.compass_position.load(std::memory_order_relaxed), 0, BbSettings::CompassPositionCount - 1);
        if (ImGui::Combo(T("Compass Position", "Позиция компаса"), &pos, pos_items, BbSettings::CompassPositionCount)) {
            s.compass_position.store(pos, std::memory_order_relaxed);
            dirty = true;
        }
    }
    toggle(T("Bloodstain Marker on Compass & Map", "Метка пятна крови на компасе и карте"), s.bloodstains);
    toggle(T("Team Pings", "Пинги отряда"), s.team_pings);
    if (s.team_pings.load(std::memory_order_relaxed)) {
        int pk = std::clamp(s.ping_key.load(std::memory_order_relaxed), 0, BbSettings::PingKeyCount - 1);
        if (ImGui::Combo(T("Ping Key", "Клавиша пинга"), &pk, BbSettings::PingKeyNames, BbSettings::PingKeyCount)) {
            s.ping_key.store(pk, std::memory_order_relaxed);
            dirty = true;
        }
    }
    toggle(T("Map Fog of War", "Туман войны на карте"), s.map_fog);
    {
        const char* m3d_items[] = {T("Off (2D)", "Выкл (2D)"), T("Prerendered", "Предрендер"), T("Live 3D", "Живая 3D")};
        int m3d = std::clamp(s.map_3d.load(std::memory_order_relaxed), 0, BbSettings::Map3dCount - 1);
        if (ImGui::Combo(T("World Map 3D View", "3D-режим карты мира"), &m3d, m3d_items, BbSettings::Map3dCount)) {
            s.map_3d.store(m3d, std::memory_order_relaxed);
            dirty = true;
        }
    }
    toggle(T("Co-op Free Camera (F7 / L3+Square)", "Свободная камера коопа (F7 / L3+Square)"), s.free_camera);
    toggle(T("Menu & Co-op UI Sounds", "Звуки меню и коопа"), s.ui_sfx);
}

} // namespace BbCoopHud

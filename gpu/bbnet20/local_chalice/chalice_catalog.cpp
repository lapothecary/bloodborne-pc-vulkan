// SPDX-License-Identifier: GPL-2.0-or-later
// Bloodborne Chalice Dungeon catalog, FormData v5 codec, and deterministic Isaac-seed generator.

#include "chalice_form_data.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>

namespace BbLocalChalice {
namespace {

constexpr std::size_t kMaxDynamicChannels = 1024;
constexpr std::uint64_t kChannelIdMask = 0x000FFFFFFFFFFFFFULL; // Safe 52-bit positive integer for JSON/double & s64.
constexpr std::uint64_t kChannelIdFloor = 0x00010000ULL;

// Exact 15 Root Chalice pools extracted from Bloodborne 1.09 gameparam.parambnd.dcx
// (HolygrailExParam + DungeonSubFeatLotParam). All 2,300 map layouts verified on disk (0 missing).
struct LotChoice {
    std::uint32_t lot_id;
    std::uint8_t count;
    std::array<std::uint8_t, 4> features;
};

struct RootChalicePool {
    std::uint32_t holygrail_id;
    std::uint8_t depth;
    std::uint8_t gtype; // 0=Pthumeru, 1=Hintertomb, 2=Loran, 3=Isz
    std::uint16_t base_map;
    std::uint16_t map_count;
    bool is_sinister;
    std::uint8_t auto_count;
    std::array<LotChoice, 5> auto_lots;
    std::uint8_t rite_count;
    std::array<LotChoice, 3> rite_lots;
};

constexpr std::array<RootChalicePool, 15> kRootPools = {{
    // Depth 1 Pthumeru Root
    {6100, 1, 0, 100, 100, false, 3, {{{9910030, 4, {30, 31, 32, 33}}, {9910035, 1, {35, 0, 0, 0}}, {9910050, 1, {50, 0, 0, 0}}, {}, {}}}, 0, {}},
    // Depth 2 Pthumeru Root
    {6200, 2, 0, 200, 100, false, 5, {{{9920030, 4, {30, 31, 32, 33}}, {9920035, 1, {36, 0, 0, 0}}, {9920050, 1, {50, 0, 0, 0}}, {9920060, 1, {60, 0, 0, 0}}, {997700000, 1, {77, 0, 0, 0}}}}, 1, {{{20010, 1, {11, 0, 0, 0}}, {}, {}}},},
    // Depth 2 Hintertomb Root
    {6210, 2, 1, 210, 100, false, 5, {{{9921030, 4, {30, 31, 32, 33}}, {9921035, 1, {35, 0, 0, 0}}, {9921050, 1, {51, 0, 0, 0}}, {9921060, 1, {60, 0, 0, 0}}, {9921011, 1, {10, 0, 0, 0}}}}, 1, {{{21010, 1, {11, 0, 0, 0}}, {}, {}}},},
    // Depth 3 Lower Pthumeru Root
    {6300, 3, 0, 300, 100, false, 4, {{{9930030, 4, {30, 31, 32, 33}}, {9930035, 1, {36, 0, 0, 0}}, {9930050, 1, {50, 0, 0, 0}}, {9930060, 2, {61, 62, 0, 0}}, {}}}, 2, {{{30010, 1, {11, 0, 0, 0}}, {30020, 4, {20, 21, 22, 24}}, {}}},},
    // Depth 3 Sinister Lower Pthumeru Root
    {6302, 3, 0, 302, 100, true, 4, {{{9930230, 2, {30, 32, 0, 0}}, {9930235, 1, {36, 0, 0, 0}}, {9930250, 1, {50, 0, 0, 0}}, {995010130, 1, {92, 0, 0, 0}}, {}}}, 1, {{{30240, 1, {40, 0, 0, 0}}, {}, {}}},},
    // Depth 3 Lower Hintertomb Root
    {6310, 3, 1, 310, 100, false, 5, {{{9931030, 4, {30, 31, 32, 33}}, {9931035, 1, {37, 0, 0, 0}}, {9931050, 1, {51, 0, 0, 0}}, {9931060, 1, {60, 0, 0, 0}}, {9931011, 1, {10, 0, 0, 0}}}}, 2, {{{31010, 1, {11, 0, 0, 0}}, {31020, 4, {20, 21, 22, 24}}, {}}},},
    // Depth 3 Sinister Lower Hintertomb Root
    {6312, 3, 1, 312, 100, true, 4, {{{9931230, 2, {30, 32, 0, 0}}, {9931235, 1, {37, 0, 0, 0}}, {9931250, 1, {51, 0, 0, 0}}, {9931211, 1, {10, 0, 0, 0}}, {}}}, 1, {{{31240, 1, {40, 0, 0, 0}}, {}, {}}},},
    // Depth 4 Defiled Pthumeru Root
    {6401, 4, 0, 401, 200, false, 5, {{{9940130, 4, {30, 31, 32, 33}}, {9940135, 1, {36, 0, 0, 0}}, {9940150, 1, {50, 0, 0, 0}}, {9940160, 2, {61, 62, 0, 0}}, {9940111, 2, {13, 14, 0, 0}}}}, 3, {{{40110, 1, {11, 0, 0, 0}}, {40120, 4, {20, 21, 22, 24}}, {40170, 1, {73, 0, 0, 0}}}},},
    // Depth 4 Ailing Loran Root
    {6420, 4, 2, 420, 200, false, 4, {{{9942030, 4, {30, 31, 32, 33}}, {9942035, 1, {35, 0, 0, 0}}, {9942050, 1, {52, 0, 0, 0}}, {9942060, 1, {60, 0, 0, 0}}, {}}}, 2, {{{42010, 1, {11, 0, 0, 0}}, {42020, 4, {20, 21, 22, 24}}, {}}},},
    // Depth 5 Great Pthumeru Ihyll Root
    {6500, 5, 0, 500, 200, false, 5, {{{9950030, 4, {30, 31, 32, 33}}, {9950035, 1, {36, 0, 0, 0}}, {9950050, 1, {54, 0, 0, 0}}, {9950060, 2, {61, 62, 0, 0}}, {9950011, 2, {13, 14, 0, 0}}}}, 3, {{{50010, 1, {11, 0, 0, 0}}, {50020, 4, {20, 21, 22, 24}}, {50070, 1, {73, 0, 0, 0}}}},},
    // Depth 5 Sinister Pthumeru Ihyll Root
    {6502, 5, 0, 502, 200, true, 5, {{{9950230, 2, {30, 32, 0, 0}}, {9950235, 1, {36, 0, 0, 0}}, {9950250, 1, {54, 0, 0, 0}}, {995010130, 1, {92, 0, 0, 0}}, {9950211, 2, {13, 14, 0, 0}}}}, 1, {{{50240, 1, {40, 0, 0, 0}}, {}, {}}},},
    // Depth 5 Lower Loran Root
    {6520, 5, 2, 520, 200, false, 4, {{{9952030, 4, {30, 31, 32, 33}}, {9952035, 1, {38, 0, 0, 0}}, {9952050, 1, {52, 0, 0, 0}}, {9952060, 1, {60, 0, 0, 0}}, {}}}, 3, {{{52010, 1, {11, 0, 0, 0}}, {52020, 4, {20, 21, 22, 24}}, {52070, 1, {73, 0, 0, 0}}}},},
    // Depth 5 Sinister Lower Loran Root
    {6522, 5, 2, 522, 200, true, 3, {{{9952230, 2, {30, 32, 0, 0}}, {9952235, 1, {38, 0, 0, 0}}, {9952250, 1, {52, 0, 0, 0}}, {}, {}}}, 1, {{{52240, 1, {40, 0, 0, 0}}, {}, {}}},},
    // Depth 5 Isz Root
    {6530, 5, 3, 530, 200, false, 5, {{{9953030, 4, {80, 81, 82, 83}}, {9953035, 1, {39, 0, 0, 0}}, {9953050, 1, {53, 0, 0, 0}}, {9953060, 2, {67, 68, 0, 0}}, {9953015, 1, {15, 0, 0, 0}}}}, 3, {{{53010, 1, {11, 0, 0, 0}}, {53020, 4, {20, 21, 22, 24}}, {53070, 1, {73, 0, 0, 0}}}},},
    // Depth 5 Sinister Isz Root
    {6532, 5, 3, 532, 200, true, 5, {{{9953230, 3, {80, 82, 79, 0}}, {9953235, 1, {39, 0, 0, 0}}, {9953250, 1, {53, 0, 0, 0}}, {995010120, 1, {91, 0, 0, 0}}, {9953215, 1, {15, 0, 0, 0}}}}, 1, {{{53240, 1, {40, 0, 0, 0}}, {}, {}}},},
}};

const char* GrailTypeName(std::uint32_t gtype) noexcept {
    switch (gtype) {
    case 0: return "pthumeru";
    case 1: return "hintertomb";
    case 2: return "loran";
    case 3: return "isz";
    default: return "pthumeru";
    }
}

const char* GrailTypeLabelEn(std::uint32_t gtype) noexcept {
    switch (gtype) {
    case 0: return "Pthumeru";
    case 1: return "Hintertomb";
    case 2: return "Loran";
    case 3: return "Isz";
    default: return "Pthumeru";
    }
}

const char* GrailTypeLabelRu(std::uint32_t gtype) noexcept {
    switch (gtype) {
    case 0: return "Птумеру";
    case 1: return "Задняя гробница";
    case 2: return "Лоран";
    case 3: return "Изз";
    default: return "Птумеру";
    }
}

std::uint64_t DeterministicChannelId(std::string_view key) noexcept {
    const std::uint64_t h = Fnv1a64(key);
    return (h & kChannelIdMask) | kChannelIdFloor;
}

void CopyAsciiTruncated(std::array<char, 16>& dst, std::string_view src) noexcept {
    dst.fill('\0');
    const std::size_t n = std::min<std::size_t>(src.size(), dst.size() - 1);
    for (std::size_t i = 0; i < n; ++i) {
        const unsigned char c = static_cast<unsigned char>(src[i]);
        dst[i] = (c >= 0x20 && c < 0x7F) ? static_cast<char>(c) : '_';
    }
}

void CopyUtf8ToUtf16LeTruncated(std::array<char16_t, 17>& dst, std::string_view utf8) noexcept {
    dst.fill(u'\0');
    std::size_t out = 0;
    std::size_t i = 0;
    while (i < utf8.size() && out < 16) {
        const unsigned char b0 = static_cast<unsigned char>(utf8[i]);
        char32_t cp = 0;
        if (b0 < 0x80) {
            cp = b0;
            i += 1;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < utf8.size()) {
            cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu);
            i += 2;
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < utf8.size()) {
            cp = ((b0 & 0x0Fu) << 12) |
                 ((static_cast<unsigned char>(utf8[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(utf8[i + 2]) & 0x3Fu);
            i += 3;
        } else {
            // Skip invalid/4-byte sequences gracefully.
            i += 1;
            continue;
        }
        if (cp != 0 && cp <= 0xFFFF) {
            dst[out++] = static_cast<char16_t>(cp);
        }
    }
    dst[out] = u'\0';
}

std::uint32_t ParseU32Json(const nlohmann::json& j, std::uint32_t fallback = 0) {
    if (j.is_number_unsigned()) {
        return static_cast<std::uint32_t>(j.get<std::uint64_t>());
    }
    if (j.is_number_integer()) {
        return static_cast<std::uint32_t>(j.get<std::int64_t>());
    }
    if (j.is_string()) {
        const std::string s = j.get<std::string>();
        if (s.empty()) return fallback;
        char* end = nullptr;
        const unsigned long long v = std::strtoull(s.c_str(), &end, 0);
        if (end && end != s.c_str()) {
            return static_cast<std::uint32_t>(v);
        }
    }
    return fallback;
}

std::string SafeStr(const nlohmann::json& obj, const char* key, const std::string& fallback = {}) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return fallback;
    return it->get<std::string>();
}

int SafeInt(const nlohmann::json& obj, const char* key, int fallback = 0) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end()) return fallback;
    if (it->is_number_integer()) return static_cast<int>(it->get<std::int64_t>());
    if (it->is_number_unsigned()) return static_cast<int>(it->get<std::uint64_t>());
    if (it->is_number_float()) return static_cast<int>(it->get<double>());
    return fallback;
}

bool SafeBool(const nlohmann::json& obj, const char* key, bool fallback = false) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_boolean()) return fallback;
    return it->get<bool>();
}

std::optional<ChaliceEntry> ParseJsonGlyphEntry(const nlohmann::json& item) {
    if (!item.is_object()) return std::nullopt;
    const auto glyph_opt = NormalizeAndValidateGlyph(SafeStr(item, "glyph"));
    if (!glyph_opt) return std::nullopt;

    ChaliceEntry e;
    e.glyph = *glyph_opt;
    e.featured = SafeBool(item, "featured", false);
    e.category = SafeStr(item, "category", "gems");

    if (const auto it = item.find("name"); it != item.end() && it->is_object()) {
        e.name_en = SafeStr(*it, "en", e.glyph);
        e.name_ru = SafeStr(*it, "ru", e.name_en);
    } else {
        e.name_en = SafeStr(item, "name", e.glyph);
        e.name_ru = e.name_en;
    }

    if (const auto it = item.find("description"); it != item.end() && it->is_object()) {
        e.desc_en = SafeStr(*it, "en", "");
        e.desc_ru = SafeStr(*it, "ru", e.desc_en);
    } else {
        e.desc_en = SafeStr(item, "description", "");
        e.desc_ru = e.desc_en;
    }

    e.holy_grail_type_id = static_cast<std::uint32_t>(std::clamp(SafeInt(item, "holy_grail_type_id", 0), 0, 3));
    e.chalice_type = SafeStr(item, "chalice_type", GrailTypeName(e.holy_grail_type_id));
    e.depth = static_cast<std::uint32_t>(std::clamp(SafeInt(item, "depth", 1), 1, 8));
    e.fixed_or_general = static_cast<std::uint32_t>(SafeInt(item, "fixed_or_general", 1) == 2 ? 2 : 1);
    e.share_level = 2; // Open (publicly accessible; 0=Private, 1=Closed, 2=Open)
    e.status = 1;
    e.channel_id = DeterministicChannelId("bb:chalice:curated:" + e.glyph);
    e.create_user_id = 1001;
    e.create_chara_id = 1;

    ChaliceFormDataV5 form{};
    bool have_form = false;

    // Priority 1: raw Base64 FormData v5 dump (if provided and valid).
    const std::string b64_raw = SafeStr(item, "form_data_b64");
    if (!b64_raw.empty()) {
        if (const auto decoded = DecodeFormDataV5(b64_raw)) {
            form = *decoded;
            e.form_data_b64 = EncodeFormDataV5(form);
            have_form = true;
        }
    }

    // Priority 2: structured 'form' object packed deterministically to 140 bytes.
    if (!have_form) {
        const auto fit = item.find("form");
        if (fit == item.end() || !fit->is_object()) {
            return std::nullopt;
        }
        form.version = kFormDataVersion5;
        form.size = kFormDataV5Size;
        form.map_id = fit->contains("map_id") ? ParseU32Json((*fit)["map_id"], 0) : 0;
        form.holygrail_id = fit->contains("holygrail_id") ? ParseU32Json((*fit)["holygrail_id"], 0) : 0;
        if (form.map_id == 0) {
            return std::nullopt;
        }
        for (auto& slot : form.features) {
            slot.sub_feat_lot_id = kUnusedSlot;
            slot.feature_id = kUnusedSlot;
        }
        if (const auto sit = fit->find("features"); sit != fit->end() && sit->is_array()) {
            const std::size_t n = std::min<std::size_t>(sit->size(), form.features.size());
            for (std::size_t i = 0; i < n; ++i) {
                const auto& pair = (*sit)[i];
                if (pair.is_array() && pair.size() >= 2) {
                    form.features[i].sub_feat_lot_id = ParseU32Json(pair[0], kUnusedSlot);
                    form.features[i].feature_id = ParseU32Json(pair[1], kUnusedSlot);
                }
            }
        }
        CopyAsciiTruncated(form.creator_psn_id, SafeStr(*fit, "creator_psn", "TombProspector"));
        CopyUtf8ToUtf16LeTruncated(form.creator_char_name, SafeStr(*fit, "creator_name", e.glyph));
        e.form_data_b64 = EncodeFormDataV5(form);
        have_form = true;
    }

    if (!have_form || e.form_data_b64.size() != kFormDataV5Base64Len) {
        return std::nullopt;
    }

    // Compute exact SubFeatureFlag & FixedOrGeneral directly from the packed FormData v5.
    e.sub_feature_flag = ComputeSubFeatureFlag(form);
    if (IsFixedStoryDungeon(form)) {
        e.fixed_or_general = 2;
    }
    e.rites.fetid = (e.sub_feature_flag & kSubFeatBitFetid) != 0;
    e.rites.rotted = (e.sub_feature_flag & kSubFeatBitRotted) != 0;
    e.rites.sinister = (e.sub_feature_flag & kSubFeatBitSinister) != 0;
    e.rites.cursed = (e.sub_feature_flag & kSubFeatBitCursed) != 0;
    e.rites.terrible_curse = false;
    for (const auto& s : form.features) {
        if (s.feature_id == 71 || s.feature_id == 72) {
            e.rites.terrible_curse = true;
        }
    }
    return e;
}

} // namespace

// ---- Pure FormData v5 / hash / Base64 / validation helpers -------------------------------------

std::uint32_t BuildMapId(std::uint16_t base_map, std::uint16_t map_idx) noexcept {
    // Matches eboot.bin 0x1f1fbc0: dec = 29000000 + base_map * 1000 + map_idx
    const std::uint32_t dec = 29000000u + static_cast<std::uint32_t>(base_map) * 1000u +
                              static_cast<std::uint32_t>(map_idx);
    const std::uint32_t aa = (dec / 1000000u) % 100u;
    const std::uint32_t bb = (dec / 10000u) % 100u;
    const std::uint32_t cc = (dec / 100u) % 100u;
    const std::uint32_t dd = dec % 100u;
    return (aa << 24) | (bb << 16) | (cc << 8) | dd;
}

std::uint32_t ComputeSubFeatureFlag(const ChaliceFormDataV5& form) noexcept {
    // Matches eboot.bin 0x1a9a87f + DungeonFeatureParam[+0x07].
    std::uint32_t mask = 0;
    for (const auto& slot : form.features) {
        const std::uint32_t fid = slot.feature_id;
        if (fid == kUnusedSlot) continue;
        if (fid == 11) {
            mask |= kSubFeatBitFetid;
        } else if (fid >= 20 && fid <= 29) {
            mask |= kSubFeatBitRotted;
        } else if (fid == 40) {
            mask |= kSubFeatBitSinister;
        } else if (fid == 73) {
            mask |= kSubFeatBitCursed;
        } else if (fid == 45) {
            mask |= kSubFeatBitFixed;
        }
    }
    return mask;
}

bool IsFixedStoryDungeon(const ChaliceFormDataV5& form) noexcept {
    // Matches eboot.bin 0x1a9b13b..0x1a9b19e (checks all 9 slots for feature_id == 0x2d == 45).
    for (const auto& slot : form.features) {
        if (slot.feature_id == 45) return true;
    }
    return false;
}

std::uint64_t Fnv1a64(std::string_view s) noexcept {
    std::uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= static_cast<std::uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

std::uint64_t SplitMix64(std::uint64_t& state) noexcept {
    std::uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31);
}

std::string Base64Encode(const std::uint8_t* data, std::size_t len) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (std::size_t i = 0; i < len; i += 3) {
        const std::uint32_t b0 = data[i];
        const std::uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0;
        const std::uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0;
        const std::uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kAlphabet[(triple >> 18) & 0x3Fu]);
        out.push_back(kAlphabet[(triple >> 12) & 0x3Fu]);
        out.push_back((i + 1 < len) ? kAlphabet[(triple >> 6) & 0x3Fu] : '=');
        out.push_back((i + 2 < len) ? kAlphabet[triple & 0x3Fu] : '=');
    }
    return out;
}

std::optional<std::vector<std::uint8_t>> Base64Decode(std::string_view encoded) {
    static constexpr auto kTable = [] {
        std::array<std::int8_t, 256> t{};
        t.fill(-1);
        for (int i = 0; i < 26; ++i) t[static_cast<std::size_t>('A' + i)] = static_cast<std::int8_t>(i);
        for (int i = 0; i < 26; ++i) t[static_cast<std::size_t>('a' + i)] = static_cast<std::int8_t>(26 + i);
        for (int i = 0; i < 10; ++i) t[static_cast<std::size_t>('0' + i)] = static_cast<std::int8_t>(52 + i);
        t[static_cast<std::size_t>('+')] = 62;
        t[static_cast<std::size_t>('/')] = 63;
        return t;
    }();

    std::vector<std::uint8_t> out;
    out.reserve((encoded.size() / 4) * 3);
    std::uint32_t val = 0;
    int valb = -8;
    for (unsigned char c : encoded) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == '=') break;
        const std::int8_t d = kTable[c];
        if (d < 0) return std::nullopt;
        val = (val << 6) | static_cast<std::uint32_t>(d);
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<std::uint8_t>((val >> valb) & 0xFFu));
            valb -= 8;
        }
    }
    return out;
}

std::string EncodeFormDataV5(const ChaliceFormDataV5& form) {
    static_assert(sizeof(ChaliceFormDataV5) == kFormDataV5Size);
    return Base64Encode(reinterpret_cast<const std::uint8_t*>(&form), sizeof(form));
}

std::optional<ChaliceFormDataV5> DecodeFormDataV5(std::string_view b64) {
    const auto raw = Base64Decode(b64);
    if (!raw || raw->size() != kFormDataV5Size) {
        return std::nullopt;
    }
    ChaliceFormDataV5 form{};
    std::memcpy(&form, raw->data(), sizeof(form));
    if (form.version != kFormDataVersion5 || form.size != kFormDataV5Size) {
        return std::nullopt;
    }
    form.creator_psn_id[15] = '\0';
    form.creator_char_name[16] = u'\0';
    return form;
}

std::optional<std::string> NormalizeAndValidateGlyph(std::string_view raw) {
    // Strip ASCII whitespace (including optional visual space between 4+4 halves like "cumm mfpk"),
    // lowercase [A-Z], and reject empty / >8 alphanumeric chars / non-ASCII / Cyrillic / symbols.
    std::string out;
    out.reserve(8);
    for (unsigned char c : raw) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            continue;
        }
        if (c >= 'a' && c <= 'z') {
            out.push_back(static_cast<char>(c));
        } else if (c >= 'A' && c <= 'Z') {
            out.push_back(static_cast<char>(c - 'A' + 'a'));
        } else if (c >= '0' && c <= '9') {
            out.push_back(static_cast<char>(c));
        } else {
            // Reject Cyrillic, UTF-8 multibyte, punctuation, control chars.
            return std::nullopt;
        }
        if (out.size() > 8) {
            return std::nullopt;
        }
    }
    if (out.empty()) {
        return std::nullopt;
    }
    return out;
}

ChaliceEntry GenerateIsaacSeedEntry(std::string_view normalized_glyph,
                                    int forced_gtype,
                                    int forced_depth) {
    std::uint64_t rng = Fnv1a64(normalized_glyph) ^ 0x517CC1B727220A95ULL;
    // Collect eligible root pools matching optional filters.
    std::array<std::size_t, kRootPools.size()> pool_indices{};
    std::size_t pool_count = 0;
    for (std::size_t i = 0; i < kRootPools.size(); ++i) {
        const auto& p = kRootPools[i];
        if (forced_gtype >= 0 && p.gtype != static_cast<std::uint8_t>(forced_gtype)) continue;
        if (forced_depth >= 1 && p.depth != static_cast<std::uint8_t>(forced_depth)) continue;
        pool_indices[pool_count++] = i;
    }
    if (pool_count == 0) {
        // Fallback: relax depth filter first, then all pools.
        for (std::size_t i = 0; i < kRootPools.size(); ++i) {
            if (forced_gtype >= 0 && kRootPools[i].gtype != static_cast<std::uint8_t>(forced_gtype)) continue;
            pool_indices[pool_count++] = i;
        }
    }
    if (pool_count == 0) {
        for (std::size_t i = 0; i < kRootPools.size(); ++i) {
            pool_indices[pool_count++] = i;
        }
    }

    const RootChalicePool& pool = kRootPools[pool_indices[SplitMix64(rng) % pool_count]];
    const std::uint16_t map_idx = static_cast<std::uint16_t>(SplitMix64(rng) % pool.map_count);

    ChaliceFormDataV5 form{};
    form.version = kFormDataVersion5;
    form.size = kFormDataV5Size;
    form.map_id = BuildMapId(pool.base_map, map_idx);
    form.holygrail_id = pool.holygrail_id;
    for (auto& slot : form.features) {
        slot.sub_feat_lot_id = kUnusedSlot;
        slot.feature_id = kUnusedSlot;
    }

    // Fill slots 0..4 with authentic auto-features for this HolygrailExParam pool.
    for (std::uint8_t i = 0; i < pool.auto_count && i < 5; ++i) {
        const auto& lot = pool.auto_lots[i];
        form.features[i].sub_feat_lot_id = lot.lot_id;
        if (lot.count > 0) {
            form.features[i].feature_id = lot.features[SplitMix64(rng) % lot.count];
        }
    }

    // Fill slots 5..8 with deterministic rites: Sinister pools always roll Sinister;
    // standard pools deterministically roll optional Fetid / Rotted / Cursed (~35% each).
    std::size_t rite_slot = 5;
    for (std::uint8_t i = 0; i < pool.rite_count && rite_slot < 9; ++i) {
        const auto& lot = pool.rite_lots[i];
        const bool enable_rite = pool.is_sinister || ((SplitMix64(rng) % 100u) < 35u);
        if (enable_rite && lot.count > 0) {
            form.features[rite_slot].sub_feat_lot_id = lot.lot_id;
            form.features[rite_slot].feature_id = lot.features[SplitMix64(rng) % lot.count];
            ++rite_slot;
        }
    }

    CopyAsciiTruncated(form.creator_psn_id, "IsaacSeed");
    CopyUtf8ToUtf16LeTruncated(form.creator_char_name, normalized_glyph);

    ChaliceEntry e;
    e.glyph = std::string(normalized_glyph);
    e.featured = false;
    e.is_isaac_generated = true;
    e.category = "generated";
    e.chalice_type = GrailTypeName(pool.gtype);
    e.holy_grail_type_id = pool.gtype;
    e.depth = pool.depth;
    e.fixed_or_general = 1;
    e.sub_feature_flag = ComputeSubFeatureFlag(form);
    e.rites.fetid = (e.sub_feature_flag & kSubFeatBitFetid) != 0;
    e.rites.rotted = (e.sub_feature_flag & kSubFeatBitRotted) != 0;
    e.rites.sinister = (e.sub_feature_flag & kSubFeatBitSinister) != 0;
    e.rites.cursed = (e.sub_feature_flag & kSubFeatBitCursed) != 0;
    e.channel_id = DeterministicChannelId("bb:chalice:isaac:" + e.glyph);
    e.create_user_id = 1002;
    e.create_chara_id = 1;
    e.share_level = 2; // Open
    e.status = 1;
    e.form_data_b64 = EncodeFormDataV5(form);

    char title_en[128];
    char title_ru[160];
    std::snprintf(title_en, sizeof(title_en), "Seed %s — Depth %u %s Root (#%u)",
                  e.glyph.c_str(), e.depth, GrailTypeLabelEn(e.holy_grail_type_id), unsigned(map_idx));
    std::snprintf(title_ru, sizeof(title_ru), "Сид %s — Глубина %u %s (#%u)",
                  e.glyph.c_str(), e.depth, GrailTypeLabelRu(e.holy_grail_type_id), unsigned(map_idx));
    e.name_en = title_en;
    e.name_ru = title_ru;
    e.desc_en = "Deterministically generated root labyrinth from your glyph seed.";
    e.desc_ru = "Детерминированно сгенерированный корневой лабиринт по сиду вашего глифа.";
    return e;
}

nlohmann::json ToChannelJson(const ChaliceEntry& entry, const std::string& iso_utc_now) {
    // Exact field names and types read by Bloodborne 1.09 channel parser at eboot.bin 0x1e89da0.
    // CRITICAL (0x1e89f69): JSON "FormDataVersion" MUST be 0 or eboot skips Base64-decoding FormData!
    // The internal binary struct header inside FormData holds version == 5 and size == 0x8C.
    return nlohmann::json{
        {"ChannelId", entry.channel_id},
        {"ShareLevel", entry.share_level},
        {"Status", entry.status},
        {"FormDataVersion", kFormDataWireVersion},
        {"FormData", entry.form_data_b64},
        {"DiscernmentWord", entry.glyph},
        {"RitualLevel", entry.depth},
        {"HolyGrailTypeId", entry.holy_grail_type_id},
        {"FixedOrGeneral", entry.fixed_or_general},
        {"SubFeatureFlag", entry.sub_feature_flag},
        {"CreateUserId", entry.create_user_id},
        {"CreateCharaId", entry.create_chara_id},
        {"CreateDate", iso_utc_now},
        {"LastPlayDate", iso_utc_now},
        {"TurnoutLevel", 0},
        {"WishMaterialList", nlohmann::json::array()},
    };
}

// ---- ChaliceCatalog -----------------------------------------------------------------------------

std::size_t ChaliceCatalog::LoadJsonInternal(const std::filesystem::path& path, bool is_override) {
    std::ifstream f(path);
    if (!f.is_open()) {
        return 0;
    }
    nlohmann::json doc;
    try {
        f >> doc;
    } catch (...) {
        return 0;
    }

    const nlohmann::json* arr = nullptr;
    if (doc.is_object()) {
        if (const auto it = doc.find("glyphs"); it != doc.end() && it->is_array()) {
            arr = &(*it);
        }
    } else if (doc.is_array()) {
        arr = &doc;
    }
    if (!arr) {
        return 0;
    }

    std::lock_guard lk(mu_);
    if (!is_override) {
        curated_.clear();
        curated_by_glyph_.clear();
        curated_by_channel_.clear();
    }

    std::size_t loaded = 0;
    for (const auto& item : *arr) {
        auto parsed = ParseJsonGlyphEntry(item);
        if (!parsed) continue;
        const auto existing = curated_by_glyph_.find(parsed->glyph);
        if (existing != curated_by_glyph_.end()) {
            if (is_override) {
                const std::size_t idx = existing->second;
                curated_by_channel_.erase(curated_[idx].channel_id);
                curated_[idx] = std::move(*parsed);
                curated_by_channel_[curated_[idx].channel_id] = idx;
                ++loaded;
            }
            continue;
        }
        const std::size_t idx = curated_.size();
        curated_by_glyph_[parsed->glyph] = idx;
        curated_by_channel_[parsed->channel_id] = idx;
        curated_.push_back(std::move(*parsed));
        ++loaded;
    }
    return loaded;
}

std::size_t ChaliceCatalog::LoadFromFile(const std::filesystem::path& path) {
    return LoadJsonInternal(path, false);
}

std::size_t ChaliceCatalog::LoadUserOverrides(const std::filesystem::path& path) {
    return LoadJsonInternal(path, true);
}

std::size_t ChaliceCatalog::CuratedCount() const {
    std::lock_guard lk(mu_);
    return curated_.size();
}

std::vector<ChaliceEntry> ChaliceCatalog::ListCurated() const {
    std::lock_guard lk(mu_);
    return curated_;
}

void ChaliceCatalog::CacheDynamicLocked(const ChaliceEntry& entry) {
    if (dynamic_by_channel_.find(entry.channel_id) == dynamic_by_channel_.end()) {
        if (dynamic_lru_.size() >= kMaxDynamicChannels) {
            const std::uint64_t oldest_id = dynamic_lru_.front();
            dynamic_lru_.erase(dynamic_lru_.begin());
            if (const auto it = dynamic_by_channel_.find(oldest_id); it != dynamic_by_channel_.end()) {
                dynamic_by_glyph_.erase(it->second.glyph);
                dynamic_by_channel_.erase(it);
            }
        }
        dynamic_lru_.push_back(entry.channel_id);
    }
    dynamic_by_glyph_[entry.glyph] = entry;
    dynamic_by_channel_[entry.channel_id] = entry;
}

std::optional<ChaliceEntry> ChaliceCatalog::LookupOrGenerate(std::string_view raw_glyph) {
    const auto norm = NormalizeAndValidateGlyph(raw_glyph);
    if (!norm) {
        return std::nullopt;
    }
    std::lock_guard lk(mu_);

    // 1. Curated + user custom overrides.
    if (const auto it = curated_by_glyph_.find(*norm); it != curated_by_glyph_.end()) {
        return curated_[it->second];
    }
    // 2. Session-uploaded or previously generated Isaac seed.
    if (const auto it = dynamic_by_glyph_.find(*norm); it != dynamic_by_glyph_.end()) {
        return it->second;
    }
    // 3. Deterministic Isaac-seed fallback.
    ChaliceEntry generated = GenerateIsaacSeedEntry(*norm);
    CacheDynamicLocked(generated);
    return generated;
}

std::vector<ChaliceEntry> ChaliceCatalog::Search(const ChaliceSearchFilter& filter) const {
    std::lock_guard lk(mu_);
    std::vector<ChaliceEntry> out;

    // When Bloodborne conducts a new local root ritual, it queries /channel/search with GetCount=1
    // and FixedOrGeneral != 2 to check whether a matching dungeon already exists on the server.
    // Returning empty here preserves normal local root dungeon creation.
    if (filter.get_count == 1 && filter.fixed_or_general != 2) {
        return out;
    }

    const std::size_t limit = static_cast<std::size_t>(std::clamp(filter.get_count, 1, 32));
    for (const auto& entry : curated_) {
        if (filter.holy_grail_type_id >= 0 &&
            entry.holy_grail_type_id != static_cast<std::uint32_t>(filter.holy_grail_type_id)) {
            continue;
        }
        if (filter.ritual_level >= 1 &&
            entry.depth != static_cast<std::uint32_t>(filter.ritual_level)) {
            continue;
        }
        if (filter.fixed_or_general > 0 &&
            entry.fixed_or_general != static_cast<std::uint32_t>(filter.fixed_or_general)) {
            continue;
        }
        if (filter.filter_sub_feature &&
            (entry.sub_feature_flag & filter.sub_feature_flag) != filter.sub_feature_flag) {
            continue;
        }
        out.push_back(entry);
        if (out.size() >= limit) {
            break;
        }
    }
    return out;
}

std::optional<ChaliceEntry> ChaliceCatalog::RandomJoin(const std::vector<RandomJoinTarget>& targets) {
    std::lock_guard lk(mu_);
    ++random_join_seq_;

    // Gather catalog candidates matching any unlocked (HolyGrailTypeId, RitualLevel) target.
    std::vector<const ChaliceEntry*> candidates;
    for (const auto& entry : curated_) {
        // Avoid tossing Makeshift Altar players into cut/debug arenas or non-standard Depth > 5.
        if (entry.category == "cut_content" || entry.depth > 5) continue;
        if (targets.empty()) {
            candidates.push_back(&entry);
            continue;
        }
        for (const auto& t : targets) {
            const bool gtype_ok = (t.holy_grail_type_id < 0) ||
                                  (entry.holy_grail_type_id == static_cast<std::uint32_t>(t.holy_grail_type_id));
            const bool depth_ok = (t.ritual_level < 1) ||
                                  (entry.depth == static_cast<std::uint32_t>(t.ritual_level));
            if (gtype_ok && depth_ok) {
                candidates.push_back(&entry);
                break;
            }
        }
    }

    if (!candidates.empty()) {
        std::uint64_t s = random_join_seq_ * 0x9E3779B97F4A7C15ULL;
        const std::size_t pick = static_cast<std::size_t>(SplitMix64(s) % candidates.size());
        return *candidates[pick];
    }

    // No curated match for the exact unlocked filter: generate a deterministic valid root dungeon
    // directly inside one of the player's requested (HolyGrailTypeId, RitualLevel) targets!
    int gtype = 0;
    int depth = 1;
    if (!targets.empty()) {
        const auto& t = targets[random_join_seq_ % targets.size()];
        gtype = t.holy_grail_type_id >= 0 ? t.holy_grail_type_id : 0;
        depth = t.ritual_level >= 1 ? std::clamp(t.ritual_level, 1, 5) : 1;
    }

    char seed[9];
    std::snprintf(seed, sizeof(seed), "altar%03u", static_cast<unsigned>(random_join_seq_ % 1000u));
    ChaliceEntry generated = GenerateIsaacSeedEntry(seed, gtype, depth);
    CacheDynamicLocked(generated);
    return generated;
}

std::optional<ChaliceEntry> ChaliceCatalog::FindByChannelId(std::uint64_t channel_id) const {
    if (channel_id == 0) return std::nullopt;
    std::lock_guard lk(mu_);
    if (const auto it = curated_by_channel_.find(channel_id); it != curated_by_channel_.end()) {
        return curated_[it->second];
    }
    if (const auto it = dynamic_by_channel_.find(channel_id); it != dynamic_by_channel_.end()) {
        return it->second;
    }
    return std::nullopt;
}

ChaliceEntry ChaliceCatalog::RegisterUpload(std::uint64_t user_id,
                                            std::uint32_t chara_id,
                                            const nlohmann::json& body) {
    std::lock_guard lk(mu_);

    // Reuse existing uploaded channel if re-uploading the same ChannelId.
    const std::uint64_t req_id =
        (body.is_object() && body.contains("ChannelId") && body["ChannelId"].is_number())
            ? body["ChannelId"].get<std::uint64_t>()
            : 0ULL;
    if (req_id != 0) {
        if (const auto it = dynamic_by_channel_.find(req_id); it != dynamic_by_channel_.end()) {
            ChaliceEntry updated = it->second;
            if (body.contains("ShareLevel")) {
                updated.share_level = static_cast<std::uint32_t>(SafeInt(body, "ShareLevel", 1));
            }
            if (const std::string form_b64 = SafeStr(body, "FormData"); !form_b64.empty()) {
                updated.form_data_b64 = form_b64;
            }
            CacheDynamicLocked(updated);
            return updated;
        }
    }

    const std::string form_b64 = SafeStr(body, "FormData");
    const std::string seed_key = !form_b64.empty() ? form_b64 : ("upload:" + std::to_string(random_join_seq_ + 1));
    std::uint64_t h = Fnv1a64("bb:upload:" + seed_key);

    // Build deterministic 8-char glyph from Bloodborne's official alphabet.
    static constexpr char kGlyphChars[] = "abcdefghijkmnpqrstuvwxyz23456789";
    std::string glyph(8, 'a');
    for (int attempt = 0; attempt < 32; ++attempt) {
        std::uint64_t s = h + static_cast<std::uint64_t>(attempt) * 0x9E3779B97F4A7C15ULL;
        for (std::size_t i = 0; i < 8; ++i) {
            glyph[i] = kGlyphChars[SplitMix64(s) % (sizeof(kGlyphChars) - 1)];
        }
        if (curated_by_glyph_.find(glyph) == curated_by_glyph_.end() &&
            dynamic_by_glyph_.find(glyph) == dynamic_by_glyph_.end()) {
            break;
        }
    }

    ChaliceEntry e;
    e.glyph = glyph;
    e.category = "uploaded";
    e.name_en = "Local Shared Chalice (" + glyph + ")";
    e.name_ru = "Локальная чаша (" + glyph + ")";
    e.holy_grail_type_id = static_cast<std::uint32_t>(std::clamp(SafeInt(body, "HolyGrailTypeId", 0), 0, 3));
    e.chalice_type = GrailTypeName(e.holy_grail_type_id);
    e.depth = static_cast<std::uint32_t>(std::clamp(SafeInt(body, "RitualLevel", 1), 1, 8));
    e.fixed_or_general = static_cast<std::uint32_t>(SafeInt(body, "FixedOrGeneral", 1) == 2 ? 2 : 1);
    e.sub_feature_flag = body.contains("SubFeatureFlag") ? ParseU32Json(body["SubFeatureFlag"], 0) : 0;
    e.channel_id = DeterministicChannelId("bb:chalice:upload:" + glyph);
    e.create_user_id = user_id ? user_id : 1001;
    e.create_chara_id = chara_id ? chara_id : 1;
    e.share_level = static_cast<std::uint32_t>(std::max(1, SafeInt(body, "ShareLevel", 1)));
    e.status = 1;
    e.form_data_b64 = form_b64;

    CacheDynamicLocked(e);
    return e;
}

std::optional<ChaliceEntry> ChaliceCatalog::UpdateShareLevel(std::uint64_t channel_id,
                                                             std::uint32_t share_level) {
    std::lock_guard lk(mu_);
    if (const auto it = dynamic_by_channel_.find(channel_id); it != dynamic_by_channel_.end()) {
        ChaliceEntry updated = it->second;
        updated.share_level = share_level;
        CacheDynamicLocked(updated);
        return updated;
    }
    if (const auto it = curated_by_channel_.find(channel_id); it != curated_by_channel_.end()) {
        return curated_[it->second];
    }
    return std::nullopt;
}

} // namespace BbLocalChalice

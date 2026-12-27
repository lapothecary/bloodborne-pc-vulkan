// SPDX-License-Identifier: GPL-2.0-or-later
// Self-contained C++20 reader for data/chalice_glyphs.json (+ optional <user>/custom_glyphs.json)
// used by the in-game Insert overlay Chalice Glyphs browser. Zero third-party dependencies so
// libbbgpu.so builds identically whether BB_NET is ON or OFF.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace BbChaliceOverlay {

struct GlyphItem {
    std::string glyph;
    std::string display_code; // Split into 4+4 halves ("cumm mfpk") for couch/gamepad legibility
    std::string category;     // original, echoes, weapons, gems, runes, materials, cut_content
    std::string chalice_type; // pthumeru, hintertomb, loran, isz
    std::string name_en;
    std::string name_ru;
    std::string desc_en;
    std::string desc_ru;
    std::string search_blob_lower; // Pre-lowercased UTF-8 (Latin + Cyrillic) search index
    int depth = 1;
    bool featured = false;
    bool fetid = false;
    bool rotted = false;
    bool cursed = false;
    bool sinister = false;
    bool terrible_curse = false;
};

namespace detail {

// Lowercases ASCII [A-Z] and UTF-8 Cyrillic [А-Я, Ё] for fast bilingual search.
inline std::string ToLowerUtf8(std::string_view src) {
    std::string out;
    out.reserve(src.size());
    for (std::size_t i = 0; i < src.size();) {
        const unsigned char b0 = static_cast<unsigned char>(src[i]);
        if (b0 < 0x80) {
            out.push_back((b0 >= 'A' && b0 <= 'Z') ? static_cast<char>(b0 - 'A' + 'a')
                                                   : static_cast<char>(b0));
            ++i;
            continue;
        }
        // Cyrillic uppercase UTF-8:
        //   U+0401 (Ё) = D0 81 -> U+0451 (ё) = D1 91
        //   U+0410..U+041F (А..П) = D0 90..9F -> U+0430..U+043F = D0 B0..BF
        //   U+0420..U+042F (Р..Я) = D0 A0..AF -> U+0440..U+044F = D1 80..8F
        if (b0 == 0xD0 && i + 1 < src.size()) {
            const unsigned char b1 = static_cast<unsigned char>(src[i + 1]);
            if (b1 == 0x81) {
                out.push_back(static_cast<char>(0xD1));
                out.push_back(static_cast<char>(0x91));
                i += 2;
                continue;
            }
            if (b1 >= 0x90 && b1 <= 0x9F) {
                out.push_back(static_cast<char>(0xD0));
                out.push_back(static_cast<char>(b1 + 0x20));
                i += 2;
                continue;
            }
            if (b1 >= 0xA0 && b1 <= 0xAF) {
                out.push_back(static_cast<char>(0xD1));
                out.push_back(static_cast<char>(b1 - 0x20));
                i += 2;
                continue;
            }
        }
        out.push_back(static_cast<char>(b0));
        ++i;
    }
    return out;
}

inline std::string FormatSplitCode(std::string_view g) {
    if (g.size() == 8) {
        return std::string(g.substr(0, 4)) + " " + std::string(g.substr(4, 4));
    }
    return std::string(g);
}

// Tiny recursive-descent JSON reader (RFC 8259 subset sufficient for chalice_glyphs.json).
struct JsonVal {
    enum Type { Null, Bool, Number, String, Array, Object } type = Null;
    bool b = false;
    double num = 0.0;
    std::string str;
    std::vector<JsonVal> arr;
    std::vector<std::string> obj_keys;
    std::vector<JsonVal> obj_vals;

    const JsonVal* Find(std::string_view key) const {
        if (type != Object) return nullptr;
        for (size_t i = 0; i < obj_keys.size(); ++i) {
            if (obj_keys[i] == key) return &obj_vals[i];
        }
        return nullptr;
    }
    std::string Str(std::string_view key, const std::string& def = {}) const {
        const auto* v = Find(key);
        return (v && v->type == String) ? v->str : def;
    }
    bool BoolVal(std::string_view key, bool def = false) const {
        const auto* v = Find(key);
        return (v && v->type == Bool) ? v->b : def;
    }
    int IntVal(std::string_view key, int def = 0) const {
        const auto* v = Find(key);
        return (v && v->type == Number) ? static_cast<int>(v->num) : def;
    }
};

class JsonParser {
public:
    explicit JsonParser(std::string_view s) : s_(s) {}

    bool Parse(JsonVal& out) {
        SkipWs();
        if (!ParseValue(out, 0)) return false;
        return true;
    }

private:
    void SkipWs() {
        while (pos_ < s_.size() &&
               (s_[pos_] == ' ' || s_[pos_] == '\t' || s_[pos_] == '\r' || s_[pos_] == '\n')) {
            ++pos_;
        }
    }

    static void AppendUtf8(std::string& dst, std::uint32_t cp) {
        if (cp < 0x80) {
            dst.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            dst.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            dst.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            dst.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            dst.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            dst.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            dst.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            dst.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            dst.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            dst.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    bool ParseHex4(std::uint32_t& out) {
        if (pos_ + 4 > s_.size()) return false;
        out = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = s_[pos_++];
            out <<= 4;
            if (c >= '0' && c <= '9') out |= static_cast<std::uint32_t>(c - '0');
            else if (c >= 'a' && c <= 'f') out |= static_cast<std::uint32_t>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') out |= static_cast<std::uint32_t>(c - 'A' + 10);
            else return false;
        }
        return true;
    }

    bool ParseString(std::string& out) {
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            const char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                const char e = s_[pos_++];
                switch (e) {
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case '/': out.push_back('/'); break;
                case 'b': out.push_back('\b'); break;
                case 'f': out.push_back('\f'); break;
                case 'n': out.push_back('\n'); break;
                case 'r': out.push_back('\r'); break;
                case 't': out.push_back('\t'); break;
                case 'u': {
                    std::uint32_t cp = 0;
                    if (!ParseHex4(cp)) return false;
                    AppendUtf8(out, cp);
                    break;
                }
                default: return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool ParseValue(JsonVal& out, int depth) {
        if (depth > 32) return false;
        SkipWs();
        if (pos_ >= s_.size()) return false;
        const char c = s_[pos_];
        if (c == '"') {
            out.type = JsonVal::String;
            return ParseString(out.str);
        }
        if (c == '{') {
            out.type = JsonVal::Object;
            ++pos_;
            SkipWs();
            if (pos_ < s_.size() && s_[pos_] == '}') {
                ++pos_;
                return true;
            }
            for (;;) {
                SkipWs();
                std::string key;
                if (!ParseString(key)) return false;
                SkipWs();
                if (pos_ >= s_.size() || s_[pos_] != ':') return false;
                ++pos_;
                JsonVal val;
                if (!ParseValue(val, depth + 1)) return false;
                out.obj_keys.emplace_back(std::move(key));
                out.obj_vals.emplace_back(std::move(val));
                SkipWs();
                if (pos_ < s_.size() && s_[pos_] == ',') {
                    ++pos_;
                    continue;
                }
                if (pos_ < s_.size() && s_[pos_] == '}') {
                    ++pos_;
                    return true;
                }
                return false;
            }
        }
        if (c == '[') {
            out.type = JsonVal::Array;
            ++pos_;
            SkipWs();
            if (pos_ < s_.size() && s_[pos_] == ']') {
                ++pos_;
                return true;
            }
            for (;;) {
                JsonVal el;
                if (!ParseValue(el, depth + 1)) return false;
                out.arr.push_back(std::move(el));
                SkipWs();
                if (pos_ < s_.size() && s_[pos_] == ',') {
                    ++pos_;
                    continue;
                }
                if (pos_ < s_.size() && s_[pos_] == ']') {
                    ++pos_;
                    return true;
                }
                return false;
            }
        }
        if (s_.substr(pos_, 4) == "true") {
            out.type = JsonVal::Bool;
            out.b = true;
            pos_ += 4;
            return true;
        }
        if (s_.substr(pos_, 5) == "false") {
            out.type = JsonVal::Bool;
            out.b = false;
            pos_ += 5;
            return true;
        }
        if (s_.substr(pos_, 4) == "null") {
            out.type = JsonVal::Null;
            pos_ += 4;
            return true;
        }
        if (c == '-' || (c >= '0' && c <= '9')) {
            const char* start = s_.data() + pos_;
            char* end = nullptr;
            out.num = std::strtod(start, &end);
            if (!end || end == start) return false;
            out.type = JsonVal::Number;
            pos_ = static_cast<std::size_t>(end - s_.data());
            return true;
        }
        return false;
    }

    std::string_view s_;
    std::size_t pos_ = 0;
};

inline std::filesystem::path ResolveCatalogFile() {
    std::error_code ec;
    auto try_file = [&](const std::filesystem::path& p) {
        return !p.empty() && std::filesystem::is_regular_file(p, ec);
    };
    if (const char* env = std::getenv("BB_CHALICE_DB"); env && env[0]) {
        std::filesystem::path p(env);
        if (try_file(p)) return p;
    }
    if (const char* data_dir = std::getenv("BB_DATA_DIR"); data_dir && data_dir[0]) {
        for (const auto& p : {
                 std::filesystem::path(data_dir) / "data" / "chalice_glyphs.json",
                 std::filesystem::path(data_dir) / "chalice_glyphs.json",
             }) {
            if (try_file(p)) return p;
        }
    }
    for (const auto& p : {
             std::filesystem::path("data") / "chalice_glyphs.json",
             std::filesystem::path("..") / "data" / "chalice_glyphs.json",
         }) {
        if (try_file(p)) return p;
    }
    std::filesystem::path exe_dir;
#ifdef _WIN32
    wchar_t buf[4096]{};
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    if (n > 0 && n < std::size(buf)) exe_dir = std::filesystem::path(buf).parent_path();
#else
    char buf[4096]{};
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) exe_dir = std::filesystem::path(buf).parent_path();
#endif
    for (int depth = 0; depth < 4 && !exe_dir.empty(); ++depth) {
        const auto cand = exe_dir / "data" / "chalice_glyphs.json";
        if (try_file(cand)) return cand;
        exe_dir = exe_dir.parent_path();
    }
    return {};
}

inline void AppendFromFile(const std::filesystem::path& path,
                           std::vector<GlyphItem>& out,
                           std::unordered_map<std::string, std::size_t>& index_by_glyph,
                           bool allow_override) {
    if (path.empty()) return;
    std::ifstream f(path, std::ios::binary);
    if (!f.is_open()) return;
    std::ostringstream ss;
    ss << f.rdbuf();
    const std::string text = ss.str();

    JsonVal root;
    JsonParser parser(text);
    if (!parser.Parse(root)) return;

    const JsonVal* arr = nullptr;
    if (root.type == JsonVal::Object) {
        arr = root.Find("glyphs");
    } else if (root.type == JsonVal::Array) {
        arr = &root;
    }
    if (!arr || arr->type != JsonVal::Array) return;

    for (const auto& el : arr->arr) {
        if (el.type != JsonVal::Object) continue;
        std::string g = el.Str("glyph");
        if (g.empty() || g.size() > 8) continue;
        std::transform(g.begin(), g.end(), g.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });

        GlyphItem item;
        item.glyph = g;
        item.display_code = FormatSplitCode(g);
        item.category = el.Str("category", "gems");
        item.chalice_type = el.Str("chalice_type", "pthumeru");
        item.depth = std::clamp(el.IntVal("depth", 1), 1, 8);
        item.featured = el.BoolVal("featured", false);

        if (const auto* n = el.Find("name"); n && n->type == JsonVal::Object) {
            item.name_en = n->Str("en", g);
            item.name_ru = n->Str("ru", item.name_en);
        } else {
            item.name_en = el.Str("name", g);
            item.name_ru = item.name_en;
        }
        if (const auto* d = el.Find("description"); d && d->type == JsonVal::Object) {
            item.desc_en = d->Str("en", "");
            item.desc_ru = d->Str("ru", item.desc_en);
        } else {
            item.desc_en = el.Str("description", "");
            item.desc_ru = item.desc_en;
        }
        if (const auto* r = el.Find("rites"); r && r->type == JsonVal::Object) {
            item.fetid = r->BoolVal("fetid", false);
            item.rotted = r->BoolVal("rotted", false);
            item.cursed = r->BoolVal("cursed", false);
            item.sinister = r->BoolVal("sinister", false);
            item.terrible_curse = r->BoolVal("terrible_curse", false);
        }

        item.search_blob_lower = ToLowerUtf8(
            item.glyph + " " + item.display_code + " " + item.chalice_type + " " +
            item.name_en + " " + item.name_ru + " " + item.desc_en + " " + item.desc_ru);

        const auto it = index_by_glyph.find(item.glyph);
        if (it != index_by_glyph.end()) {
            if (allow_override) {
                out[it->second] = std::move(item);
            }
            continue;
        }
        index_by_glyph[item.glyph] = out.size();
        out.push_back(std::move(item));
    }
}

} // namespace detail

struct CatalogView {
    bool loaded = false;
    std::string source_path;
    std::vector<GlyphItem> items;
};

inline const CatalogView& GetCatalog() {
    static const CatalogView view = [] {
        CatalogView v;
        std::unordered_map<std::string, std::size_t> by_glyph;
        const auto main_path = detail::ResolveCatalogFile();
        if (!main_path.empty()) {
            v.source_path = main_path.string();
            detail::AppendFromFile(main_path, v.items, by_glyph, false);
        }
        std::filesystem::path user_path;
        if (const char* u = std::getenv("BB_GPU_USER_DIR"); u && u[0]) {
            user_path = std::filesystem::path(u) / "custom_glyphs.json";
        } else {
            user_path = std::filesystem::path("user") / "custom_glyphs.json";
        }
        std::error_code ec;
        if (std::filesystem::is_regular_file(user_path, ec)) {
            detail::AppendFromFile(user_path, v.items, by_glyph, true);
        }
        v.loaded = !v.items.empty();
        return v;
    }();
    return view;
}

inline bool LocalChaliceServerActive() {
    static const bool active = [] {
        const char* online = std::getenv("BB_ONLINE");
        const char* backend = std::getenv("BB_NET_BACKEND");
        return online && online[0] == '1' && online[1] == '\0' &&
               backend && std::string_view(backend) == "local_chalice";
    }();
    return active;
}

inline bool MatchesQuery(const GlyphItem& item, std::string_view query_utf8) {
    if (query_utf8.empty()) return true;
    const std::string q = detail::ToLowerUtf8(query_utf8);
    // Split query by spaces so multi-word queries like "27.2 triangle" or "кровавый камень" match.
    std::size_t p = 0;
    while (p < q.size()) {
        while (p < q.size() && q[p] == ' ') ++p;
        if (p >= q.size()) break;
        std::size_t end = p;
        while (end < q.size() && q[end] != ' ') ++end;
        const std::string_view tok(q.data() + p, end - p);
        if (item.search_blob_lower.find(tok) == std::string::npos) {
            return false;
        }
        p = end;
    }
    return true;
}

} // namespace BbChaliceOverlay

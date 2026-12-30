// SPDX-License-Identifier: GPL-2.0-or-later
#include "bbport_menu_i18n.h"
#include "bbport_settings.h"

#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string_view>
#include <unordered_map>

namespace BbMenuI18n {
namespace {

constexpr int kTableLangCount = 19;

struct I18nEntry {
    const char* en;
    std::array<const char*, kTableLangCount> tr;
};

#include "bbport_menu_i18n_table.inc"

/// Maps GAME_LANGUAGES index (0..20) to column index (0..18) in I18nEntry::tr, or -1 for English.
constexpr int LangIdxToCol(int lang_idx) noexcept {
    switch (lang_idx) {
    case kLangJaJp: return 0;
    case kLangEnGb: return -1;
    case kLangFrFr: return 1;
    case kLangItIt: return 2;
    case kLangDeDe: return 3;
    case kLangEsEs: return 4;
    case kLangEsAr: return 5;
    case kLangPtBr: return 6;
    case kLangEnUs: return -1;
    case kLangNlNl: return 7;
    case kLangPlPl: return 8;
    case kLangRuRu: return 9;
    case kLangDaDk: return 10;
    case kLangNoNo: return 11;
    case kLangFiFi: return 12;
    case kLangSvSe: return 13;
    case kLangTrTr: return 14;
    case kLangPtPt: return 15;
    case kLangZhTw: return 16;
    case kLangKoKr: return 17;
    case kLangZhCn: return 18;
    default:        return -1;
    }
}

std::atomic<int> g_loaded_game_lang{-1};
std::atomic<std::uint32_t> g_loaded_lang_gen{0};

const std::unordered_map<std::string_view, const I18nEntry*>& LookupMap() {
    static const std::unordered_map<std::string_view, const I18nEntry*> kMap = [] {
        std::unordered_map<std::string_view, const I18nEntry*> m;
        m.reserve(std::size(kMenuI18nTable) * 2);
        for (const auto& entry : kMenuI18nTable) {
            m.emplace(std::string_view(entry.en), &entry);
        }
        return m;
    }();
    return kMap;
}

std::string ReplacePlaceholder(std::string text, const char* token, const std::string& value) {
    const std::size_t tok_len = std::strlen(token);
    std::size_t pos = 0;
    while ((pos = text.find(token, pos)) != std::string::npos) {
        text.replace(pos, tok_len, value);
        pos += value.size();
    }
    return text;
}

} // namespace

void SetLoadedGameLang(int lang_idx) noexcept {
    if (lang_idx < 0 || lang_idx >= kLangCount) {
        return;
    }
    const int prev = g_loaded_game_lang.exchange(lang_idx, std::memory_order_acq_rel);
    if (prev != lang_idx) {
        g_loaded_lang_gen.fetch_add(1, std::memory_order_acq_rel);
    }
}

void ResetLoadedGameLang() noexcept {
    g_loaded_game_lang.store(-1, std::memory_order_release);
    g_loaded_lang_gen.fetch_add(1, std::memory_order_acq_rel);
}

int ActiveGameLang() noexcept {
    const int loaded = g_loaded_game_lang.load(std::memory_order_acquire);
    if (loaded >= 0 && loaded < kLangCount) {
        return loaded;
    }
    // Pre-boot fallback (before Bloodborne's first GetMenuMsgbndPath call):
    const int cfg = BbSettings::Get().game_text_language.load(std::memory_order_relaxed);
    if (cfg >= 0 && cfg < kLangCount) {
        return cfg;
    }
    const int lcfg = BbSettings::Get().launcher_game_lang.load(std::memory_order_relaxed);
    if (lcfg >= 0 && lcfg < kLangCount) {
        return lcfg;
    }
    if (const char* env = std::getenv("BB_LANGUAGE")) {
        if (*env) {
            return BbSettings::OrbisToGameLanguage(std::atoi(env));
        }
    }
    if (const char* menu_lang = std::getenv("BB_MENU_LANGUAGE")) {
        if ((menu_lang[0] == 'r' || menu_lang[0] == 'R') &&
            (menu_lang[1] == 'u' || menu_lang[1] == 'U')) {
            return kLangRuRu;
        }
    }
    return kLangEnUs;
}

std::uint32_t LoadedLangGeneration() noexcept {
    return g_loaded_lang_gen.load(std::memory_order_acquire);
}

const char* Translate(const char* en, const char* ru, int lang_idx) noexcept {
    if (!en || !*en) {
        return "";
    }
    const int lang = (lang_idx >= 0 && lang_idx < kLangCount) ? lang_idx : ActiveGameLang();
    const int col = LangIdxToCol(lang);
    if (col < 0) {
        return en;
    }
    if (lang == kLangRuRu && ru && *ru) {
        return ru;
    }
    const auto& map = LookupMap();
    if (const auto it = map.find(std::string_view(en)); it != map.end()) {
        const char* tr = it->second->tr[std::size_t(col)];
        if (tr && *tr) {
            return tr;
        }
    }
    if (lang == kLangRuRu && ru && *ru) {
        return ru;
    }
    return en;
}

std::string TranslateFmt1(const char* en_fmt, const char* ru_fmt, const std::string& arg0,
                          int lang_idx) {
    const char* tmpl = Translate(en_fmt, ru_fmt, lang_idx);
    return ReplacePlaceholder(tmpl ? tmpl : "", "{0}", arg0);
}

std::string TranslateFmt2(const char* en_fmt, const char* ru_fmt, const std::string& arg0,
                          const std::string& arg1, int lang_idx) {
    const char* tmpl = Translate(en_fmt, ru_fmt, lang_idx);
    std::string s = ReplacePlaceholder(tmpl ? tmpl : "", "{0}", arg0);
    return ReplacePlaceholder(std::move(s), "{1}", arg1);
}

std::u16string Utf8ToUtf16(const char* utf8) {
    std::u16string out;
    if (!utf8) {
        return out;
    }
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(utf8); *p;) {
        std::uint32_t c = *p++;
        if (c >= 0xf0 && p[0] && p[1] && p[2]) {
            c = ((c & 0x07u) << 18) | ((p[0] & 0x3fu) << 12) | ((p[1] & 0x3fu) << 6) |
                (p[2] & 0x3fu);
            p += 3;
        } else if (c >= 0xe0 && p[0] && p[1]) {
            c = ((c & 0x0fu) << 12) | ((p[0] & 0x3fu) << 6) | (p[1] & 0x3fu);
            p += 2;
        } else if (c >= 0xc0 && p[0]) {
            c = ((c & 0x1fu) << 6) | (p[0] & 0x3fu);
            p += 1;
        }
        if (c >= 0x10000u) {
            c -= 0x10000u;
            out.push_back(char16_t(0xd800u + (c >> 10)));
            out.push_back(char16_t(0xdc00u + (c & 0x3ffu)));
        } else {
            out.push_back(char16_t(c));
        }
    }
    return out;
}

const char16_t* TranslateUtf16(const char* en, const char* ru, int lang_idx) {
    const int lang = (lang_idx >= 0 && lang_idx < kLangCount) ? lang_idx : ActiveGameLang();
    const char* utf8 = Translate(en, ru, lang);
    static std::mutex cache_mu;
    static std::map<std::pair<int, std::string>, std::u16string> cache;
    std::scoped_lock lock{cache_mu};
    auto key = std::make_pair(lang, std::string(utf8 ? utf8 : ""));
    auto [it, inserted] = cache.try_emplace(std::move(key));
    if (inserted) {
        it->second = Utf8ToUtf16(utf8);
    }
    return it->second.c_str();
}

std::size_t DictionarySize() noexcept {
    return std::size(kMenuI18nTable);
}

} // namespace BbMenuI18n

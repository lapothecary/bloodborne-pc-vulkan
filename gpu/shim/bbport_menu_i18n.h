// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <string>

namespace BbMenuI18n {

/// Exact Bloodborne GAME_LANGUAGES indices (0..20), matching eboot.bin & scripts/patches.py.
inline constexpr int kLangCount = 21;
inline constexpr int kLangJaJp  = 0;
inline constexpr int kLangEnGb  = 1;
inline constexpr int kLangFrFr  = 2;
inline constexpr int kLangItIt  = 3;
inline constexpr int kLangDeDe  = 4;
inline constexpr int kLangEsEs  = 5;
inline constexpr int kLangEsAr  = 6;
inline constexpr int kLangPtBr  = 7;
inline constexpr int kLangEnUs  = 8;
inline constexpr int kLangNlNl  = 9;
inline constexpr int kLangPlPl  = 10;
inline constexpr int kLangRuRu  = 11;
inline constexpr int kLangDaDk  = 12;
inline constexpr int kLangNoNo  = 13;
inline constexpr int kLangFiFi  = 14;
inline constexpr int kLangSvSe  = 15;
inline constexpr int kLangTrTr  = 16;
inline constexpr int kLangPtPt  = 17;
inline constexpr int kLangZhTw  = 18;
inline constexpr int kLangKoKr  = 19;
inline constexpr int kLangZhCn  = 20;

/// Updates the active loaded FMG/font language (called by GetMenuMsgbndPathHook at 0x1fb75d0
/// whenever Bloodborne loads or hot-reloads `msg/<lang>/menu.msgbnd`).
void SetLoadedGameLang(int lang_idx) noexcept;

/// Resets the loaded language state to unknown (-1). Intended for unit tests.
void ResetLoadedGameLang() noexcept;

/// Returns the live loaded Bloodborne text language (0..20).
/// Once Bloodborne has loaded `menu.msgbnd`, this ALWAYS reflects the exact language currently
/// loaded in Bloodborne's MsgRepository & Scaleform `font.gfx` — never drifting when `bbport.ini`
/// changes mid-run or before a Title Screen reload completes.
int ActiveGameLang() noexcept;

/// Monotonic counter incremented every time Bloodborne reloads `menu.msgbnd` in a new language.
std::uint32_t LoadedLangGeneration() noexcept;

/// Translates an English key (with optional Russian fallback string) into `lang_idx` (0..20).
/// If `lang_idx < 0`, uses `ActiveGameLang()`. Returns a non-null UTF-8 string (never empty
/// unless `en` itself is empty). All 21 language entries are verified glyph-by-glyph against
/// Bloodborne's official `menu/<lang>/font.gfx` tables.
const char* Translate(const char* en, const char* ru = nullptr, int lang_idx = -1) noexcept;

/// Translates a `{0}` / `{1}` parametric template into `lang_idx` (0..20) and substitutes args.
std::string TranslateFmt1(const char* en_fmt, const char* ru_fmt, const std::string& arg0,
                          int lang_idx = -1);
std::string TranslateFmt2(const char* en_fmt, const char* ru_fmt, const std::string& arg0,
                          const std::string& arg1, int lang_idx = -1);

/// UTF-8 -> UTF-16LE conversion helper (handles full Unicode BMP + surrogate pairs).
std::u16string Utf8ToUtf16(const char* utf8);

/// Returns a thread-safe cached UTF-16 pointer for a translated key in `lang_idx` (0..20).
/// Ideal for hook callbacks (e.g., Lamp Bonfire prompts, Controls key guides) that return
/// `const char16_t*` directly to Bloodborne's Scaleform runtime.
const char16_t* TranslateUtf16(const char* en, const char* ru = nullptr, int lang_idx = -1);

/// Returns the number of entries in the compiled 21-language dictionary (for tests).
std::size_t DictionarySize() noexcept;

} // namespace BbMenuI18n

// SPDX-License-Identifier: GPL-2.0-or-later
// Unit tests for 21-language dynamic in-game menu i18n, formatting, and language-code roundtrips.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include "dantelion_gx/include/gx_runtime_flags.h"
#include "gpu/common/thread.h"
#include "gpu/shim/bbport_menu_engine.h"
#include "gpu/shim/bbport_menu_i18n.h"
#include "gpu/shim/bbport_settings.h"

namespace Common {
void SetCurrentThreadName(const char*) {}
void SetCurrentThreadPriority(ThreadPriority) {}
} // namespace Common

extern "C" {
__attribute__((visibility("hidden"))) GxRuntimeFlags g_gx_runtime_flags = {
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, -1,          0,           6u,          1u,
    0u,          {0u},
};
__attribute__((visibility("hidden"))) void GX_SYSV_ABI gx_runtime_flags_init() noexcept {}
}

namespace BbFrameRate {
void SetLimit(int) {}
void SetBackgroundLimit(int) {}
} // namespace BbFrameRate
namespace BbSysInfo {
std::string RedactHomePath(std::string_view path) {
    return std::string{path};
}
} // namespace BbSysInfo

int main() {
    // 1. Dictionary integrity: 400+ entries, non-empty UTF-8 & UTF-16 across all 21 official languages.
    assert(BbMenuI18n::DictionarySize() >= 400);

    static constexpr const char* kProbeKeys[] = {
        "Display",
        "Graphics",
        "Effects",
        "Audio",
        "Ray Tracing",
        "Exit to Desktop",
        "Rest at lamp",
        "Rest at lamp?",
        "Back",
        "Mouse Left",
        "Left Shift",
        "Cross",
        "D-Pad Up",
        "Press Key...",
        "Press Button...",
        "Edit",
        "Alt Edit",
        "Clear",
        "Auto",
        "Off",
        "On",
        "Hybrid: Low",
        "Path Tracing",
        "Path Tracing: Low",
        "Path Tracing: Medium",
        "Path Tracing: High",
        "Auto: RT (Medium)",
        "Auto: PT (Low)",
        "Auto: PT (Medium)",
        "Auto: PT (High)",
    };

    for (const char* key : kProbeKeys) {
        for (int lang = 0; lang < BbMenuI18n::kLangCount; ++lang) {
            const char* tr = BbMenuI18n::Translate(key, nullptr, lang);
            assert(tr != nullptr && tr[0] != '\0');
            const char16_t* u16 = BbMenuI18n::TranslateUtf16(key, nullptr, lang);
            assert(u16 != nullptr && u16[0] != char16_t(0));
        }
    }

    // 2. Regional distinctions: PT-PT vs PT-BR, ZH-TW vs ZH-CN, EN vs RU vs JA vs KO.
    assert(std::string(BbMenuI18n::Translate("Display", nullptr, BbMenuI18n::kLangPtPt)) == "Ecrã");
    assert(std::string(BbMenuI18n::Translate("Display", nullptr, BbMenuI18n::kLangPtBr)) == "Tela");
    assert(std::string(BbMenuI18n::Translate("Mouse Left", nullptr, BbMenuI18n::kLangPtPt)) !=
           std::string(BbMenuI18n::Translate("Mouse Left", nullptr, BbMenuI18n::kLangPtBr)));
    assert(std::string(BbMenuI18n::Translate("Display", nullptr, BbMenuI18n::kLangZhTw)) !=
           std::string(BbMenuI18n::Translate("Display", nullptr, BbMenuI18n::kLangZhCn)));
    assert(std::string(BbMenuI18n::Translate("Exit to Desktop", nullptr, BbMenuI18n::kLangRuRu)) ==
           "Выйти на рабочий стол");
    assert(std::string(BbMenuI18n::Translate("Rest at lamp", nullptr, BbMenuI18n::kLangJaJp)) !=
           "Rest at lamp");

    // 3. Parametric template formatting across multiple languages.
    {
        const std::string fov_pt = BbMenuI18n::TranslateFmt2(
            "Vertical FOV: {0} deg ({1} deg horiz., default 45). Live; cutscenes & Monocular unaffected",
            nullptr, "60", "92", BbMenuI18n::kLangPtPt);
        assert(fov_pt.find("60") != std::string::npos);
        assert(fov_pt.find("92") != std::string::npos);
        assert(fov_pt.find("{0}") == std::string::npos);
        assert(fov_pt.find("{1}") == std::string::npos);

        const std::string coop_ja = BbMenuI18n::TranslateFmt1(
            "Can't reach the co-op server at {0}", nullptr, "127.0.0.1", BbMenuI18n::kLangJaJp);
        assert(coop_ja.find("127.0.0.1") != std::string::npos);
        assert(coop_ja.find("{0}") == std::string::npos);
    }

    // 4. Dynamic loaded-language tracking: once Bloodborne loads menu.msgbnd (SetLoadedGameLang),
    //    mutating BbSettings::game_text_language mid-run MUST NOT cause mixed-language UI drift
    //    until Bloodborne actually hot-reloads menu.msgbnd.
    BbMenuI18n::ResetLoadedGameLang();
    BbSettings::Get().game_text_language.store(-1);
    BbSettings::Get().launcher_game_lang.store(BbMenuI18n::kLangPtBr);
    assert(BbMenuI18n::ActiveGameLang() == BbMenuI18n::kLangPtBr);
    BbSettings::Get().game_text_language.store(BbMenuI18n::kLangRuRu);
    assert(BbMenuI18n::ActiveGameLang() == BbMenuI18n::kLangRuRu);
    BbSettings::Get().launcher_game_lang.store(-1);

    const std::uint32_t gen0 = BbMenuI18n::LoadedLangGeneration();
    BbMenuI18n::SetLoadedGameLang(BbMenuI18n::kLangEnUs);
    assert(BbMenuI18n::ActiveGameLang() == BbMenuI18n::kLangEnUs);
    assert(BbMenuI18n::LoadedLangGeneration() == gen0 + 1);
    assert(BbSettings::GameLanguage() == BbSettings::MenuLanguage::English);

    // Changing bbport.ini setting before Title-exit reload must NOT flip active menu texts!
    BbSettings::Get().game_text_language.store(BbMenuI18n::kLangPtPt);
    assert(BbMenuI18n::ActiveGameLang() == BbMenuI18n::kLangEnUs);
    assert(std::string(BbMenuI18n::Translate("Display")) == "Display");

    // Once Bloodborne reloads menu.msgbnd for ptpt, active language switches cleanly.
    BbMenuI18n::SetLoadedGameLang(BbMenuI18n::kLangPtPt);
    assert(BbMenuI18n::ActiveGameLang() == BbMenuI18n::kLangPtPt);
    assert(BbMenuI18n::LoadedLangGeneration() == gen0 + 2);
    assert(std::string(BbMenuI18n::Translate("Display")) == "Ecrã");

    // Switch to Russian -> BbSettings::GameLanguage() tracks hot-reload too.
    BbMenuI18n::SetLoadedGameLang(BbMenuI18n::kLangRuRu);
    assert(BbSettings::GameLanguage() == BbSettings::MenuLanguage::Russian);

    // 5. Key/Pad/FrameGen formatting across languages.
    assert(BbSettings::FormatKeyBindingForLang("Left Shift + Mouse Left, Mouse X1",
                                               BbMenuI18n::kLangRuRu) ==
           "Левый Shift + ЛКМ / Мышь 4");
    assert(BbSettings::FormatKeyBindingForLang("Space", BbMenuI18n::kLangPtPt) == "Espaço");
    assert(BbSettings::FormatKeyBindingForLang("", BbMenuI18n::kLangPtPt) == "Nenhum");
    assert(BbSettings::FormatPadBindingForLang("a, dpup", true, BbMenuI18n::kLangPtPt) ==
           "Cruz / Direcional cima");
    assert(BbSettings::FormatPadBindingForLang("a, dpup", true, BbMenuI18n::kLangRuRu) ==
           "Крест / Крест. вверх");
    assert(std::string(BbSettings::FrameGenLabelForLang(BbSettings::FrameGenOff, BbMenuI18n::kLangPtPt)) ==
           "Desligado");
    assert(std::string(BbSettings::FrameGenLabelForLang(BbSettings::FrameGenFsr3, BbMenuI18n::kLangPtPt)) ==
           "FSR 3.1 (2x)");

    // 6. Exact bijective roundtrip between Bloodborne game language indices (0..20) and Orbis IDs.
    bool seen_orbis[BbSettings::GameLanguageCount]{};
    for (int idx = 0; idx < BbSettings::GameLanguageCount; ++idx) {
        const int orbis = BbSettings::GameLanguageToOrbis(idx);
        assert(orbis >= 0 && orbis < BbSettings::GameLanguageCount);
        assert(!seen_orbis[orbis]);
        seen_orbis[orbis] = true;
        assert(BbSettings::OrbisToGameLanguage(orbis) == idx);
    }
    assert(BbSettings::GameLanguageToOrbis(BbMenuI18n::kLangRuRu) == 8);
    assert(BbSettings::GameLanguageToOrbis(BbMenuI18n::kLangPtPt) == 7);
    assert(BbSettings::GameLanguageToOrbis(BbMenuI18n::kLangPtBr) == 17);
    assert(BbSettings::GameLanguageToOrbis(BbMenuI18n::kLangEnUs) == 1);
    assert(BbSettings::GameLanguageToOrbis(BbMenuI18n::kLangJaJp) == 0);

    // 7. Sealed eboot.bin language table layout invariants.
    static_assert(sizeof(BbMenuEngine::RegionTextLangTable) == 0x20);
    static_assert(sizeof(BbMenuEngine::RegionVoiceLangTable) == 0x28);

    BbMenuI18n::ResetLoadedGameLang();
    std::printf("menu-i18n-test PASS (%zu keys x 21 languages)\n", BbMenuI18n::DictionarySize());
    return 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later
#include "common/assert.h"
#include "common/types.h"
#include "bbport_game_menu.h"
#include "bbport_lamp_bonfire.h"
#include "../bbcoop_api.h"
#include "bbport_fast_load.h"
#include "bbport_hitch_log.h"
#include "bbport_trade_menu.h"
#include "coop_ui/bbport_grimoire_lobby.h"

#include <new>
#include <sys/mman.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "bbport_button_prompts.h"
#include "bbport_camera_follow.h"
#include "bbport_frame_rate.h"
#include "bbport_guest_hooks.h"
#include "bbport_menu_engine.h"
#include "bbport_settings.h"
#include "bbport_system_info.h"
#include "bbport_ui_sfx.h"
#include "cloth_exp/cloth_exp_registry.h"
#include "vulkan/low_latency.h"
#include "games/bloodborne_menu_pointer.h"
#include <SDL3/SDL.h>
#include <fmt/format.h>

extern "C" void runtime_file_drain_sync(void);
extern "C" int runtime_savedata_sync_options(const void* options_128);
extern "C" int runtime_pad_prompt_device(void);

namespace BbGameMenu {
bool CommitDebouncedDisplaySettings(BbSettings::Values& s, bool force);

namespace {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

// The game's menu code (eboot 1.09 vaddrs; found from the System menu builder 0x1bb3ad0).
constexpr u64 MsgLookup = 0xf6f340;      ///< (repository, table, category, id) -> UTF-16 text
constexpr u64 AddPageItem = 0x1b4e2a0;   ///< (menu, name+help texts, page factory, out)
constexpr u64 MakeText = 0x1ae8cc0;      ///< (out 0x40 bytes, category, id): a text entry
constexpr u64 FactoryToFunction = 0x1b6ed90; ///< ({vtable, fn}, out std::function) -> its __f_
constexpr u64 CreatePage = 0x1bb4c70;    ///< (out, arg, content std::function): an options page
constexpr u64 OpenPage = 0x1b20900;      ///< (a, b, layout name, rows fn, 0, 0): the page's content
constexpr u64 ListPush = 0x1b1bbd0;      ///< (value list, {u32 value, text}): up to 32 values
constexpr u64 ListRow = 0x1b78ab0;   ///< (page, texts, int* value, value list, int* default): pop-up list
constexpr u64 PairPush = 0x1b2c200;  ///< (two-value list, {u8 value, text})
constexpr u64 PairRow = 0x1b2a100;   ///< (page, texts, u8* value, two-value list, u8* default): left/right
constexpr u64 SliderRow = 0x1b2ac00; ///< (page, texts, u8* value 0..10, u8* default)
/// (page, texts, int* value, value list, int* default): the value's text in the row, left/right
/// step through the list (the game's own multi-value rows, 0x1b20f74).
constexpr u64 SelectRow = 0x1b29370;
/// A SelectRow row (0xcf0 bytes, vtable 0x5339e90): `int* value` at +0x3c8, its values (0x48 bytes
/// each: u32 value, text) from +0x3d8 (8-aligned), their count at +0xce0, the list widget showing
/// them at +0x100.
constexpr std::size_t RowValue = 0x3c8, RowValues = 0x3d8, RowCount = 0xce0, RowList = 0x100;
/// (row, input, ..., xmm0 frame time): a SelectRow's input, each of the open page's rows every
/// frame (the game's menu thread).
constexpr u64 RowInput = 0x1b26b00;
/// (row + RowList): the row's list widget draws its values' texts (looked up again).
constexpr u64 ListDraw = 0x1ad06e0;
/// (page): updates the bottom StatusBar help text for the page's currently selected row.
constexpr u64 UpdatePageHelpBar = 0x1b1ab20;
/// (page): updates the bottom StatusBar button guide bar for the page's currently selected row.
constexpr u64 UpdatePageButtonGuide = 0x1ad6450;
/// (page, input, frame_time): processes Up/Down row navigation on an options page.
constexpr u64 OptionsPageNavigate = 0x1b1b520;
/// (page): called when the player confirms "Restore to default settings?" -> YES.
/// SelectRow::ResetToDefault (0x1b26f50) unconditionally triggers ListSelect (0x1acf6b0 -> returns 1)
/// and OnListSelect (0x1b27190), which immediately overwrites DefaultResetSentinel (-999) with 0.
/// Detouring this function handles Defaults cleanly for Display, Effects, and Controls pages.
constexpr u64 OptionsPageResetDefaults = 0x1b1a2d0;
/// (page, game_settings): Bloodborne's native System -> Controls page content builder.
constexpr u64 ControlsContent = 0x1b211a0;
/// (page, game_settings): Bloodborne's native System -> Environment (Screen/Sound) page content builder.
constexpr u64 EnvironmentContent = 0x1b21840;
/// Menu input button check helpers (const u8* input -> bool / step).
constexpr u64 IsConfirmPressed = 0x1adfec0;
constexpr u64 IsLeftPressed = 0x1ae0890;
constexpr u64 IsRightPressed = 0x1ae0970;
constexpr u64 GetHorizontalStep = 0x1adfdd0;
/// (row): the row shows its value's text (looked up again).
constexpr u64 RowShowValue = 0x1b2b7c0;
/// (out_mc 0x60 bytes, parent_mc 0x60 bytes, fmt, ...): looks up a Scaleform child MovieClip.
constexpr u64 GetSubMovieClip = 0x1adb220;
/// (mc + 0x8, int value): formats an integer into a Scaleform TextField MovieClip.
constexpr u64 SetMovieClipIntText = 0x1ad9e90;
/// Base MovieClipWrapper vtable (+0x10) used when destroying a temporary 0x60-byte MovieClipWrapper.
constexpr u64 MovieClipBaseVtable = 0x539a070;
/// (row + RowList, count): the list widget's number of values.
constexpr u64 ListSetCount = 0x1acf2c0;
/// (row + RowList, index): the list widget moves to a value; (row + RowList): shows where it is.
constexpr u64 ListSelect = 0x1acf6b0, ListShow = 0x1acfb20;
/// The row's copy of its default value (the page's "Default").
constexpr std::size_t RowDefault = 0x3d4;
constexpr u64 FactoryVtable = 0x533d120; ///< a System item's {vtable, page factory fn}
constexpr u64 ContentVtable = 0x5343880; ///< an options page's {vtable, content fn}
/// The option page layout (optionsetting.gfx) the port's pages use, by name: its title's text
/// id and its rows. ControllSetting stacked its six rows upwards, and a row's pop-up list showed
/// the rows below through it: the runtime gives the game a copy with them stacked downwards, as
/// the game's own pop-up rows have them (src/runtime_file.c, menu_layout_file).
struct Layout {
    u64 name;
    u32 title, subtitle; ///< StaticText ids in the layout (0: none)
    std::size_t rows;
};
constexpr Layout ControlsLayout{0x4934065, 113020, 0, 11}; // "ControllSetting" (11 rows + Item_11_0 Defaults)
constexpr u32 TextName = 0xc8, TextHelp = 0xc9; // SP_menu text / SP_one-line help
constexpr u32 ControlsItem = 110000;            // "Controls" in the System menu: Keybinds follow it
constexpr u32 ScreenSoundItem = 110001;         // Native "Environment" in System -> renamed "Audio" ("Звук"); Display/Graphics/Effects follow it
constexpr u32 EnvironmentPageTitle = 111020;    // StaticText_111020 inside env_sp -> renamed "Audio" ("Звук")
constexpr u32 EnvironmentPageHelp = 111000;     // Native "Change environment." help string
constexpr u32 TitleNewGameItem = 401303;        // "New Game" / "Новая игра" on the Title Screen
constexpr u32 TitleLogInItem = 401306;          // 0x61f9a: native "Log In" item on Offline Title Screen
constexpr u64 AddTitleMenuItem = 0x1b4c9a0;     // (menu, pair, factory_fn, arg): adds Continue/Load/NewGame/System
constexpr u64 TitleContinueAddRet = 0x1b4a507;  // return address of AddTitleMenuItem for Continue in TitleMenuBuilder
constexpr u64 TitleLoadGameAddRet = 0x1b4a609;  // return address of AddTitleMenuItem for Load Game in TitleMenuBuilder
constexpr u64 TitleNewGameAddRet = 0x1b4a66e;   // return address of AddTitleMenuItem for New Game in TitleMenuBuilder
constexpr u64 TitleNewGameNoSavesAddRet = 0x1b4a823; // return address of AddTitleMenuItem for New Game when 0 saves exist
constexpr u64 TitleSystemAddRet = 0x1b4a925;    // return address of AddTitleMenuItem for System in TitleMenuBuilder (0x1b4a3d0)
constexpr u64 TitleInfoAddRet = 0x1b4ab33;      // return address of AddPageItem for PS4 PSN Information (0x61f99) in TitleMenuBuilder
constexpr u64 TitleLogInAddRet = 0x1b4b1f9;     // return address of AddTitleMenuItem for native Log In in TitleMenuBuilder
constexpr u64 SystemExitGameAddRet = 0x1bb4372; // return address of AddTitleMenuItem for native Exit Game (110004) in SystemMenuBuilder (0x1bb3ad0)
constexpr u64 ExitGameStepFactory = 0x1c0c9f0;  // (out, arg): builds native Exit Game confirmation + autosave MenuStep
constexpr u64 MenuManGlobal = 0x5562878;        // MenuMan** (+0x25c = quit-to-title confirmed by 0x1c0d050)
constexpr u64 TitleOnlineContextGlobal = 0x55801c8; // TitleOnlineContext (+0x1b4 init, +0x1b5/+0x1b6 offline flag)
constexpr u64 FrpgNetManGlobal = 0x553b120;         // FrpgNetMan** (+0x0a online enabled byte)
constexpr u64 RefreshTitleHeaderFn = 0x1b38820;     // (title_ctx): refreshes top-right ONLINE/OFFLINE badge & version text
constexpr u64 ContinueStepBuildFn = 0x1b481d0;  // Continue std::function invoke (vtable 0x533bcf0 +0x10)
constexpr u64 ContinueFunctorVtable = 0x533bcf0;
constexpr u64 NewGameStepBuildFn = 0x1b399d0;   // (out, title_ctx, widget+0x48): builds native New Game / ChrMakeTop step
constexpr u64 NewGameStartMovieFn = 0x1b3c8c0;  // VT 0x533ac00[2]: starts pre-CharMake opening Blood Minister CSMovie
constexpr u64 TitleResultGlobal = 0x5580334;    // u32: 1 = fresh New Game (State 5 Clinic intro), 0 = normal Load/Title
constexpr u64 TitleMovieStateGlobal = 0x5580380; // u32: 2 while intro movie active, 0 on Title Menu
constexpr u64 SoundManGlobal = 0x5562fd8;       // CSSoundMan**
constexpr u64 PlayTitleBgmFn = 0x17747a0;       // (SoundMan*, 0xa): restores Title Screen BGM (verified at Cancel 0x1b3e347)
constexpr u64 ShowCommandListFn = 0x1b17980;    // (widget, bool show): slides Title Menu CommandList in/out (0x1beceb0)
constexpr u64 GameDataManGlobal = 0x553b130;    // GameDataMan* (+0x50 profile->+0x7d0 last_slot, +0x58 save_list)
constexpr u64 BindCommandList = 0x1bea820;      // (out_step, menu, cmd_list_mc): binds Title/Startup menu items
constexpr u64 TitleOnlineChoiceBindRet = 0x1b39303; // return address of BindCommandList in Online/Offline choice (0x1b39030)
constexpr u64 TitleMenuBindRet = 0x1b4adb8;     // return address of BindCommandList inside TitleMenuBuilder (0x1b4a3d0)
constexpr u64 TitleMenuStepTick = 0x1c1d420;    // vtable 0x5345ee0[3]: ticks CommandList MenuStep every frame

const u8 MsgLookupPrologue[] = {0x89, 0xf0, 0x48, 0x8b, 0x77, 0x08, 0x48, 0x8b, 0x34, 0xc6};
const u8 AddPageItemPrologue[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
const u8 NewGameStartMoviePrologue[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x56};
const u8 RowInputPrologue[] = {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};

u64 image_base = 0;
template <typename F>
F Game(u64 va) {
    return reinterpret_cast<F>(image_base + va);
}

// ---- Texts: ids from IdBase up, looked up by the game like its own messages. ----
constexpr u32 IdBase = 0x7f0000;
struct Text {
    std::u16string english, russian;
};
std::vector<Text> texts;

std::u16string Utf16(const char* utf8) {
    std::u16string out;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(utf8); *p;) {
        u32 c = *p++;
        if (c >= 0xf0) {
            c = (c & 7) << 18 | (p[0] & 0x3f) << 12 | (p[1] & 0x3f) << 6 | (p[2] & 0x3f);
            p += 3;
        } else if (c >= 0xe0) {
            c = (c & 15) << 12 | (p[0] & 0x3f) << 6 | (p[1] & 0x3f);
            p += 2;
        } else if (c >= 0xc0) {
            c = (c & 31) << 6 | (p[0] & 0x3f);
            p += 1;
        }
        if (c >= 0x10000) {
            c -= 0x10000;
            out.push_back(char16_t(0xd800 + (c >> 10)));
            out.push_back(char16_t(0xdc00 + (c & 0x3ff)));
        } else {
            out.push_back(char16_t(c));
        }
    }
    return out;
}
int ActiveOrbisLanguage() {
    // Map BbSettings::kGameLanguages (0..20) to PS4 SceSystemServiceParamLang (0..20).
    static constexpr int kGameLangToOrbis[BbSettings::GameLanguageCount] = {
        0,  // 0: jajp
        18, // 1: engb
        2,  // 2: frfr
        5,  // 3: itit
        4,  // 4: dede
        3,  // 5: eses
        20, // 6: esar
        17, // 7: ptbr
        1,  // 8: enus
        6,  // 9: nlnl
        16, // 10: plpl
        8,  // 11: ruru
        14, // 12: dadk
        15, // 13: nono
        12, // 14: fifi
        13, // 15: svse
        19, // 16: trtr
        7,  // 17: ptpt
        10, // 18: zhtw
        9,  // 19: kokr
        11, // 20: zhcn
    };
    const int idx = BbSettings::Get().game_text_language.load(std::memory_order_relaxed);
    if (idx >= 0 && idx < BbSettings::GameLanguageCount) {
        return kGameLangToOrbis[idx];
    }
    static const int env_lang = [] {
        const char* env = std::getenv("BB_LANGUAGE");
        return (env && *env) ? std::atoi(env) : 1; // 1 = English US by default
    }();
    return env_lang;
}

const char* TranslateForCurrentGameLang(const char* en) {
    const int lang = ActiveOrbisLanguage();
    if (lang == 1 || lang == 18 || lang == 8 || !en) {
        return en;
    }
    struct Entry {
        const char* en;
        const char* fr; // 2
        const char* es; // 3, 20
        const char* de; // 4
        const char* it; // 5
        const char* pt; // 7, 17
        const char* pl; // 16
        const char* ja; // 0
        const char* ko; // 9
        const char* zh; // 10, 11
    };
    static constexpr Entry Table[] = {
        {"Display", "Affichage", "Pantalla", "Anzeige", "Schermo", "Tela", "Ekran", "ディスプレイ", "디스플레이", "显示"},
        {"Graphics", "Graphismes", "Gráficos", "Grafik", "Grafica", "Gráficos", "Grafika", "グラフィック", "그래픽", "图形"},
        {"Effects", "Effets", "Efectos", "Effekte", "Effetti", "Efeitos", "Efekty", "エフェクト", "효과", "特效"},
        {"Aspect Ratio", "Format d'image", "Relación de aspecto", "Seitenverhältnis", "Rapporto d'aspetto", "Proporção de tela", "Proporcje ekranu", "アスペクト比", "화면 비율", "宽高比"},
        {"Resolution", "Résolution", "Resolución", "Auflösung", "Risoluzione", "Resolução", "Rozdzielczość", "解像度", "해상도", "分辨率"},
        {"Window Mode", "Mode d'affichage", "Modo de ventana", "Fenstermodus", "Modalità finestra", "Modo de janela", "Tryb okna", "画面モード", "화면 모드", "窗口模式"},
        {"Fullscreen", "Plein écran", "Pantalla completa", "Vollbild", "Schermo intero", "Tela cheia", "Pełny ekran", "フルスクリーン", "전체 화면", "全屏"},
        {"Borderless Windowed", "Fenêtré sans bordure", "Ventana sin bordes", "Rahmenloses Fenster", "Finestra senza bordi", "Janela sem bordas", "Okno bez ramki", "ボーダレスウィンドウ", "테두리 없는 창", "无边框窗口"},
        {"Windowed", "Fenêtré", "Ventana", "Fenster", "Finestra", "Modo janela", "W oknie", "ウィンドウ", "창 모드", "窗口"},
        {"FPS Limit", "Limite de FPS", "Límite de FPS", "FPS-Limit", "Limite FPS", "Limite de FPS", "Limit FPS", "最大フレームレート", "FPS 제한", "帧率上限"},
        {"Anti-Aliasing", "Anticrénelage", "Antialiasing", "Kantenglättung", "Anti-Aliasing", "Anti-Aliasing", "Wygładzanie krawędzi", "アンチエイリアス", "안티앨리어싱", "抗锯齿"},
        {"Upscaler", "Mise à l'échelle", "Escalador", "Upscaler", "Upscaler", "Upscaler", "Skalowanie", "アップスケーラー", "업스케일러", "超分辨率"},
        {"Upscaler Mode", "Mode d'échelle", "Modo de escalado", "Upscaler-Modus", "Modalità Upscaler", "Modo do Upscaler", "Tryb skalowania", "アップスケールモード", "업스케일 모드", "缩放模式"},
        {"Sharpness (RCAS)", "Netteté (RCAS)", "Nitidez (RCAS)", "Schärfe (RCAS)", "Nitidezza (RCAS)", "Nitidez (RCAS)", "Ostrość (RCAS)", "シャープネス (RCAS)", "선명도 (RCAS)", "锐化 (RCAS)"},
        {"Texture Quality", "Qualité des textures", "Calidad de texturas", "Texturqualität", "Qualità texture", "Qualidade de texturas", "Jakość tekstur", "テクスチャ品質", "텍스처 품질", "纹理质量"},
        {"Shadow Quality", "Qualité des ombres", "Calidad de sombras", "Schattenqualität", "Qualità ombre", "Qualidade das sombras", "Jakość cieni", "シャドウ品質", "그림자 품질", "阴影质量"},
        {"Anisotropic Filtering", "Filtrage anisotrope", "Filtro anisotrópico", "Anisotrope Filterung", "Filtro anisotropico", "Filtro anisotrópico", "Filtrowanie anizotropowe", "異方性フィルタリング", "이방성 필터링", "各向异性过滤"},
        {"Model Detail (LOD)", "Détail des modèles (LOD)", "Detalle de modelos (LOD)", "Modelldetails (LOD)", "Dettaglio modelli (LOD)", "Detalhe dos modelos (LOD)", "Szczegółowość modeli (LOD)", "モデル詳細度 (LOD)", "모델 디테일 (LOD)", "模型细节 (LOD)"},
        {"UI & Icons Upscale", "Upscaling UI & Icônes", "Escalado de UI e iconos", "UI- & Icon-Upscaling", "Upscaling UI e icone", "Upscale de UI e ícones", "Skalowanie UI i ikon", "UI・アイコン高解像度化", "UI 및 아이콘 업스케일", "UI 与图标超分辨率"},
        {"Smooth High-FPS UI", "Interface fluide haute FPS", "UI fluida a altos FPS", "Flüssiges High-FPS-UI", "UI fluida ad alti FPS", "UI fluida em alto FPS", "Płynny interfejs High-FPS", "高FPS滑らかUI", "부드러운 고FPS UI", "流畅高帧率界面"},
        {"On (AI / SDF 2x-4x)", "Activé (IA / SDF 2x-4x)", "Activado (IA / SDF 2x-4x)", "Ein (KI / SDF 2x-4x)", "Attivato (IA / SDF 2x-4x)", "Ativado (IA / SDF 2x-4x)", "Wł. (AI / SDF 2x-4x)", "オン (AI / SDF 2x-4x)", "켜짐 (AI / SDF 2x-4x)", "开启 (AI / SDF 2x-4x)"},
        {"Uncapped", "Illimité", "Sin límite", "Unbegrenzt", "Illimitato", "Ilimitado", "Bez limitu", "無制限", "제한 없음", "无限制"},
        {"Off", "Désactivé", "Desactivado", "Aus", "Disattivato", "Desativado", "Wył.", "オフ", "꺼짐", "关闭"},
        {"On", "Activé", "Activado", "Ein", "Attivato", "Ativado", "Wł.", "オン", "켜짐", "开启"},
        {"Normal", "Normal", "Normal", "Normal", "Normale", "Normal", "Normalna", "標準", "보통", "正常"},
        {"Inverted", "Inversé", "Invertido", "Invertiert", "Invertito", "Invertido", "Odwrócona", "反転", "반전", "反转"},
        {"Mouse Speed", "Vitesse souris", "Velocidad del ratón", "Mausgeschwindigkeit", "Velocità mouse", "Velocidade do mouse", "Czułość myszy", "マウス感度", "마우스 감도", "鼠标速度"},
        {"Controller Vibration", "Vibrations manette", "Vibración del mando", "Controller-Vibration", "Vibrazione controller", "Vibração do controle", "Wibracje kontrolera", "振動機能", "패드 진동", "手柄震动"},
        {"Camera Sensitivity", "Sensibilité caméra", "Sensibilidad de cámara", "Kameraempfindlichkeit", "Sensibilità telecamera", "Sensibilidade da câmera", "Czułość kamery", "カメラ速度", "카메라 감도", "视角灵敏度"},
        {"Camera X-Axis", "Caméra axe X", "Eje X de cámara", "Kamera X-Achse", "Asse X telecamera", "Eixo X da câmera", "Oś X kamery", "カメラ左右操作", "카메라 좌우 조작", "视角 X 轴"},
        {"Camera Y-Axis", "Caméra axe Y", "Eje Y de cámara", "Kamera Y-Achse", "Asse Y telecamera", "Eixo Y da câmera", "Oś Y kamery", "カメラ上下操作", "카메라 상하 조작", "视角 Y 轴"},
        {"Auto Target Switch", "Changement de cible auto", "Cambio auto. de objetivo", "Auto-Zielwechsel", "Cambio bersaglio auto.", "Troca auto. de alvo", "Auto-zmiana celu", "ターゲット自動変更", "타겟 자동 변경", "自动切换锁定"},
        {"Camera Auto-Adjust", "Ajustement caméra auto", "Ajuste auto. de cámara", "Kamera-Auto-Korrektur", "Regolazione auto. telecamera", "Ajuste auto. da câmera", "Auto-korekta kamery", "カメラ自動補正", "카메라 자동 보정", "视角自动回避"},
        {"Move Forward", "Avancer", "Avanzar", "Vorwärts bewegen", "Muovi avanti", "Mover para frente", "Ruch w przód", "前進", "앞으로 이동", "向前移动"},
        {"Move Back", "Reculer", "Retroceder", "Rückwärts bewegen", "Muovi indietro", "Mover para trás", "Ruch w tył", "後退", "뒤로 이동", "向后移动"},
        {"Move Left", "Aller à gauche", "Mover a la izquierda", "Nach links bewegen", "Muovi a sinistra", "Mover para a esquerda", "Ruch w lewo", "左移動", "왼쪽으로 이동", "向左移动"},
        {"Move Right", "Aller à droite", "Mover a la derecha", "Nach rechts bewegen", "Muovi a destra", "Mover para a direita", "Ruch w prawo", "右移動", "오른쪽으로 이동", "向右移动"},
        {"Dodge / Sprint / Backstep", "Esquive / Sprint / Pas arrière", "Esquivar / Correr / Paso atrás", "Ausweichen / Sprinten / Rückschritt", "Schivata / Scatto / Passo indietro", "Esquiva / Corrida / Passo atrás", "Unik / Sprint / Odskok", "回避 / ダッシュ / バックステップ", "회피 / 질주 / 백스텝", "闪避 / 冲刺 / 后撤步"},
        {"Interact / Confirm", "Interagir / Confirmer", "Interactuar / Confirmar", "Interagieren / Bestätigen", "Interagisci / Conferma", "Interagir / Confirmar", "Interakcja / Potwierdź", "調べる / 決定", "상호작용 / 확인", "互动 / 确认"},
        {"Use Quick Item", "Utiliser objet rapide", "Usar objeto rápido", "Schnellgegenstand benutzen", "Usa oggetto rapido", "Usar item rápido", "Użyj przedmiotu", "アイテム使用", "퀵 아이템 사용", "使用快捷道具"},
        {"Blood Vial (Heal)", "Fiole de sang (Soin)", "Vial de sangre (Curar)", "Blutphiole (Heilen)", "Fiala di sangue (Cura)", "Frasco de sangue (Curar)", "Fiolka krwi (Leczenie)", "輸血液を使用", "수혈액 사용 (회복)", "使用采血瓶（治疗）"},
        {"Light Attack", "Attaque légère", "Ataque ligero", "Leichter Angriff", "Attacco leggero", "Ataque leve", "Szybki atak", "通常攻撃 (R1)", "약공격 (R1)", "轻攻击 (R1)"},
        {"Heavy Attack", "Attaque puissante", "Ataque fuerte", "Schwerer Angriff", "Attacco pesante", "Ataque forte", "Silny atak", "強攻撃 (R2)", "강공격 (R2)", "重攻击 (R2)"},
        {"Firearm Shot / Parry", "Tir d'arme à feu / Parade", "Disparo / Parry", "Schusswaffe / Parieren", "Colpo arma da fuoco / Parry", "Disparo / Parry", "Strzał z broni palnej", "銃撃 / パリィ (L2)", "총격 / 패리 (L2)", "枪击 / 枪反 (L2)"},
        {"Transform Weapon", "Transformer l'arme", "Transformar arma", "Waffe transformieren", "Trasforma arma", "Transformar arma", "Przekształć broń", "武器変形 (L1)", "무기 변형 (L1)", "武器变形 (L1)"},
        {"Lock-On / Reset Camera", "Verrouiller / Réinit. caméra", "Fijar objetivo / Cámara", "Anvisieren / Kamera", "Aggancia / Resetta visuale", "Travar mira / Câmera", "Namierzanie / Kamera", "ターゲット固定 / カメラリセット", "타겟 고정 / 카메라 리셋", "锁定目标 / 重置视角"},
        {"Chromatic Aberration", "Aberration chromatique", "Aberración cromática", "Chromatische Aberration", "Aberrazione cromatica", "Aberração cromática", "Aberracja chromatyczna", "色収差", "색수차", "色差"},
        {"Depth of Field (DoF)", "Profondeur de champ (DoF)", "Profundidad de campo (DoF)", "Tärfenschärfe (DoF)", "Profondità di campo (DoF)", "Profundidade de campo (DoF)", "Głębia ostrości (DoF)", "被写界深度 (DoF)", "피사계 심도 (DoF)", "景深 (DoF)"},
        {"Motion Blur", "Flou de mouvement", "Desenfoque de movimiento", "Bewegungsunschärfe", "Motion Blur", "Desfoque de movimento", "Rozmycie w ruchu", "モーションブラー", "모션 블러", "动态模糊"},
        {"Ambient Occlusion (SSAO)", "Occlusion ambiante (SSAO)", "Oclusión ambiental (SSAO)", "Umgebungsverdeckung (SSAO)", "Occlusione ambientale (SSAO)", "Oclusão ambiental (SSAO)", "Okluzja otoczenia (SSAO)", "アンビエントオクルージョン (SSAO)", "앰비언트 오클루전 (SSAO)", "环境光遮蔽 (SSAO)"},
        {"Dynamic Shadows", "Ombres dynamiques", "Sombras dinámicas", "Dynamische Schatten", "Ombre dinamiche", "Sombras dinâmicas", "Dynamiczne cienie", "ダイナミックシャドウ", "동적 그림자", "动态光源阴影"},
        {"SSR Reflections", "Reflets SSR", "Reflejos SSR", "SSR-Reflexionen", "Riflessi SSR", "Reflexos SSR", "Odbicia SSR", "スクリーンスペース反射 (SSR)", "화면 공간 반사 (SSR)", "屏幕空间反射 (SSR)"},
        {"Bloom", "Bloom (Lueur)", "Bloom (Resplandor)", "Bloom (Überstrahlen)", "Bloom (Bagliore)", "Bloom (Brilho)", "Poświata (Bloom)", "ブルーム (光彩)", "블룸 (광채)", "泛光 (Bloom)"},
        {"Enhanced GTAO / SSAO", "GTAO / SSAO amélioré", "GTAO / SSAO mejorado", "Verbessertes GTAO / SSAO", "GTAO / SSAO migliorato", "GTAO / SSAO aprimorado", "Ulepszone GTAO / SSAO", "高精度 GTAO / SSAO", "향상된 GTAO / SSAO", "增强型双尺度 GTAO / SSAO"},
        {"Contact Micro-Shadows", "Micro-ombres de contact", "Micro-sombras de contacto", "Kontakt-Mikroschatten", "Micro-ombre di contatto", "Micro-sombras de contato", "Kontaktowe mikro-cienie", "コンタクトマイクロシャドウ", "접촉 마이크로 그림자", "屏幕空间接触微阴影"},
        {"High-Precision Ultra SSR", "Ultra SSR haute précision", "Ultra SSR de alta precisión", "Hochpräzises Ultra-SSR", "Ultra SSR ad alta precisione", "Ultra SSR de alta precisão", "Wysokoprecyzyjne Ultra SSR", "高精度ウルトラ SSR", "고정밀 울트라 SSR", "高精度 Ultra SSR (2x 步进)"},
        {"True Black & Vibrance", "Noir profond (OLED) & Vibrance", "Negro puro (OLED) y viveza", "Tiefschwarz (OLED) & Brillanz", "Nero puro (OLED) e vividezza", "Preto puro (OLED) e vivacidade", "Głęboka czerń (OLED) i nasycenie", "トゥルーブラック (OLED) & 彩度", "트루 블랙 (OLED) 및 채도", "纯黑去雾 (OLED) 与色彩鲜艳度"},
        {"Native HDR10 (PQ)", "HDR10 natif (PQ)", "HDR10 nativo (PQ)", "Natives HDR10 (PQ)", "HDR10 nativo (PQ)", "HDR10 nativo (PQ)", "Natywny HDR10 (PQ)", "ネイティブ HDR10 (PQ)", "네이티브 HDR10 (PQ)", "原生 HDR10 输出 (PQ)"},
        {"Debug", "Debug", "Depuración", "Debug", "Debug", "Debug", "Debug", "デバッグ", "디버그", "调试信息"},
        {"Additional Debug", "Debug détaillé", "Depuración detallada", "Erweitertes Debug", "Debug dettagliato", "Debug detalhado", "Szczegółowy debug", "詳細デバッグ", "상세 디버그", "详细调试信息"},
        {"Camera Follow Hotkey", "Raccourci suivi caméra", "Atajo seguimiento cámara", "Kamera-Folgemodus-Taste", "Tasto modalità telecamera", "Atalho modo de câmera", "Skrót trybu kamery", "カメラ追従切替キー", "카메라 추적 전환 키", "视角跟随切换热键"},
        {"God Menu", "God Menu", "God Menu", "God Menu", "God Menu", "God Menu", "God Menu", "God Menu", "God Menu", "God Menu"},
        {"Camera Follow Mode", "Suivi de la caméra", "Seguimiento de cámara", "Kamera-Folgemodus", "Inseguimento telecamera", "Seguimento da câmera", "Śledzenie kamery", "カメラ追従モード", "카메라 추적 모드", "视角跟随模式"},
        {"Loading Screen Tips Timer", "Minuteur d'astuces", "Temporizador de consejos", "Ladebildschirm-Tipps-Timer", "Timer consigli caricamento", "Timer de dicas na carga", "Timer wskazówek ładowania", "ロード画面ヒント表示時間", "로딩 화면 팁 타이머", "加载界面提示计时器"},
        {"Original (PS4)", "Original (PS4)", "Original (PS4)", "Original (PS4)", "Originale (PS4)", "Original (PS4)", "Oryginalny (PS4)", "オリジナル (PS4)", "오리지널 (PS4)", "原版惯性 (PS4)"},
        {"Balanced", "Équilibré", "Equilibrado", "Ausgewogen", "Bilanciato", "Equilibrado", "Zbalansowany", "バランス", "밸런스", "均衡"},
        {"Locked (Rigid 1:1)", "Verrouillé (Rigide 1:1)", "Fijo (Rígido 1:1)", "Fixiert (Starr 1:1)", "Bloccato (Rigido 1:1)", "Fixo (Rígido 1:1)", "Sztywny (1:1)", "固定 (リジッド 1:1)", "고정 (1:1 직결)", "完全锁定 (1:1 刚性)"},
        {"Exit Game", "Quitter le jeu", "Salir del juego", "Spiel beenden", "Esci dal gioco", "Sair do jogo", "Wyjdź z gry", "ゲームを終了", "게임 종료", "退出游戏"},
        {"Exit Bloodborne and return to desktop.", "Quitter Bloodborne et revenir au bureau.", "Salir de Bloodborne y volver al escritorio.", "Bloodborne beenden und zum Desktop zurückkehren.", "Esci da Bloodborne e torna al desktop.", "Sair de Bloodborne e voltar para a área de trabalho.", "Zamknij Bloodborne i wróć do pulpitu.", "Bloodborneを終了してデスクトップに戻ります。", "Bloodborne을 종료하고 바탕 화면으로 돌아갑니다.", "退出《血源诅咒》并返回桌面。"},
        {"Exit to Desktop", "Quitter vers le bureau", "Salir al escritorio", "Zum Desktop beenden", "Esci al desktop", "Sair para a área de trabalho", "Wyjdź do pulpitu", "デスクトップへ終了", "바탕 화면으로 종료", "退出到桌面"},
        {"Save your progress and exit Bloodborne to the desktop.", "Sauvegarder votre progression et quitter Bloodborne vers le bureau.", "Guarda tu progreso y sal de Bloodborne al escritorio.", "Fortschritt speichern und Bloodborne zum Desktop beenden.", "Salva i progressi ed esci da Bloodborne al desktop.", "Salve seu progresso e saia de Bloodborne para a área de trabalho.", "Zapisz postępy i zamknij Bloodborne do pulpitu.", "進行状況を保存してBloodborneを終了し、デスクトップに戻ります。", "진행 상황을 저장하고 Bloodborne을 종료하여 바탕 화면으로 돌아갑니다.", "保存进度并退出《血源诅咒》返回桌面。"},
        {"Default", "Par défaut", "Predeterminado", "Standard", "Predefinito", "Padrão", "Domyślne", "標準", "기본값", "默认"},
    };
    for (const auto& e : Table) {
        if (std::strcmp(en, e.en) == 0) {
            switch (lang) {
                case 2: return e.fr;
                case 3:
                case 20: return e.es;
                case 4: return e.de;
                case 5: return e.it;
                case 7:
                case 17: return e.pt;
                case 16: return e.pl;
                case 0: return e.ja;
                case 9: return e.ko;
                case 10:
                case 11: return e.zh;
                default: return en;
            }
        }
    }
    return en;
}

u32 AddText(const char* english, const char* russian) {
    texts.push_back({Utf16(TranslateForCurrentGameLang(english)), Utf16(russian)});
    return IdBase + u32(texts.size() - 1);
}
/// The game's own language decides (its "New Game" / "Screen/Sound" text in Cyrillic: Russian,
/// else English); falls back to BB_LANGUAGE=8 or BB_MENU_LANGUAGE=ru before any FMG lookup.
enum class GameLanguage { Unknown, English, Russian };
std::atomic<GameLanguage> game_language{GameLanguage::Unknown};

bool RussianTexts() {
    const GameLanguage gl = game_language.load(std::memory_order_relaxed);
    if (gl == GameLanguage::Russian || ActiveOrbisLanguage() == 8) {
        return true;
    }
    if (gl == GameLanguage::English) {
        return false;
    }
    const char* menu_lang = std::getenv("BB_MENU_LANGUAGE");
    return menu_lang && (menu_lang[0] == 'r' || menu_lang[0] == 'R') &&
           (menu_lang[1] == 'u' || menu_lang[1] == 'U');
}

// Texts that change while the game runs (the chosen aspect ratio's resolutions, "Auto (21:9)",
// the 6 dynamic rows inside the unified Controls page, and the 6 dynamic rows inside Display):
// fixed buffers rewritten in place, so a text the game holds stays valid.
constexpr u32 DynamicBase = IdBase + 0x8000;
constexpr u32 CoopDynamicBase = IdBase + 0x9000;
constexpr int CoopDynamicSlots = 8;
std::u16string coop_dynamic_texts[CoopDynamicSlots];
constexpr std::size_t DynamicLength = 128;
struct DynamicText {
    char16_t english[DynamicLength]{}, russian[DynamicLength]{};
};
constexpr u32 OutputSlots = 16;    ///< BbSettings::OutputList
constexpr int ControlsSlotCount = 11; ///< all 11 visible rows in Controls scroll across the active layout
enum class ControlsRowKind {
    ControlType,
    MenuMouseCursor,
    KeyBind,
    PadBind,
    MouseSpeed,
    Vibration,
    CameraSens,
    CameraFov,
    CameraDistance,
    CameraFollow,
    KbTurnSpeed,
    InstantSprint,
    CameraX,
    CameraY,
    AutoTarget,
    CameraAdjust,
    LoadingTipsTimer,
    ItemHotkeyMode,
};
struct ControlsRowDesc {
    ControlsRowKind kind = ControlsRowKind::ControlType;
    int bind_idx = -1;
};
bool active_controls_is_keybinds = false; ///< false = System->Controls (11 settings), true = System->Key Bindings
bool keybinds_gamepad_layout = false;     ///< snapshotted on Key Bindings open (follows ControlType / Auto device)

bool ResolveKeyBindingsGamepadLayout() {
    const int ctrl = BbSettings::Get().control_type.load(std::memory_order_relaxed);
    if (BbSettings::IsGamepadControlType(ctrl)) {
        return true;
    }
    if (ctrl == BbSettings::ControlAuto) {
        const int dev = runtime_pad_prompt_device();
        return dev == 0 || dev == 1;
    }
    return false;
}
bool ControlsPlayStationStyle() {
    const int ctrl = BbSettings::Get().control_type.load(std::memory_order_relaxed);
    if (ctrl == BbSettings::ControlGamepadXbox) {
        return false;
    }
    if (ctrl == BbSettings::ControlGamepadPS) {
        return true;
    }
    return runtime_pad_prompt_device() != 1;
}
int ActiveControlsCount() {
    if (active_controls_is_keybinds) {
        return keybinds_gamepad_layout ? int(BbSettings::PadActionCount)
                                       : int(BbSettings::KeyActionCount);
    }
    // System -> Controls: 16 settings (scrolls smoothly across the 11-row viewport).
    return 16;
}
int ActiveMaxControlsScroll() {
    return std::max(0, ActiveControlsCount() - ControlsSlotCount);
}
ControlsRowDesc ResolveControlsItem(int item_idx) {
    const int total = ActiveControlsCount();
    const int idx = std::clamp(item_idx, 0, total - 1);
    if (active_controls_is_keybinds) {
        return keybinds_gamepad_layout ? ControlsRowDesc{ControlsRowKind::PadBind, idx}
                                       : ControlsRowDesc{ControlsRowKind::KeyBind, idx};
    }
    switch (idx) {
    case 0: return {ControlsRowKind::ControlType, -1};
    case 1: return {ControlsRowKind::MenuMouseCursor, -1};
    case 2: return {ControlsRowKind::MouseSpeed, -1};
    case 3: return {ControlsRowKind::Vibration, -1};
    case 4: return {ControlsRowKind::CameraSens, -1};
    case 5: return {ControlsRowKind::CameraFov, -1};
    case 6: return {ControlsRowKind::CameraDistance, -1};
    case 7: return {ControlsRowKind::CameraFollow, -1};
    case 8: return {ControlsRowKind::KbTurnSpeed, -1};
    case 9: return {ControlsRowKind::InstantSprint, -1};
    case 10: return {ControlsRowKind::CameraX, -1};
    case 11: return {ControlsRowKind::CameraY, -1};
    case 12: return {ControlsRowKind::AutoTarget, -1};
    case 13: return {ControlsRowKind::CameraAdjust, -1};
    case 14: return {ControlsRowKind::LoadingTipsTimer, -1};
    default: return {ControlsRowKind::ItemHotkeyMode, -1};
    }
}
bool IsControlsBindable(ControlsRowKind k) {
    return k == ControlsRowKind::KeyBind || k == ControlsRowKind::PadBind;
}
bool IsControlsSlider(ControlsRowKind k) {
    return k == ControlsRowKind::MouseSpeed || k == ControlsRowKind::Vibration ||
           k == ControlsRowKind::CameraSens || k == ControlsRowKind::CameraFov ||
           k == ControlsRowKind::CameraDistance;
}
bool IsControlsSelectChoice(ControlsRowKind k) {
    return k == ControlsRowKind::ControlType || k == ControlsRowKind::MenuMouseCursor ||
           k == ControlsRowKind::CameraFollow || k == ControlsRowKind::KbTurnSpeed ||
           k == ControlsRowKind::InstantSprint ||
           k == ControlsRowKind::CameraX || k == ControlsRowKind::CameraY ||
           k == ControlsRowKind::AutoTarget || k == ControlsRowKind::CameraAdjust ||
           k == ControlsRowKind::LoadingTipsTimer || k == ControlsRowKind::ItemHotkeyMode;
}
bool IsControlsInlineToggle(ControlsRowKind k) {
    // Strictly pure 2-state Off / On toggles use inline `< Off / On >` ComboBox arrows;
    // all multi-choice rows and named 2-choice modes (Normal/Inverted, Select Only/Select & Use)
    // open the native pop-up selection box on Confirm (while also supporting quick Left/Right).
    return k == ControlsRowKind::InstantSprint || k == ControlsRowKind::AutoTarget ||
           k == ControlsRowKind::CameraAdjust || k == ControlsRowKind::LoadingTipsTimer;
}
constexpr int DisplaySlotCount = 11; ///< 11 visible rows shared by Display (15, scrollable) and Graphics (12-13, scrollable)
enum DisplayItem : int {
    // System -> Display (15 screen/output/HUD items, scrolls smoothly via PortScrollBarV):
    DispItemAspect = 0,
    DispItemResolution,
    DispItemWindowMode,
    DispItemFpsLimit,
    DispItemBackgroundFps,
    DispItemVsync,
    DispItemLowLatency,
    DispItemHdr10,
    DispItemHdrPeak,
    DispItemHdrPaperWhite,
    DispItemHdrUi,
    DispItemHdrBoost,
    DispItemTrueBlack,
    DispItemDisplayHud,
    DispItemSubtitles,
    DispItemPerfHud,
    // System -> Graphics (12-13 rendering/quality items, scrolls smoothly via PortScrollBarV):
    DispItemAntiAliasing,
    DispItemUpscaler,
    DispItemUpscalerMode,
    DispItemSharpness,
    DispItemFrameGeneration,
    DispItemObjectMotion,
    DispItemTextureQuality,
    DispItemShadowQuality,
    DispItemAnisotropic,
    DispItemModelLod,
    DispItemDistantCharacters,
    DispItemUiUpscale,
    DispItemUiInterp,
    DispItemClothPhysics,
    TotalDisplayItems
};
constexpr int DisplayPageItemCount = DispItemAntiAliasing; // 16 items (0..15)
constexpr int GraphicsPageFirstItem = DispItemAntiAliasing; // 16
constexpr int GraphicsPageMaxItems = TotalDisplayItems - GraphicsPageFirstItem; // up to 13 items
constexpr int kHdrPeakSteps[] = {0, 400, 500, 600, 700, 800, 900, 1000, 1200, 1500, 2000, 3000, 4000};
constexpr int kHdrPeakCount = int(sizeof(kHdrPeakSteps) / sizeof(kHdrPeakSteps[0]));
constexpr int kHdrPaperWhiteSteps[] = {80, 100, 120, 140, 160, 180, 200, 220, 250, 280, 320, 360, 400, 450, 500};
constexpr int kHdrPaperWhiteCount = int(sizeof(kHdrPaperWhiteSteps) / sizeof(kHdrPaperWhiteSteps[0]));
constexpr float kHdrBoostSteps[] = {0.0f, 0.40f, 0.70f, 1.00f, 1.40f};
constexpr const char* kHdrBoostEn[] = {"Off (0%)", "Low (40%)", "Medium (70%)", "High (100%)", "Max (140%)"};
constexpr const char* kHdrBoostRu[] = {"Выкл (0%)", "Низкое (40%)", "Среднее (70%)", "Высокое (100%)", "Макс (140%)"};
constexpr int kHdrBoostCount = int(sizeof(kHdrBoostSteps) / sizeof(kHdrBoostSteps[0]));
bool active_display_is_graphics = false; ///< false = System->Display (13), true = System->Graphics (12-13)
bool IsDispTemporalMotionMode() noexcept;
int BuildVisibleGraphicsList(int (&out)[GraphicsPageMaxItems]);
int ActiveDisplayItemCount() {
    if (!active_display_is_graphics) {
        return DisplayPageItemCount;
    }
    int tmp[GraphicsPageMaxItems];
    return BuildVisibleGraphicsList(tmp);
}
int ActiveDisplaySlotCount() {
    return DisplaySlotCount;
}
int ActiveDisplayFirstItem() {
    return active_display_is_graphics ? GraphicsPageFirstItem : 0;
}
int ActiveDisplayMaxScroll() {
    return std::max(0, ActiveDisplayItemCount() - ActiveDisplaySlotCount());
}
constexpr int EffectsSlotCount = 11; ///< 11 visible rows per screen in Effects
enum EffectsItemId : int {
    FxCa = 0,
    FxDof = 1,
    FxMbCam = 2,
    FxMbObj = 3,
    FxSsao = 4,
    FxDynShadows = 5,
    FxSsr = 6,
    FxBloom = 7,
    FxGtao = 8,
    FxContactShadows = 9,
    FxPcss = 10,
    FxSsgi = 11,
    FxHeatHaze = 12,
    FxCaStyle = 13,       ///< Conditional row shown only when FxCa > 0%: Default / Optical
    FxPlayerLight = 14,   ///< Default invisible Player Aura Light (FXR 210, 0..400%)
    FxCoopLight = 15,     ///< Multiplayer / Covenant Role Aura Light (FXR 211..215, 0..400%)
    FxHandLantern = 16,   ///< Hand Lantern light intensity & reach (FXR 21052, 0..400%)
    FxTorchLight = 17,    ///< Torch & Hunter's Torch light intensity & reach (FXR 21051, 0..400%)
    FxFireFlicker = 18,   ///< Organic multi-octave fire flicker replacing robotic triangle pulse
    FxVolumetricFog = 19, ///< Native Vulkan 1.3 Compute Froxel Volumetric Fog (Off/Subtle/Atmospheric)
    FxRtShadows = 20,     ///< Hardware Ray-Traced Shadows (Off / Medium / High)
    FxRtReflections = 21, ///< Hardware Ray-Traced Reflections (Off / Medium / High)
    FxRtGi = 22,          ///< Hardware RTAO + Hardware RT-GI (Off / Medium / High)
    FxRayTracing = 23,    ///< Unified Ray Tracing master preset (Off / Hybrid Low-Med-High / Custom)
    TotalEffectsItems = 24,
};
inline bool IsEffectsLightSlider(int item_idx) noexcept {
    return item_idx >= FxPlayerLight && item_idx <= FxTorchLight;
}
inline bool IsEffectsItemLockedByRtPreset(int item_idx) noexcept {
    if (!BbSettings::IsRtPresetManaged()) {
        return false;
    }
    return item_idx == FxSsao || item_idx == FxDynShadows || item_idx == FxRtShadows ||
           item_idx == FxSsr || item_idx == FxRtGi;
}
inline bool IsEffectsRasterShadowAddonLocked(int item_idx) noexcept {
    if (item_idx != FxPcss && item_idx != FxContactShadows) {
        return false;
    }
    return BbSettings::Get().shadow_quality.load(std::memory_order_relaxed) < 2 ||
           BbSettings::EffectiveRtShadowsMode() > 0;
}
inline int BuildVisibleEffectsList(int (&out)[TotalEffectsItems]) {
    int n = 0;
    // 1) Ray Tracing & Lighting (all 4 unified lighting pillars grouped contiguously right below Ray Tracing)
    out[n++] = FxRayTracing; // Unified Ray Tracing preset (Off / Hybrid Low-Med-High / Custom)
    out[n++] = FxSsao;       // Unified Ambient Occlusion (Off / Default / XeGTAO / VBAO / RTAO)
    out[n++] = FxDynShadows; // Unified Dynamic Shadows (Off / Default / Enhanced / RT Low-Med-High)
    out[n++] = FxSsr;        // Unified Reflections (Off / SSR Std-Ultra / RT Low-Med-High)
    out[n++] = FxRtGi;       // Unified Global Illumination (Off / SSGI / RT-GI Low-Med-High)
    if (BbSettings::EffectiveGiUiIndex() > 0) {
        out[n++] = FxSsgi; // Unified GI Intensity slider (20..200%)
    }
    out[n++] = FxPcss;
    out[n++] = FxContactShadows;
    out[n++] = FxVolumetricFog;
    // 2) PostFX & Fire
    out[n++] = FxBloom;
    out[n++] = FxDof;
    out[n++] = FxMbCam;
    out[n++] = FxMbObj;
    out[n++] = FxCa;
    if (BbSettings::EffectiveCaPercent() > 0) {
        out[n++] = FxCaStyle;
    }
    out[n++] = FxHeatHaze;
    out[n++] = FxFireFlicker;
    // 3) Player & Held Lights
    out[n++] = FxPlayerLight;
    out[n++] = FxCoopLight;
    out[n++] = FxHandLantern;
    out[n++] = FxTorchLight;
    return n;
}
inline int ActiveEffectsItemCount() {
    int tmp[TotalEffectsItems];
    return BuildVisibleEffectsList(tmp);
}
inline int MaxEffectsScroll() {
    return std::max(0, ActiveEffectsItemCount() - EffectsSlotCount);
}
constexpr int MaxChoicesPerSlot = 24;
constexpr int EffectsSlotChoiceStride = 10;
constexpr int DefaultResetSentinel = -999;
std::array<DynamicText, 1 + OutputSlots + 3 * ControlsSlotCount + 3 * DisplaySlotCount + 3 * EffectsSlotCount +
                        ControlsSlotCount * MaxChoicesPerSlot + DisplaySlotCount * MaxChoicesPerSlot +
                        EffectsSlotCount * EffectsSlotChoiceStride>
    dynamic_texts{};
constexpr u32 AutoText = DynamicBase;                                       ///< "Auto (21:9)"
constexpr u32 OutputTexts = DynamicBase + 1;                                ///< the resolutions (OutputSlots)
constexpr u32 ControlsSlotName = OutputTexts + OutputSlots;                 ///< dynamic row labels in Controls
constexpr u32 ControlsSlotHelp = ControlsSlotName + ControlsSlotCount;      ///< dynamic row helps in Controls
constexpr u32 ControlsSlotVal = ControlsSlotHelp + ControlsSlotCount;       ///< dynamic row values in Controls
constexpr u32 DisplaySlotName = ControlsSlotVal + ControlsSlotCount;        ///< dynamic row labels in Display
constexpr u32 DisplaySlotHelp = DisplaySlotName + DisplaySlotCount;         ///< dynamic row helps in Display
constexpr u32 DisplaySlotVal = DisplaySlotHelp + DisplaySlotCount;          ///< dynamic row values in Display
constexpr u32 ControlsSlotChoices = DisplaySlotVal + DisplaySlotCount;      ///< choice texts in Controls
constexpr u32 DisplaySlotChoices = ControlsSlotChoices + ControlsSlotCount * MaxChoicesPerSlot; ///< choice texts in Display
constexpr u32 EffectsSlotName = DisplaySlotChoices + DisplaySlotCount * MaxChoicesPerSlot; ///< 6 dynamic row labels in Effects
constexpr u32 EffectsSlotHelp = EffectsSlotName + EffectsSlotCount;         ///< 6 dynamic row helps in Effects
constexpr u32 EffectsSlotVal = EffectsSlotHelp + EffectsSlotCount;          ///< 6 dynamic row values in Effects
constexpr u32 EffectsSlotChoices = EffectsSlotVal + EffectsSlotCount;       ///< 6 * 4 choice texts in Effects

void Store16(char16_t (&out)[DynamicLength], const char* utf8) {
    const std::u16string text = Utf16(utf8);
    const std::size_t n = std::min(text.size(), DynamicLength - 1);
    for (std::size_t i = 0; i < n; ++i) {
        __atomic_store_n(&out[i], text[i], __ATOMIC_RELAXED);
    }
    __atomic_store_n(&out[n], char16_t(0), __ATOMIC_RELAXED);
}
void SetDynamic(u32 id, const char* english, const char* russian) {
    DynamicText& t = dynamic_texts[id - DynamicBase];
    Store16(t.english, TranslateForCurrentGameLang(english));
    Store16(t.russian, russian);
}

bool OurText(u32 id) {
    return (id >= IdBase && id < IdBase + texts.size()) ||
           (id >= DynamicBase && id < DynamicBase + dynamic_texts.size());
}
const char16_t* TextOf(u32 id) {
    const bool russian = RussianTexts();
    if (id >= DynamicBase) {
        const DynamicText& t = dynamic_texts[id - DynamicBase];
        return russian ? t.russian : t.english;
    }
    const Text& t = texts[id - IdBase];
    return russian ? t.russian.c_str() : t.english.c_str();
}

// ---- The port's values the game's rows edit (ints: the list rows bind ints). ----
enum Field : int {
    Aspect, OutputRes, Upscaler, Preset, Sharpness, ModelLod, AudioModeField,
    FirstEffect,
    FirstSlot = FirstEffect + BbSettings::EffectCount,
    FirstDisplaySlot = FirstSlot + ControlsSlotCount,
    FirstEffectsSlot = FirstDisplaySlot + DisplaySlotCount,
    FieldCount = int(FirstEffectsSlot) + EffectsSlotCount
};
int values[FieldCount];  // what the game's rows show and change (list rows bind ints)
u8 bytes[FieldCount];    // the same for toggle and slider rows (they bind bytes)
bool byte_field[FieldCount]; // fields shown by toggle or slider rows
int default_values[FieldCount]; // the port's defaults: what the page's "Default" sets
u8 default_bytes[FieldCount];
int applied[FieldCount]; // what Poll applied last
std::atomic<bool> values_valid{false};
constexpr float SharpnessStep = 0.2f; // the game's slider: 0..10 -> 0.0 .. 2.0
constexpr int SharpnessSteps = 11;
// 0..10 -> 0.20x .. 2.00x (5 = 1.00x default); 0 is minimum usable speed, never camera lock.
constexpr float MouseSensTable[] = {
    0.20f, 0.35f, 0.50f, 0.65f, 0.80f, 1.00f, 1.20f, 1.40f, 1.60f, 1.80f, 2.00f,
};
constexpr int MouseSensSteps = int(sizeof(MouseSensTable) / sizeof(MouseSensTable[0]));
constexpr int LodValues[] = {-2, 0, 1, 2};
/// The resolution row's values: the outputs of the aspect ratio it shows (value i: entry i). Set
/// when the page is built and when another aspect ratio is chosen on it (RefreshOutputRow, the
/// game's menu thread; Poll reads it once the rows have rested).
BbSettings::OutputList menu_outputs;
int output_row_aspect = -1; ///< the aspect ratio the resolution row shows

BbSettings::OutputSize MenuOutput(int aspect, int index) {
    if (menu_outputs.count == 0) return BbSettings::NearestOutput(aspect, BbSettings::OutputDefault);
    return BbSettings::NearestOutput(aspect, menu_outputs.sizes[std::clamp(index, 0, menu_outputs.count - 1)]);
}

/// The resolution row's value of `output` (0 if none).
int MenuOutputIndex(int aspect, BbSettings::OutputSize output) {
    for (int i = 0; i < menu_outputs.count; ++i) {
        if (MenuOutput(aspect, i) == output) return i;
    }
    return 0;
}

/// The resolution row's texts for `aspect`, "Auto (..)" for the monitor's aspect ratio.
void RefreshOutputs(int aspect) {
    const std::string group = BbSettings::AspectKey(BbSettings::ResolvedAspect(BbSettings::AspectAuto));
    SetDynamic(AutoText, ("Auto (" + group + ")").c_str(), ("Авто (" + group + ")").c_str());
    for (int i = 0; i < int(OutputSlots); ++i) {
        const auto o = MenuOutput(aspect, i);
        const std::string text = std::to_string(o.width) + " x " + std::to_string(o.height);
        SetDynamic(OutputTexts + u32(i), text.c_str(), text.c_str());
    }
}

void SyncDisplayStateFromSettings();

/// The rows' values of settings `s`.
void Fill(const BbSettings::Values& s, int* values) {
    values[Aspect] = s.aspect;
    values[OutputRes] = MenuOutputIndex(s.aspect, BbSettings::NearestOutput(
                                                      s.aspect, BbSettings::UnpackSize(s.output_res)));
    values[Upscaler] = s.upscaler;
    values[Preset] = s.preset;
    // One slider for both: 0 is sharpening off.
    values[Sharpness] =
        s.sharpen ? std::clamp(int(std::lround(s.sharpness / SharpnessStep)), 1, SharpnessSteps - 1) : 0;
    values[ModelLod] = 1;
    for (int i = 0; i < 4; ++i) {
        if (LodValues[i] == s.model_lod) values[ModelLod] = i;
    }
    values[AudioModeField] = std::clamp(s.audio_mode.load(std::memory_order_relaxed), 0,
                                        BbSettings::AudioModeCount - 1);
    for (int e = 0; e < BbSettings::EffectCount; ++e) {
        values[FirstEffect + e] = s.effects[e];
    }
    for (int slot = 0; slot < ControlsSlotCount; ++slot) {
        values[FirstSlot + slot] = 0;
    }
    for (int slot = 0; slot < DisplaySlotCount; ++slot) {
        values[FirstDisplaySlot + slot] = 0;
    }
    for (int slot = 0; slot < EffectsSlotCount; ++slot) {
        values[FirstEffectsSlot + slot] = 0;
    }
}

void LoadValues() {
    const int aspect = BbSettings::Get().aspect;
    menu_outputs = BbSettings::Outputs(aspect);
    RefreshOutputs(aspect);
    Fill(BbSettings::Get(), values);
    SyncDisplayStateFromSettings();
    output_row_aspect = values[Aspect];
    for (int f = 0; f < FieldCount; ++f) {
        bytes[f] = u8(values[f]);
    }
    // "Default" on the page: the game's resolution in this list.
    default_values[OutputRes] =
        MenuOutputIndex(aspect, BbSettings::NearestOutput(aspect, BbSettings::OutputDefault));
    std::memcpy(applied, values, sizeof(values));
    values_valid = true;
}

// ---- Pages and rows ----
enum class Kind { List, Toggle, Slider, Select };
struct Row {
    Field field;
    u32 name, help;
    std::vector<u32> choices; ///< value texts, value = index (a toggle: off, on)
    Kind kind = Kind::List;
};
struct Page {
    u32 name, help;
    const Layout* layout;
    std::vector<Row> rows; ///< at most the layout's
};
std::vector<Page> pages;

std::vector<Row> controls_rows;
std::vector<Row> env_audio_rows;
u32 audio_page_name = 0;
u32 audio_page_help = 0;
u32 exit_game_name = 0;
u32 exit_game_help = 0;
u32 exit_desktop_name = 0;
u32 exit_desktop_help = 0;
u32 switch_offline_name = 0;
u32 switch_offline_help = 0;
u32 switch_online_name = 0;
u32 switch_online_help = 0;
u32 team_page_name = 0, team_page_help = 0, team_row_name = 0, team_row_help = 0, team_row_value = 0;
u32 map_page_name = 0, map_page_help = 0, map_row_name = 0, map_row_help = 0;

/// True only when an actual online/co-op backend is enabled (Yharnam Together, The Hunter's Dream,
/// or shadNet/BBSC). False for Pure Offline (BB_ONLINE=0) and Offline Chalice Glyphs (local_chalice),
/// so offline modes never show an Online/Offline mode switcher on the Title Menu.
bool IsCoopOnlineBackend() noexcept {
    static const bool enabled = [] {
        const char* online = std::getenv("BB_ONLINE");
        if (!online || online[0] != '1' || online[1] != '\0') {
            return false;
        }
        const char* backend = std::getenv("BB_NET_BACKEND");
        if (backend && std::strcmp(backend, "local_chalice") == 0) {
            return false;
        }
        return true;
    }();
    return enabled;
}

void DefineTexts() {
    audio_page_name = AddText("Audio", "Звук");
    audio_page_help = AddText("Adjust music, sound effects, voice volume, and 3D audio output.",
                              "Настроить громкость музыки, эффектов, голоса и режим 3D-звука.");
    exit_game_name = AddText("Exit Game", "Выйти из игры");
    exit_game_help = AddText("Exit Bloodborne and return to desktop.",
                             "Выйти из Bloodborne на рабочий стол.");
    exit_desktop_name = AddText("Exit to Desktop", "Выйти на рабочий стол");
    exit_desktop_help = AddText("Save your progress and exit Bloodborne to the desktop.",
                                "Сохранить прогресс и выйти из Bloodborne на рабочий стол.");
    switch_offline_name = AddText("Switch to Offline", "Перейти в офлайн");
    switch_offline_help = AddText("Switch to offline solo mode without restarting the game.",
                                  "Перейти в одиночный офлайн-режим без перезапуска игры.");
    switch_online_name = AddText("Switch to Online", "Перейти в онлайн");
    switch_online_help = AddText("Reconnect to online co-op mode.",
                                 "Вернуться в онлайн-режим кооператива.");
    team_page_name = AddText("Multiplayer", "Мультиплеер");
    team_page_help = AddText("Form a hunting party, join friends by code, duel, or configure team rules",
                             "Собрать отряд, войти по коду, дуэли и правила совместной охоты");
    team_row_name = AddText("Team screen", "Экран команды");
    team_row_help = AddText("The team screen is open over the game",
                            "Экран команды открыт поверх игры");
    team_row_value = AddText("Open", "Открыт");
    map_page_name = AddText("Map", "Карта");
    map_page_help = AddText("View the world map, teammates, and travel to a lit lamp",
                            "Карта мира, союзники и перемещение к зажжённой лампе");
    map_row_name = AddText("Map screen", "Экран карты");
    map_row_help = AddText("The map is open over the game",
                           "Карта открыта поверх игры");
    const u32 off = AddText("Off", "Выкл"), on = AddText("On", "Вкл");
    const std::vector<u32> toggle = {off, on};
    const auto page = [](const char* en, const char* ru, const char* help_en, const char* help_ru,
                         const Layout& layout) {
        const u32 name = AddText(en, ru);
        pages.push_back({name, AddText(help_en, help_ru), &layout, {}});
    };
    const auto row = [](Field f, const char* en, const char* ru, const char* help_en,
                        const char* help_ru, std::vector<u32> choices, Kind kind = Kind::List) {
        if (kind == Kind::List && choices.size() == 2) {
            kind = Kind::Toggle; // left/right in place, as the game's own on/off rows
        }
        pages.back().rows.push_back(
            {f, AddText(en, ru), AddText(help_en, help_ru), std::move(choices), kind});
    };

    // Page 0: System -> Display (13 screen/output/HUD items, scrolls smoothly via PortScrollBarV).
    page("Display", "Экран",
         "Resolution, window mode, FPS limits, VSync, Low Latency, HDR10, HUD, Subtitles & Perf Overlay",
         "Разрешение, режим экрана, лимиты FPS, VSync, Low Latency, HDR10, HUD, субтитры и счётчик FPS",
         ControlsLayout);
    for (int slot = 0; slot < DisplaySlotCount; ++slot) {
        pages.back().rows.push_back(
            {Field(FirstDisplaySlot + slot),
             DisplaySlotName + u32(slot),
             DisplaySlotHelp + u32(slot),
             {DisplaySlotVal + u32(slot), DisplaySlotVal + u32(slot)},
             Kind::Select});
    }

    // Page 1: System -> Effects (14 post-processing & Vulkan 1.3 visual effects).
    page("Effects", "Эффекты",
         "Visual effects & Vulkan 1.3 Remaster Enhancements (switch live in-game)",
         "Визуальные эффекты и улучшения ремастера Vulkan 1.3 (меняются на лету)",
         ControlsLayout);
    for (int slot = 0; slot < EffectsSlotCount; ++slot) {
        pages.back().rows.push_back(
            {Field(FirstEffectsSlot + slot),
             EffectsSlotName + u32(slot),
             EffectsSlotHelp + u32(slot),
             {EffectsSlotVal + u32(slot), EffectsSlotVal + u32(slot)},
             Kind::Select});
    }

    // Page 2: System -> Key Bindings (placed directly under Controls in System menu).
    page("Key Bindings", "Назначение клавиш",
         "Customize keyboard, mouse, or gamepad bindings (follows Control Type / active controller)",
         "Настройка клавиш клавиатуры, мыши или кнопок геймпада (по типу управления)",
         ControlsLayout);

    // Page 3: System -> Graphics (12 rendering/quality items, scrolls smoothly via PortScrollBarV).
    page("Graphics", "Графика",
         "Anti-Aliasing, Upscaler (DLSS/FSR/TAA), Sharpness, Frame Gen, Textures, Shadows, LOD & Cloth",
         "Сглаживание, апскейлер (DLSS/FSR/TAA), резкость, генерация кадров, текстуры, тени, LOD и ткань",
         ControlsLayout);
    for (int slot = 0; slot < DisplaySlotCount; ++slot) {
        pages.back().rows.push_back(
            {Field(FirstDisplaySlot + slot),
             DisplaySlotName + u32(slot),
             DisplaySlotHelp + u32(slot),
             {DisplaySlotVal + u32(slot), DisplaySlotVal + u32(slot)},
             Kind::Select});
    }

    // Controls (11 settings) and Key Bindings (30 KB+M or 17 Gamepad bindings) share the 11-slot
    // ControlsLayout row pool cleanly (only one page can be open at a time).
    for (int slot = 0; slot < ControlsSlotCount; ++slot) {
        controls_rows.push_back(
            {Field(FirstSlot + slot),
             ControlsSlotName + u32(slot),
             ControlsSlotHelp + u32(slot),
             {ControlsSlotVal + u32(slot), ControlsSlotVal + u32(slot)},
             Kind::Select});
    }

    // Native System -> Environment -> Sound: Audio Output row inserted right below Voice (`Item_5_0`).
    env_audio_rows.push_back(
        {AudioModeField,
         AddText("Audio Output", "Режим звука"),
         AddText("Stereo (speakers), Headphones (7.1 binaural HRTF), or Surround (7.1 / Spatial) — live",
                 "Стерео, Наушники (7.1 HRTF 3D-звук) или Объёмный (7.1 / Spatial) — сразу"),
         {AddText("Stereo", "Стерео"),
          AddText("Headphones (7.1 HRTF)", "Наушники (7.1 HRTF)"),
          AddText("Surround (7.1)", "Объёмный (7.1)")},
         Kind::Select});
}

// ---- The game's structures, as its own code builds them. ----
constexpr std::size_t TextSize = 0x40;     // text entry (MakeText): text pointer, string, flag
constexpr std::size_t ValueSize = 0x48;    // {u32 value; text}
constexpr std::size_t ListSize = 0x920;    // 32 values + count at +0x908 (+ alignment slack)
constexpr std::size_t PairListSize = 0xb0; // 2 values + count at +0x98 (+ alignment slack)
constexpr std::size_t ListCountOffset = 0x908, PairCountOffset = 0x98;
constexpr std::size_t FunctionSize = 0x28; // std::function: 32-byte buffer, __f_ at +0x20

/// Destroys a std::function the way the game's code does (its __f_ at +0x20).
void DestroyFunction(u8* f) {
    void* impl = *reinterpret_cast<void**>(f + 0x20);
    if (!impl) {
        return;
    }
    using Destroy = void (PS4_SYSV_ABI*)(void*, int);
    Destroy destroy = (*reinterpret_cast<Destroy**>(impl))[4];
    destroy(impl, impl != f);
    *reinterpret_cast<void**>(f + 0x20) = nullptr;
}

/// Frees a text entry's string the way the game's code does (heap buffer once capacity >= 8).
void DestroyText(u8* text) {
    if (*reinterpret_cast<u64*>(text + 0x28) >= 8) {
        void* allocator = *reinterpret_cast<void**>(text + 0x30);
        using Free = void (PS4_SYSV_ABI*)(void*, void*);
        (*reinterpret_cast<Free**>(allocator))[0x70 / 8](allocator, *reinterpret_cast<void**>(text + 0x10));
    }
    *reinterpret_cast<u64*>(text + 0x28) = 7;
    *reinterpret_cast<u64*>(text + 0x20) = 0;
    *reinterpret_cast<char16_t*>(text + 0x10) = 0;
}
void DestroyTexts(u8* pair) {
    DestroyText(pair);
    DestroyText(pair + TextSize);
}
/// A value list's entries (count at `count_offset`), after the row has copied them.
void DestroyValues(u8* list, std::size_t count_offset) {
    const u64 count = *reinterpret_cast<u64*>(list + count_offset);
    for (u64 i = 0; i < count; ++i) {
        DestroyText(list + i * ValueSize + 8);
    }
}

void MakeTexts(u8* pair, u32 name, u32 help) {
    using Make = void* (PS4_SYSV_ABI*)(void*, u32, u32);
    Game<Make>(MakeText)(pair, TextName, name);
    Game<Make>(MakeText)(pair + TextSize, TextHelp, help);
}

/// Upscalers this GPU and build can run (known once the device exists, before any menu).
bool UpscalerAvailable(int i) {
    const auto& s = BbSettings::Get();
    return i == BbSettings::UpscalerFsr4     ? s.fsr4_supported.load()
           : i == BbSettings::UpscalerFsr411 ? s.fsr411_supported.load()
           : i == BbSettings::UpscalerDlss   ? s.dlss_supported.load()
                                             : true;
}

/// Another aspect ratio chosen on the page: the resolution row gets that aspect ratio's outputs
/// as its values (as many; the texts are looked up in the port's buffers, RefreshOutputs, when the
/// row shows them) and keeps the chosen height.
void RefreshOutputRow(u8* row) {
    const int aspect = std::clamp(values[Aspect], 0, BbSettings::AspectCount - 1);
    if (aspect == output_row_aspect) return;
    const BbSettings::OutputSize shown = MenuOutput(output_row_aspect, values[OutputRes]);
    output_row_aspect = aspect;
    menu_outputs = BbSettings::Outputs(aspect);
    RefreshOutputs(aspect);
    u8* items = row + RowValues;
    items += (0 - reinterpret_cast<std::uintptr_t>(items)) & 7;
    u64& count = *reinterpret_cast<u64*>(row + RowCount);
    // More values: copies of the first (its text an empty in-place string, see SelectRow) with
    // their own value and text.
    const u64 want = u64(menu_outputs.count);
    const bool in_place = *reinterpret_cast<u64*>(items + 0x30) < 8;
    if (count > 0 && want <= 32 && (want <= count || in_place)) {
        for (u64 i = count; i < want; ++i) {
            std::memcpy(items + i * ValueSize, items, ValueSize);
        }
        for (u64 i = 0; i < want; ++i) {
            *reinterpret_cast<u32*>(items + i * ValueSize) = u32(i);
            *reinterpret_cast<const char16_t**>(items + i * ValueSize + 8) = TextOf(OutputTexts + u32(i));
        }
        count = want;
        Game<void (PS4_SYSV_ABI*)(void*, u32)>(ListSetCount)(row + RowList, u32(want));
    }
    const int value = MenuOutputIndex(aspect, BbSettings::NearestOutput(aspect, shown));
    values[OutputRes] = value;
    default_values[OutputRes] = MenuOutputIndex(aspect, BbSettings::NearestOutput(aspect, BbSettings::OutputDefault));
    *reinterpret_cast<int*>(row + RowDefault) = default_values[OutputRes];
    Game<int (PS4_SYSV_ABI*)(void*, u32)>(ListSelect)(row + RowList, u32(value));
    Game<void (PS4_SYSV_ABI*)(void*)>(ListShow)(row + RowList);
    Game<void (PS4_SYSV_ABI*)(void*)>(RowShowValue)(row);
    Game<void (PS4_SYSV_ABI*)(void*)>(ListDraw)(row + RowList);
}

void AddRows(void* page, const std::vector<Row>& rows) {
    using Push = void (PS4_SYSV_ABI*)(void*, void*);
    using AddRow = void (PS4_SYSV_ABI*)(void*, void*, int*, void*, const int*);
    using Make = void* (PS4_SYSV_ABI*)(void*, u32, u32);
    for (const Row& row : rows) {
        alignas(16) u8 pair[2 * TextSize] = {};
        MakeTexts(pair, row.name, row.help);
        if (row.kind == Kind::Slider) {
            using Slider = void (PS4_SYSV_ABI*)(void*, void*, u8*, const u8*);
            Game<Slider>(SliderRow)(page, pair, &bytes[row.field], &default_bytes[row.field]);
            DestroyTexts(pair);
            continue;
        }
        if (row.kind == Kind::Toggle) {
            using PairRowFn = void (PS4_SYSV_ABI*)(void*, void*, u8*, void*, const u8*);
            u8* two = static_cast<u8*>(::operator new(PairListSize, std::align_val_t{16}));
            std::memset(two, 0, PairListSize);
            for (std::size_t i = 0; i < 2; ++i) {
                alignas(16) u8 value[ValueSize] = {};
                value[0] = u8(i);
                Game<Make>(MakeText)(value + 8, TextName, row.choices[i]);
                Game<Push>(PairPush)(two, value);
                DestroyText(value + 8);
            }
            Game<PairRowFn>(PairRow)(page, pair, &bytes[row.field], two, &default_bytes[row.field]);
            DestroyValues(two, PairCountOffset);
            ::operator delete(two, std::align_val_t{16});
            DestroyTexts(pair);
            continue;
        }
        u8* list = static_cast<u8*>(::operator new(ListSize, std::align_val_t{16}));
        std::memset(list, 0, ListSize);
        // The resolution row: as many as the aspect ratio has (its texts are rewritten).
        const std::size_t count =
            row.field == OutputRes ? std::size_t(menu_outputs.count) : row.choices.size();
        for (std::size_t i = 0; i < count; ++i) {
            if (row.field == Upscaler && !UpscalerAvailable(int(i))) {
                continue; // the list's values are the upscaler numbers, not positions
            }
            alignas(16) u8 value[ValueSize] = {};
            *reinterpret_cast<u32*>(value) = u32(i);
            Game<Make>(MakeText)(value + 8, TextName, row.choices[i]);
            Game<Push>(ListPush)(list, value);
            DestroyText(value + 8);
        }
        Game<AddRow>(row.kind == Kind::Select ? SelectRow : ListRow)(page, pair, &values[row.field], list,
                                                                    &default_values[row.field]);
        DestroyValues(list, ListCountOffset);
        ::operator delete(list, std::align_val_t{16});
        DestroyTexts(pair);
    }
}

std::atomic<int> building_page{-1}; // while the game builds one of our pages (its menu thread)
void InitDisplayOrGraphicsPage(void* page, bool is_graphics);
void InitEffectsPage(void* page);
void InitKeyBindingsPage(void* page);

// Called by the game's menu code (guest threads, System V ABI like the game), one set per page.
template <int P>
void PS4_SYSV_ABI Rows(void* page, void*) {
    if constexpr (P == 0) {
        InitDisplayOrGraphicsPage(page, false);
    } else if constexpr (P == 1) {
        InitEffectsPage(page);
    } else if constexpr (P == 2) {
        InitKeyBindingsPage(page);
    } else if constexpr (P == 3) {
        InitDisplayOrGraphicsPage(page, true);
    } else {
        LoadValues();
        AddRows(page, pages[P].rows);
    }
}
template <int P>
void* PS4_SYSV_ABI Content(void* a, void* b) {
    using Open = void* (PS4_SYSV_ABI*)(void*, void*, const char*, void*, u64, u64);
    void* page = Game<Open>(OpenPage)(a, b, Game<const char*>(pages[P].layout->name),
                                      reinterpret_cast<void*>(&Rows<P>), 0, 0);
    building_page = -1; // the layout's texts were looked up
    return page;
}
void* Factory(void* out, void* arg, void* content, int page) {
    using Create = void* (PS4_SYSV_ABI*)(void*, void*, void*);
    alignas(16) u8 function[FunctionSize] = {};
    *reinterpret_cast<u64*>(function) = image_base + ContentVtable;
    *reinterpret_cast<void**>(function + 8) = content;
    *reinterpret_cast<void**>(function + 0x20) = function;
    // The page is built later (the game's menu task): its layout title is looked up right before
    // the content function runs, which takes the override back.
    building_page = page;
    Game<Create>(CreatePage)(out, arg, function);
    DestroyFunction(function);
    return out;
}
template <int P>
void* PS4_SYSV_ABI PageFactory(void* out, void* arg) {
    return Factory(out, arg, reinterpret_cast<void*>(&Content<P>), P);
}
constexpr std::size_t MaxPages = 6;
void* const factories[MaxPages] = {
    reinterpret_cast<void*>(&PageFactory<0>), reinterpret_cast<void*>(&PageFactory<1>),
    reinterpret_cast<void*>(&PageFactory<2>), reinterpret_cast<void*>(&PageFactory<3>),
    reinterpret_cast<void*>(&PageFactory<4>), reinterpret_cast<void*>(&PageFactory<5>)};

long long NowSteadyMs();

// ---- Yharnam Together Multiplayer & Map entries (shown only when bbcoop_active()) ----
// Native FromSoftware MenuStep ABI (verified from eboot.bin 0x1c1bc10 SequenceStep::Tick,
// 0x1beee20 BranchWrapper::Tick, 0x1be9380 CommandList::BuildStep, 0x1b4c9a0 AddTitleMenuItem):
//   +0x00: vtable { DestroyAndFree, Dtor, DeletingDtor, Tick(self, ctx) -> StepResult }
//   +0x08: intrusive atomic int32 refcount (decremented by caller; 1 -> 0 invokes vtable[0])
// Low 32-bit StepResult values checked by SequenceStep::Tick (cmp ebx, 2) & BranchWrapper::Tick:
//   0 / 1 (< 2): Running (still active; caller keeps ticking every frame)
//   2     (== 2): Succeeded (advances SequenceStep; BranchWrapper sets cond=1 -> for
//                 AddTitleMenuItem bit0=1, sets [cmd_ctx+0x1c0]=2 and exits TitleMenuState
//                 -> TitleState2_A 0x195cb70 -> State 6 TitleLoadState)
//   3     (>= 3): Cancelled/Back (aborts SequenceStep; BranchWrapper sets cond=0 -> for
//                 AddTitleMenuItem bit0=1 with result_code=0, runs ShowCommandList(cmd_ctx, 1)
//                 to slide the parent Title Menu back in cleanly)
constexpr u64 MenuStepRunning = 1ULL;
constexpr u64 MenuStepSucceeded = 2ULL;
constexpr u64 MenuStepCancelled = 3ULL;

// Captured TitleMenu Continue factory functor {vtable=0x533bcf0, title_ctx=r14} so Title-Screen
// Multiplayer can directly invoke Bloodborne's native Continue save loader (0x1b481d0) for any
// chosen character slot (0..9) without returning to the Title Menu or showing a second menu.
struct CapturedContinueFunctor {
    void* vtable = nullptr;
    void* title_ctx = nullptr;
};
CapturedContinueFunctor g_continue_functor{};
std::atomic<bool> g_native_mp_title_active{false};
std::atomic<int> g_pending_title_launch_slot{-1};
std::atomic<bool> g_pending_title_create_char{false};
std::atomic<bool> g_title_char_create_active{false};
// Root Title Menu step tracking (vtable 0x5345ee0, returned in *out by BindCommandList at
// TitleMenuBindRet 0x1b4adb8) so direct launch works from ANY entry point on the Title Screen
// (Title -> Multiplayer, F2 shortcut, or background Ready-guest auto-launch).
std::atomic<void*> g_title_menu_step{nullptr};
std::atomic<long long> g_title_menu_step_alive_ms{0};
void* g_direct_continue_child = nullptr;    // driven strictly on the game menu thread inside TitleMenuStepTickHook
void* g_direct_char_create_child = nullptr; // F2-path native ChrMakeTop child step

void FinishCoopCharCreate(u32 code) {
    g_title_char_create_active.store(false, std::memory_order_release);
    if (image_base != 0) {
        // Clear TitleResult so TitleState2_A (0x195cb74) never transitions to State 5
        // ("Good, all signed and sealed..." Clinic transfusion intro).
        *Game<u32*>(TitleResultGlobal) = 0;
        *Game<u32*>(TitleMovieStateGlobal) = 0;
        if (code == MenuStepSucceeded) {
            // Native Finalize (0x1b3e5e0) faded Title BGM out expecting State 5; restore it
            // identically to Bloodborne's Cancel branch (0x1b3e347).
            if (void* sound_man = *Game<void**>(SoundManGlobal)) {
                Game<void (PS4_SYSV_ABI*)(void*, u32)>(PlayTitleBgmFn)(sound_man, 0xa);
            }
        }
    }
    if (code == MenuStepSucceeded) {
        int new_slot = -1;
        std::vector<BbGameMenu::SaveSlotInfo> slots;
        BbGameMenu::ReadSaveSlots(slots, new_slot);
        BbGrimoireLobby::OnCharacterCreated(new_slot);
        std::printf("Game menu: standalone ChrMakeTop saved slot %d -> returning to Multiplayer menu\n",
                    new_slot);
    } else {
        std::printf("Game menu: standalone ChrMakeTop cancelled (code=%u) -> returning to Multiplayer menu\n",
                    code);
    }
    std::fflush(stdout);
    bbcoop_team_menu(2);
}

void ReleaseMenuStep(void* child) {
    if (!child) return;
    auto* refs = reinterpret_cast<std::atomic<std::int32_t>*>(static_cast<u8*>(child) + 8);
    if (refs->fetch_sub(1, std::memory_order_acq_rel) == 1) {
        auto* vt = *reinterpret_cast<void* const* const*>(child);
        using DestroyFn = void (PS4_SYSV_ABI*)(void*);
        reinterpret_cast<DestroyFn>(vt[0])(child);
    }
}

struct NativeMultiplayerStep {
    const void* const* vtable;
    std::atomic<std::int32_t> refs{1};
    void* cmd_ctx = nullptr;           // exact r13 (arg - 0x48, verified at eboot.bin 0x1b6ee2f)
    void* continue_child = nullptr;    // native Continue step spawned on direct Title-Screen launch
    void* char_create_child = nullptr; // native NewGame/ChrMakeTop step spawned for Create Character
    bool from_title = false;
    bool opened = false;
    long long close_wait_start_ms = 0;
    explicit NativeMultiplayerStep(const void* const* vt, void* ctx, bool title)
        : vtable(vt), cmd_ctx(ctx), from_title(title) {}
};

void PS4_SYSV_ABI NativeMultiplayerStepDestroy(void* self) {
    auto* step = static_cast<NativeMultiplayerStep*>(self);
    if (step->from_title) {
        g_native_mp_title_active.store(false, std::memory_order_release);
    }
    if (step->char_create_child) {
        g_title_char_create_active.store(false, std::memory_order_release);
        ReleaseMenuStep(step->char_create_child);
        step->char_create_child = nullptr;
    }
    if (step->continue_child) {
        ReleaseMenuStep(step->continue_child);
        step->continue_child = nullptr;
    }
    delete step;
}
void PS4_SYSV_ABI NativeMultiplayerStepDtor(void*) {}
u64 PS4_SYSV_ABI NativeMultiplayerStepTick(void* self, void* ctx) {
    auto* step = static_cast<NativeMultiplayerStep*>(self);
    // Drive standalone Character Creation (ChrMakeTop) until it finishes saving (code=2) or
    // cancels (code=3), then intercept BEFORE State 5 and return straight to Multiplayer!
    if (step->char_create_child) {
        auto* vt = *reinterpret_cast<void* const* const*>(step->char_create_child);
        using TickFn = u64 (PS4_SYSV_ABI*)(void*, void*);
        const u64 res = reinterpret_cast<TickFn>(vt[3])(step->char_create_child, ctx);
        const u32 code = static_cast<u32>(res & 0xFFFFFFFFULL);
        if (code >= MenuStepSucceeded) {
            ReleaseMenuStep(step->char_create_child);
            step->char_create_child = nullptr;
            FinishCoopCharCreate(code);
        }
        return MenuStepRunning;
    }
    // If we already handed off to Bloodborne's native Continue step, tick it cleanly until its
    // low 32-bit StepResult reaches >= 2 (0/1 mean async PS4 save read is still running!).
    if (step->continue_child) {
        auto* vt = *reinterpret_cast<void* const* const*>(step->continue_child);
        using TickFn = u64 (PS4_SYSV_ABI*)(void*, void*);
        const u64 res = reinterpret_cast<TickFn>(vt[3])(step->continue_child, ctx);
        const u32 code = static_cast<u32>(res & 0xFFFFFFFFULL);
        if (code >= MenuStepSucceeded) {
            ReleaseMenuStep(step->continue_child);
            step->continue_child = nullptr;
            if (step->from_title) {
                g_native_mp_title_active.store(false, std::memory_order_release);
            }
            if (code == MenuStepSucceeded) {
                std::printf("Game menu: native Continue completed (code=2) -> entering TitleLoadState\n");
                std::fflush(stdout);
                return MenuStepSucceeded; // Exits TitleMenu -> TitleState2_A -> State 6!
            }
            std::printf("Game menu: native Continue aborted (code=%u) -> returning to Title Menu\n",
                        code);
            std::fflush(stdout);
            return MenuStepCancelled; // Slides parent Title Menu back in cleanly
        }
        return MenuStepRunning;
    }
    if (!step->opened) {
        step->opened = true;
        if (step->from_title) {
            g_pending_title_launch_slot.store(-1, std::memory_order_relaxed);
            g_pending_title_create_char.store(false, std::memory_order_relaxed);
            g_native_mp_title_active.store(true, std::memory_order_release);
        }
        bbcoop_team_menu(2);
        return MenuStepRunning;
    }
    if (bbcoop_team_screen() != 0) {
        step->close_wait_start_ms = 0;
        return MenuStepRunning; // Running while Grimoire is open
    }
    // Wait until the Grimoire slide-up + fade-out finishes before returning (or launching
    // Continue / ChrMakeTop) so there is zero 50/50 visual overlap or flicker. Cap at 350 ms.
    if (BbGrimoireLobby::IsAnimatingOut()) {
        const long long now_ms = NowSteadyMs();
        if (step->close_wait_start_ms == 0) {
            step->close_wait_start_ms = now_ms;
        }
        if (now_ms - step->close_wait_start_ms < 350) {
            return MenuStepRunning;
        }
    }
    // Check if the user triggered Create New Character or direct launch right from Title-Screen
    // Multiplayer!
    if (step->from_title) {
        if (g_pending_title_create_char.exchange(false, std::memory_order_acq_rel)) {
            if (g_continue_functor.title_ctx && step->cmd_ctx) {
                g_title_char_create_active.store(true, std::memory_order_release);
                using NewGameBuildFn = void*(PS4_SYSV_ABI*)(void*, void*, void*);
                void* child = nullptr;
                Game<NewGameBuildFn>(NewGameStepBuildFn)(&child, g_continue_functor.title_ctx,
                                                         static_cast<u8*>(step->cmd_ctx) + 0x48);
                if (child) {
                    step->char_create_child = child;
                    std::printf("Game menu: Title Multiplayer -> native ChrMakeTop (skip intro movie)\n");
                    std::fflush(stdout);
                    return MenuStepRunning;
                }
                g_title_char_create_active.store(false, std::memory_order_release);
            }
            bbcoop_team_menu(2);
            return MenuStepRunning;
        }
        const int launch_slot = g_pending_title_launch_slot.exchange(-1, std::memory_order_acq_rel);
        if (launch_slot >= 0 && launch_slot < 10 && g_continue_functor.vtable &&
            g_continue_functor.title_ctx && step->cmd_ctx &&
            BbGameMenu::SetSelectedSaveSlot(launch_slot)) {
            using ContinueBuildFn = void*(PS4_SYSV_ABI*)(void*, void*, void*);
            void* child = nullptr;
            Game<ContinueBuildFn>(ContinueStepBuildFn)(&child, &g_continue_functor, step->cmd_ctx);
            if (child) {
                step->continue_child = child;
                std::printf("Game menu: direct Title Multiplayer launch -> native Continue slot %d\n",
                            launch_slot);
                std::fflush(stdout);
                return MenuStepRunning; // Next tick runs Bloodborne's native Continue save loader
            }
        }
        g_native_mp_title_active.store(false, std::memory_order_release);
        return MenuStepCancelled; // Back -> CommandList (bit0=1) slides Title Menu back in
    }
    return MenuStepSucceeded; // Done -> System CommandList (bit0=0) slides System menu back in
}

const void* const kNativeMultiplayerStepVtable[4] = {
    reinterpret_cast<const void*>(&NativeMultiplayerStepDestroy),
    reinterpret_cast<const void*>(&NativeMultiplayerStepDtor),
    reinterpret_cast<const void*>(&NativeMultiplayerStepDestroy),
    reinterpret_cast<const void*>(&NativeMultiplayerStepTick),
};

template <bool FromTitle>
void* PS4_SYSV_ABI CoopTeamPageFactoryImpl(void* out, void* arg) {
    // Note: CommandList::BuildStep (0x1be9380) invokes item factories both on cursor hover
    // (edx=0) and twice per click (true/false branches). Keep the factory completely silent and
    // side-effect free; NativeMultiplayerStepTick opens the screen once actually ticked.
    void* cmd_ctx = arg ? (static_cast<u8*>(arg) - 0x48) : nullptr;
    auto* step = new NativeMultiplayerStep(kNativeMultiplayerStepVtable, cmd_ctx, FromTitle);
    *static_cast<void**>(out) = step;
    return out;
}

int coop_map_value = 0;
const int coop_page_default = 0;

void PS4_SYSV_ABI CoopMapRows(void* page, void*) {
    using Push = void (PS4_SYSV_ABI*)(void*, void*);
    using AddRow = void (PS4_SYSV_ABI*)(void*, void*, int*, void*, const int*);
    using Make = void* (PS4_SYSV_ABI*)(void*, u32, u32);
    alignas(16) u8 pair[2 * TextSize] = {};
    MakeTexts(pair, map_row_name, map_row_help);
    auto* list = static_cast<u8*>(::operator new(ListSize, std::align_val_t{16}));
    std::memset(list, 0, ListSize);
    alignas(16) u8 value[ValueSize] = {};
    Game<Make>(MakeText)(value + 8, TextName, team_row_value);
    Game<Push>(ListPush)(list, value);
    DestroyText(value + 8);
    coop_map_value = 0;
    Game<AddRow>(ListRow)(page, pair, &coop_map_value, list, &coop_page_default);
    DestroyValues(list, ListCountOffset);
    ::operator delete(list, std::align_val_t{16});
    DestroyTexts(pair);
    bbcoop_map_menu(1);
}
void* PS4_SYSV_ABI CoopMapContent(void* a, void* b) {
    using Open = void* (PS4_SYSV_ABI*)(void*, void*, const char*, void*, u64, u64);
    building_page = -1;
    return Game<Open>(OpenPage)(a, b, Game<const char*>(ControlsLayout.name),
                                reinterpret_cast<void*>(&CoopMapRows), 0, 0);
}
void* PS4_SYSV_ABI CoopMapPageFactory(void* out, void* arg) {
    return Factory(out, arg, reinterpret_cast<void*>(&CoopMapContent), -1);
}

const char16_t* SignInDialogText() {
    BbGameMenu::SignInWords words;
    if (!BbGameMenu::SignInNotice(words, true)) {
        return nullptr;
    }
    const std::string text = words.what + "\n" + words.check;
    static std::mutex made_mutex;
    static std::map<std::string, std::u16string> made;
    std::scoped_lock lock{made_mutex};
    auto [it, added] = made.try_emplace(text);
    if (added) {
        it->second = Utf16(text.c_str());
        std::printf("Game menu: co-op sign-in notice: %s | %s\n", words.what.c_str(),
                    words.check.c_str());
        std::fflush(stdout);
    }
    return it->second.c_str();
}

// ---- Unified System -> Controls Window (Keybinds + Mouse + Camera/Controller) ----
enum class CapturePhase { WaitInitialRelease, WaitPressAndRelease, WaitEscapeRelease };
std::atomic<int> capturing_action{-1};
std::atomic<int> captured_wheel{0};
int capturing_slot = -1;
bool capturing_alt = false;    ///< false: Primary Key/Button 1, true: Alt Key/Button 2
bool capturing_is_pad = false; ///< true when capturing a gamepad button/trigger (pad.*)
long long capture_started_ms = 0;
CapturePhase capture_phase = CapturePhase::WaitInitialRelease;
std::vector<std::string> captured_tokens;
std::string last_capture_preview;
std::atomic<long long> capture_cooldown_ms{0};
std::atomic<long long> last_capture_step_ms{0};

u8* active_controls_page = nullptr;
std::atomic<bool> in_controls_page{false};
u8* active_game_settings = nullptr;
u8* slot_rows[ControlsSlotCount] = {};
int controls_scroll = 0;
bool controls_wrapped_from_top = false;

u8* active_display_page = nullptr;
u8* display_slot_rows[DisplaySlotCount] = {};
int display_scroll = 0;
bool display_wrapped_from_top = false;

u8* active_effects_page = nullptr;
u8* effects_slot_rows[EffectsSlotCount] = {};
int effects_scroll = 0;
bool effects_wrapped_from_top = false;

void ClearActiveCustomPages() {
    active_controls_page = nullptr;
    active_controls_is_keybinds = false;
    active_display_page = nullptr;
    active_display_is_graphics = false;
    active_effects_page = nullptr;
    in_controls_page.store(false, std::memory_order_relaxed);
    BbPrompts::SetControlsGuideActive(false);
    for (int i = 0; i < ControlsSlotCount; ++i) {
        slot_rows[i] = nullptr;
    }
    for (int i = 0; i < DisplaySlotCount; ++i) {
        display_slot_rows[i] = nullptr;
    }
    for (int i = 0; i < EffectsSlotCount; ++i) {
        effects_slot_rows[i] = nullptr;
    }
}

bool ValidateActivePageRows(u8* page, int slot_count, const int* first_val_ptr, u8** rows) {
    if (!page) {
        return false;
    }
    u8* const rows_begin = *reinterpret_cast<u8**>(page + 0xe58);
    u8* const rows_end = *reinterpret_cast<u8**>(page + 0xe60);
    if (!rows_begin || !rows_end || (rows_end - rows_begin) < slot_count * 0x90) {
        return false;
    }
    for (int slot = 0; slot < slot_count; ++slot) {
        u8* const widget = *reinterpret_cast<u8**>(rows_begin + slot * 0x90 + 0x80);
        if (!widget) {
            return false;
        }
        const int* const val_ptr = *reinterpret_cast<const int* const*>(widget + RowValue);
        if (val_ptr != (first_val_ptr + slot)) {
            return false;
        }
        rows[slot] = widget;
    }
    return true;
}

int GetSelectedPageRow(u8* page) {
    if (!page) return 0;
    int sel = *reinterpret_cast<int*>(page + 0xae8);
    if (sel < 0) sel = *reinterpret_cast<int*>(page + 0xae4);
    return sel;
}

int GetSelectedControlsRow() {
    return GetSelectedPageRow(active_controls_page);
}

int GetSelectedDisplayRow() {
    return GetSelectedPageRow(active_display_page);
}

int GetSelectedEffectsRow() {
    return GetSelectedPageRow(active_effects_page);
}

long long NowSteadyMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool IsModifierToken(const std::string& tok) {
    return tok == "Left Shift" || tok == "Right Shift" || tok == "Left Ctrl" ||
           tok == "Right Ctrl" || tok == "Left Alt" || tok == "Right Alt";
}

void SplitBinding(const std::string& raw, std::string& primary, std::string& alt) {
    const std::size_t comma = raw.find(',');
    if (comma == std::string::npos) {
        primary = raw;
        alt.clear();
    } else {
        primary = raw.substr(0, comma);
        alt = raw.substr(comma + 1);
    }
}

std::string JoinBinding(const std::string& primary, const std::string& alt) {
    if (primary.empty()) return alt;
    if (alt.empty() || alt == primary) return primary;
    return primary + "," + alt;
}

std::vector<std::string> CollectDownTokens(bool* escape_down) {
    std::vector<std::string> out;
    if (escape_down) *escape_down = false;
    if (!SDL_WasInit(SDL_INIT_VIDEO)) return out;
    int num_keys = 0;
    const bool* keys = SDL_GetKeyboardState(&num_keys);
    if (keys) {
        if (num_keys > SDL_SCANCODE_ESCAPE && keys[SDL_SCANCODE_ESCAPE]) {
            if (escape_down) *escape_down = true;
        }
        for (int sc = 4; sc < std::min(num_keys, int(SDL_SCANCODE_COUNT)); ++sc) {
            if (sc == SDL_SCANCODE_ESCAPE || sc == SDL_SCANCODE_LGUI || sc == SDL_SCANCODE_RGUI ||
                !keys[sc]) continue;
            const char* raw_name = SDL_GetScancodeName(SDL_Scancode(sc));
            if (!raw_name || !*raw_name) continue;
            std::string name = raw_name;
            if (name == "Return") name = "Enter";
            out.push_back(std::move(name));
        }
    }
    const SDL_MouseButtonFlags mb = SDL_GetMouseState(nullptr, nullptr);
    if (mb & SDL_BUTTON_LMASK) out.emplace_back("Mouse Left");
    if (mb & SDL_BUTTON_RMASK) out.emplace_back("Mouse Right");
    if (mb & SDL_BUTTON_MMASK) out.emplace_back("Mouse Middle");
    if (mb & SDL_BUTTON_X1MASK) out.emplace_back("Mouse 4");
    if (mb & SDL_BUTTON_X2MASK) out.emplace_back("Mouse 5");
    return out;
}

std::vector<std::string> CollectDownGamepadTokens(bool* cancel_down, bool* delete_down,
                                                  bool* any_pad_connected = nullptr) {
    std::vector<std::string> out;
    if (cancel_down) *cancel_down = false;
    if (delete_down) *delete_down = false;
    if (any_pad_connected) *any_pad_connected = false;
    if (SDL_WasInit(SDL_INIT_VIDEO)) {
        int num_keys = 0;
        const bool* keys = SDL_GetKeyboardState(&num_keys);
        if (keys) {
            if (num_keys > SDL_SCANCODE_ESCAPE && keys[SDL_SCANCODE_ESCAPE]) {
                if (cancel_down) *cancel_down = true;
            }
            if (num_keys > SDL_SCANCODE_DELETE && keys[SDL_SCANCODE_DELETE]) {
                if (delete_down) *delete_down = true;
            }
        }
        const SDL_MouseButtonFlags mb = SDL_GetMouseState(nullptr, nullptr);
        if (mb & SDL_BUTTON_RMASK) {
            if (cancel_down) *cancel_down = true;
        }
    }
    if (!SDL_WasInit(SDL_INIT_GAMEPAD)) {
        return out;
    }
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    if (!ids || count <= 0) {
        if (ids) SDL_free(ids);
        return out;
    }
    if (any_pad_connected) *any_pad_connected = true;
    for (int i = 0; i < count; ++i) {
        SDL_Gamepad* g = SDL_GetGamepadFromID(ids[i]);
        if (!g) {
            continue;
        }
        for (int b = 0; b < int(SDL_GAMEPAD_BUTTON_COUNT); ++b) {
            const auto btn = SDL_GamepadButton(b);
            if (!SDL_GetGamepadButton(g, btn)) {
                continue;
            }
            if (btn == SDL_GAMEPAD_BUTTON_GUIDE) {
                if (cancel_down) *cancel_down = true;
                continue;
            }
            const char* name = SDL_GetGamepadStringForButton(btn);
            if (name && *name &&
                std::find(out.begin(), out.end(), name) == out.end()) {
                out.emplace_back(name);
            }
        }
        if (SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > 16000 &&
            std::find(out.begin(), out.end(), "lefttrigger") == out.end()) {
            out.emplace_back("lefttrigger");
        }
        if (SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > 16000 &&
            std::find(out.begin(), out.end(), "righttrigger") == out.end()) {
            out.emplace_back("righttrigger");
        }
    }
    SDL_free(ids);
    return out;
}

void PlayMenuClickSound() {
    if (*reinterpret_cast<int*>(image_base + 0x557fc64) <= 0) {
        *reinterpret_cast<u64*>(image_base + 0x557fc60) = 0x3e8;
        *reinterpret_cast<u64*>(image_base + 0x557fc68) = image_base + 0x4933d56;
    }
}

void PlayMenuSliderSound() {
    if (*reinterpret_cast<int*>(image_base + 0x557fc64) <= 0) {
        *reinterpret_cast<u64*>(image_base + 0x557fc60) = 0x190;
        *reinterpret_cast<u64*>(image_base + 0x557fc68) = image_base + 0x493387b;
    }
}

void PlayMenuStepSound() {
    if (*reinterpret_cast<int*>(image_base + 0x557fc64) <= 0) {
        *reinterpret_cast<u64*>(image_base + 0x557fc60) = 0x0;
        *reinterpret_cast<u64*>(image_base + 0x557fc68) = image_base + 0x49344e4;
    }
}

int CurrentMouseSpeedStep() {
    const float sens = BbSettings::Get().mouse_sensitivity.load(std::memory_order_relaxed);
    int best = 0;
    float best_diff = std::fabs(sens - MouseSensTable[0]);
    for (int i = 1; i < MouseSensSteps; ++i) {
        const float diff = std::fabs(sens - MouseSensTable[i]);
        if (diff < best_diff) {
            best_diff = diff;
            best = i;
        }
    }
    return best;
}

void SetMouseSpeedStep(int step) {
    auto& s = BbSettings::Get();
    step = std::clamp(step, 0, MouseSensSteps - 1);
    s.mouse_look = true;
    s.mouse_sensitivity = MouseSensTable[step];
    BbSettings::Save();
}

void RefreshSlotTexts(int slot) {
    const ControlsRowDesc desc = ResolveControlsItem(controls_scroll + slot);
    const u32 name_id = ControlsSlotName + u32(slot);
    const u32 help_id = ControlsSlotHelp + u32(slot);
    const u32 val_id = ControlsSlotVal + u32(slot);

    if (desc.kind == ControlsRowKind::ControlType) {
        SetDynamic(name_id, "Control Type", "Тип управления");
        SetDynamic(help_id,
                   "Input & HUD icons: Auto (last device), Keyboard & Mouse, or Gamepad (PS / Xbox)",
                   "Управление и иконки: Авто (последнее устройство), Клавиатура и мышь или Геймпад");
        const int mode = std::clamp(
            BbSettings::Get().control_type.load(std::memory_order_relaxed),
            0, BbSettings::ControlTypeCount - 1);
        const char* en = mode == BbSettings::ControlKeyboardMouse ? "Keyboard & Mouse"
                         : mode == BbSettings::ControlGamepadPS   ? "Gamepad (PlayStation)"
                         : mode == BbSettings::ControlGamepadXbox ? "Gamepad (Xbox)"
                                                                  : "Auto";
        const char* ru = mode == BbSettings::ControlKeyboardMouse ? "Клавиатура и мышь"
                         : mode == BbSettings::ControlGamepadPS   ? "Геймпад (PlayStation)"
                         : mode == BbSettings::ControlGamepadXbox ? "Геймпад (Xbox)"
                                                                  : "Авто";
        SetDynamic(val_id, en, ru);
        return;
    }

    if (desc.kind == ControlsRowKind::MenuMouseCursor) {
        SetDynamic(name_id, "Menu Mouse Cursor", "Курсор мыши в меню");
        SetDynamic(help_id,
                   "Auto: hide on gamepad until mouse moves. On: always show. Off: hide in game menus",
                   "Авто: скрывать на геймпаде. Вкл: всегда показывать. Выкл: скрыть в меню игры");
        const int mode = std::clamp(
            BbSettings::Get().menu_mouse_cursor.load(std::memory_order_relaxed),
            0, BbSettings::MenuCursorCount - 1);
        const char* en = mode == BbSettings::MenuCursorOn    ? "On"
                         : mode == BbSettings::MenuCursorOff ? "Off"
                                                             : "Auto";
        const char* ru = mode == BbSettings::MenuCursorOn    ? "Вкл"
                         : mode == BbSettings::MenuCursorOff ? "Выкл"
                                                             : "Авто";
        SetDynamic(val_id, en, ru);
        return;
    }

    if (desc.kind == ControlsRowKind::KeyBind) {
        const auto& def = BbSettings::GetKeyActionDef(desc.bind_idx);
        SetDynamic(name_id, def.name_en, def.name_ru);
        SetDynamic(help_id, def.help_en, def.help_ru);
        const std::string raw = BbSettings::GetKeyBinding(desc.bind_idx);
        const std::string en = BbSettings::FormatKeyBinding(raw, false);
        const std::string ru = BbSettings::FormatKeyBinding(raw, true);
        SetDynamic(val_id, en.c_str(), ru.c_str());
        return;
    }

    if (desc.kind == ControlsRowKind::PadBind) {
        const auto& def = BbSettings::GetPadActionDef(desc.bind_idx);
        SetDynamic(name_id, def.name_en, def.name_ru);
        SetDynamic(help_id, def.help_en, def.help_ru);
        const std::string raw = BbSettings::GetPadBinding(desc.bind_idx);
        const bool ps = ControlsPlayStationStyle();
        const std::string en = BbSettings::FormatPadBinding(raw, ps, false);
        const std::string ru = BbSettings::FormatPadBinding(raw, ps, true);
        SetDynamic(val_id, en.c_str(), ru.c_str());
        return;
    }

    if (desc.kind == ControlsRowKind::MouseSpeed) {
        SetDynamic(name_id, "Mouse Speed", "Чувствит. мыши");
        SetDynamic(help_id,
                   "Mouse camera sensitivity (Left/Right): 0 slow (0.2x), 5 default (1.0x), 10 fast (2.0x)",
                   "Чувствительность камеры мыши (Влево/Вправо): 0 медленно (0.2x), 5 обычная (1.0x), 10 быстрая (2.0x)");
        const int step = CurrentMouseSpeedStep();
        const std::string txt = fmt::format("{}", step);
        SetDynamic(val_id, txt.c_str(), txt.c_str());
        return;
    }

    if (desc.kind == ControlsRowKind::Vibration) {
        SetDynamic(name_id, "Controller Vibration", "Вибрация геймпада");
        SetDynamic(help_id,
                   "Controller vibration strength (Left/Right): 0 off, 10 strongest",
                   "Сила вибрации геймпада (Влево/Вправо): 0 выкл, 10 макс.");
        const int vib = active_game_settings ? std::clamp(int(active_game_settings[0x1]), 0, 10) : 10;
        const std::string txt = fmt::format("{}", vib);
        SetDynamic(val_id, txt.c_str(), txt.c_str());
        return;
    }

    if (desc.kind == ControlsRowKind::CameraSens) {
        SetDynamic(name_id, "Camera Sensitivity", "Скорость камеры");
        SetDynamic(help_id, "Gamepad & lock-on camera rotation speed (Left/Right: 0 .. 10)",
                   "Скорость вращения камеры (Влево/Вправо: 0 .. 10)");
        const int sens = active_game_settings ? std::clamp(int(active_game_settings[0x0]), 0, 10) : 5;
        const std::string txt = fmt::format("{}", sens);
        SetDynamic(val_id, txt.c_str(), txt.c_str());
        return;
    }

    if (desc.kind == ControlsRowKind::CameraFov) {
        SetDynamic(name_id, "Camera Field of View", "Угол обзора (FOV)");
        const int fov = std::clamp(BbSettings::Get().camera_fov.load(std::memory_order_relaxed),
                                   BbSettings::Values::CameraFovMin, BbSettings::Values::CameraFovMax);
        const auto out = BbSettings::CurrentOutput();
        const float aspect = (out.width > 0 && out.height > 0)
                                 ? (float(out.width) / float(out.height))
                                 : (16.0f / 9.0f);
        const int hfov = int(std::lround(BbCameraFollow::EffectiveHorizontalFovDegrees(float(fov), aspect)));
        const std::string en_help = fmt::format(
            "Vertical FOV: {} deg ({} deg horiz., default 45). Live; cutscenes & Monocular unaffected",
            fov, hfov);
        const std::string ru_help = fmt::format(
            "Вертикальный FOV: {} град. ({} гориз., станд. 45). На лету; катсцены и монокль не затронуты",
            fov, hfov);
        SetDynamic(help_id, en_help.c_str(), ru_help.c_str());
        const std::string txt = fmt::format("{}", fov);
        SetDynamic(val_id, txt.c_str(), txt.c_str());
        return;
    }

    if (desc.kind == ControlsRowKind::CameraDistance) {
        SetDynamic(name_id, "Camera Distance", "Дальность камеры");
        const int pct = std::clamp(BbSettings::Get().camera_distance.load(std::memory_order_relaxed),
                                   BbSettings::Values::CameraDistanceMin,
                                   BbSettings::Values::CameraDistanceMax);
        const std::string en_help = fmt::format(
            "Follow-camera arm distance: {}% (default 100%, range 25..250%). Zooms without wide-angle distortion",
            pct);
        const std::string ru_help = fmt::format(
            "Дистанция камеры: {}% (станд. 100%, диапазон 25..250%). Отдаляет без искажения линзы",
            pct);
        SetDynamic(help_id, en_help.c_str(), ru_help.c_str());
        const std::string txt = fmt::format("{}%", pct);
        SetDynamic(val_id, txt.c_str(), txt.c_str());
        return;
    }

    if (desc.kind == ControlsRowKind::CameraFollow) {
        SetDynamic(name_id, "Camera Follow Mode", "Следование камеры");
        SetDynamic(help_id,
                   "Camera follow: Original, Balanced (spring + sprint zoom), or Locked (1:1). Key: F4",
                   "Следование камеры: Оригинал, Баланс (пружина + спринт) или Жёсткая (1:1). Кл.: F4");
        const int mode = std::clamp(
            BbSettings::Get().camera_follow_mode.load(std::memory_order_relaxed),
            0, BbSettings::CameraFollowCount - 1);
        const char* en = mode == BbSettings::CameraFollowOriginal   ? "Original (PS4)"
                         : mode == BbSettings::CameraFollowBalanced ? "Balanced"
                                                                    : "Locked (Rigid 1:1)";
        const char* ru = mode == BbSettings::CameraFollowOriginal   ? "Оригинал (PS4)"
                         : mode == BbSettings::CameraFollowBalanced ? "Баланс"
                                                                    : "Жёсткая (1:1)";
        SetDynamic(val_id, en, ru);
        return;
    }

    if (desc.kind == ControlsRowKind::KbTurnSpeed) {
        SetDynamic(name_id, "Keyboard Turn Speed", "Скорость поворота WASD");
        SetDynamic(help_id,
                   "WASD turn curve: Snappy (instant), Balanced (smooth + 0 ms dodge/attack snap), or Smooth",
                   "Кривая поворота WASD: Резкая, Баланс (плавно + 0 мс снап на уклонении/атаке) или Плавная");
        const int mode = std::clamp(
            BbSettings::Get().kb_turn_mode.load(std::memory_order_relaxed),
            0, BbSettings::KbTurnCount - 1);
        const char* en = mode == BbSettings::KbTurnSnappy     ? "Snappy"
                         : mode == BbSettings::KbTurnBalanced ? "Balanced"
                                                              : "Smooth";
        const char* ru = mode == BbSettings::KbTurnSnappy     ? "Резкая"
                         : mode == BbSettings::KbTurnBalanced ? "Баланс"
                                                              : "Плавная";
        SetDynamic(val_id, en, ru);
        return;
    }

    if (desc.kind == ControlsRowKind::InstantSprint) {
        SetDynamic(name_id, "Instant Sprint", "Мгновенный бег");
        SetDynamic(help_id,
                   "Remove the 400 ms sprint hold delay (0 ms on keyboard Shift, 200 ms on gamepad Circle)",
                   "Убрать задержку 400 мс на старт бега (0 мс на Shift клавиатуры, 200 мс на Круге геймпада)");
        const bool on = BbSettings::Get().instant_sprint.load(std::memory_order_relaxed);
        SetDynamic(val_id, on ? "On" : "Off", on ? "Вкл" : "Выкл");
        return;
    }

    if (desc.kind == ControlsRowKind::CameraX) {
        SetDynamic(name_id, "Camera X-Axis", "Камера по оси X");
        SetDynamic(help_id, "Horizontal camera rotation direction (Left/Right to toggle)",
                   "Направление вращения камеры по горизонтали (Влево/Вправо)");
        const bool inv = active_game_settings && active_game_settings[0x9] == 0;
        SetDynamic(val_id, inv ? "Inverted" : "Normal", inv ? "Инверсия" : "Обычная");
    } else if (desc.kind == ControlsRowKind::CameraY) {
        SetDynamic(name_id, "Camera Y-Axis", "Камера по оси Y");
        SetDynamic(help_id, "Vertical camera rotation direction (Left/Right to toggle)",
                   "Направление вращения камеры по вертикали (Влево/Вправо)");
        const bool inv = active_game_settings && active_game_settings[0xa] == 0;
        SetDynamic(val_id, inv ? "Inverted" : "Normal", inv ? "Инверсия" : "Обычная");
    } else if (desc.kind == ControlsRowKind::AutoTarget) {
        SetDynamic(name_id, "Auto Target Switch", "Автосмена цели");
        SetDynamic(help_id, "Automatically switch lock-on target when current target is defeated",
                   "Автоматическое переключение захвата цели после гибели текущей цели");
        const bool on = !active_game_settings || active_game_settings[0xb] != 0;
        SetDynamic(val_id, on ? "On" : "Off", on ? "Вкл" : "Выкл");
    } else if (desc.kind == ControlsRowKind::CameraAdjust) {
        SetDynamic(name_id, "Camera Auto-Adjust", "Автокоррекция камеры");
        SetDynamic(help_id, "Automatically adjust camera when colliding with walls",
                   "Автоматический обход стен при движении камеры");
        const bool on = !active_game_settings || active_game_settings[0xc] != 0;
        SetDynamic(val_id, on ? "On" : "Off", on ? "Вкл" : "Выкл");
    } else if (desc.kind == ControlsRowKind::LoadingTipsTimer) {
        SetDynamic(name_id, "Loading Screen Tips Timer", "Таймер подсказок загрузки");
        SetDynamic(help_id,
                   "Keep original 12-second minimum timer to read item tips on loading screens (Off = instant close)",
                   "Оставить оригинальный 12-сек таймер для чтения описаний на экране загрузки (Выкл = мгновенно)");
        const bool on = BbSettings::Get().loading_tips_timer.load(std::memory_order_relaxed);
        SetDynamic(val_id, on ? "On" : "Off", on ? "Вкл" : "Выкл");
    } else if (desc.kind == ControlsRowKind::ItemHotkeyMode) {
        SetDynamic(name_id, "Quick Item Hotkeys", "Клавиши быстрых предметов");
        SetDynamic(help_id,
                   "Action when pressing Quick Item Slot 1-6 hotkeys: Select Only (default) or Select & Use immediately",
                   "Действие при нажатии клавиши слота 1-6: Только выбор (по умолч.) или Выбрать и сразу применить");
        const bool use = BbSettings::Get().item_hotkey_use.load(std::memory_order_relaxed);
        SetDynamic(val_id, use ? "Select & Use" : "Select Only",
                   use ? "Выбрать и прим." : "Только выбор");
    }
}

int GetItemSliderValue(ControlsRowKind kind) {
    if (kind == ControlsRowKind::MouseSpeed) {
        return CurrentMouseSpeedStep();
    }
    if (kind == ControlsRowKind::Vibration) {
        return active_game_settings ? std::clamp(int(active_game_settings[0x1]), 0, 10) : 10;
    }
    if (kind == ControlsRowKind::CameraSens) {
        return active_game_settings ? std::clamp(int(active_game_settings[0x0]), 0, 10) : 5;
    }
    if (kind == ControlsRowKind::CameraFov) {
        return std::clamp(BbSettings::Get().camera_fov.load(std::memory_order_relaxed),
                          BbSettings::Values::CameraFovMin, BbSettings::Values::CameraFovMax);
    }
    if (kind == ControlsRowKind::CameraDistance) {
        return std::clamp(BbSettings::Get().camera_distance.load(std::memory_order_relaxed),
                          BbSettings::Values::CameraDistanceMin, BbSettings::Values::CameraDistanceMax);
    }
    return -1;
}

void GetItemSliderRange(ControlsRowKind kind, int& out_min, int& out_max) {
    if (kind == ControlsRowKind::CameraFov) {
        out_min = BbSettings::Values::CameraFovMin;
        out_max = BbSettings::Values::CameraFovMax;
        return;
    }
    if (kind == ControlsRowKind::CameraDistance) {
        out_min = BbSettings::Values::CameraDistanceMin;
        out_max = BbSettings::Values::CameraDistanceMax;
        return;
    }
    out_min = 0;
    out_max = 10;
}

void SetMovieClipVisible(u8* mc, int visible) {
    BbMenuEngine::SetVisible(mc, visible != 0);
}

void DestroyMovieClip(u8* mc) {
    BbMenuEngine::DestroyClip(mc, image_base);
}

void SetMovieClipFrameLabel(u8* mc, const char* label) {
    BbMenuEngine::GotoAndStopLabel(mc, label);
}

void SetMovieClipWideText(u8* text_mc, const char16_t* str) {
    BbMenuEngine::SetWideText(text_mc, str);
}

void SyncPageSlotSliderWidget(u8* page, u8* row, int slot, int slider_val, bool is_focused,
                              const char16_t* combo_text = nullptr,
                              int* out_mouse_target = nullptr,
                              int slider_min = 0, int slider_max = 10, int slider_step = 1) {
    if (!row || !page) return;
    using GetSubFn = void (PS4_SYSV_ABI*)(void*, const void*, const char*, ...);
    auto get_sub = Game<GetSubFn>(GetSubMovieClip);

    alignas(16) u8 item_mc[0x60] = {};
    alignas(16) u8 slider_mc[0x60] = {};
    alignas(16) u8 combo_mc[0x60] = {};
    get_sub(item_mc, page + 0xdf0, "Item_%d_0", slot);
    get_sub(slider_mc, item_mc, "Widgets/Slider");
    get_sub(combo_mc, item_mc, "Widgets/ComboBox");

    if (slider_val >= 0) {
        SetMovieClipVisible(row + 0x10, 0);
        SetMovieClipVisible(combo_mc, 0);
        SetMovieClipVisible(slider_mc, 1);

        alignas(16) u8 cursor_mc[0x60] = {};
        get_sub(cursor_mc, slider_mc, "Cursor");
        SetMovieClipVisible(cursor_mc, is_focused ? 1 : 0);
        DestroyMovieClip(cursor_mc);

        const int clamped_val = std::clamp(slider_val, slider_min, slider_max);
        alignas(16) u8 left_mc[0x60] = {};
        alignas(16) u8 right_mc[0x60] = {};
        get_sub(left_mc, slider_mc, "LeftArrow");
        get_sub(right_mc, slider_mc, "RightArrow");
        SetMovieClipVisible(left_mc, (is_focused && clamped_val > slider_min) ? 1 : 0);
        SetMovieClipVisible(right_mc, (is_focused && clamped_val < slider_max) ? 1 : 0);

        alignas(16) u8 text_mc[0x60] = {};
        get_sub(text_mc, slider_mc, "Text_0");
        Game<void (PS4_SYSV_ABI*)(void*, int)>(SetMovieClipIntText)(text_mc + 0x8, clamped_val);
        DestroyMovieClip(text_mc);

        alignas(16) u8 bar_mc[0x60] = {};
        get_sub(bar_mc, slider_mc, "Bar");
        const int span = std::max(1, slider_max - slider_min);
        const int pct = std::clamp(int(std::lround(100.0 * double(clamped_val - slider_min) / double(span))),
                                   0, 100);
        BbMenuEngine::GotoAndStopFrame(bar_mc, u64(1 + pct));
        if (out_mouse_target) {
            *out_mouse_target = BbMenuPointer::StepCustomOptionSlider(
                row, slider_mc, bar_mc, left_mc, right_mc, clamped_val, slider_min, slider_max, is_focused,
                slider_step);
        }
        DestroyMovieClip(bar_mc);
        DestroyMovieClip(right_mc);
        DestroyMovieClip(left_mc);
    } else if (combo_text != nullptr) {
        SetMovieClipVisible(row + 0x10, 0);
        SetMovieClipVisible(slider_mc, 0);
        SetMovieClipVisible(combo_mc, 1);

        alignas(16) u8 item0_mc[0x60] = {};
        get_sub(item0_mc, combo_mc, "Item_%d_%d", 0, 0);
        SetMovieClipVisible(item0_mc, 1);

        alignas(16) u8 text_mc[0x60] = {};
        get_sub(text_mc, item0_mc, "Text_0");
        SetMovieClipWideText(text_mc, combo_text);
        DestroyMovieClip(text_mc);
        DestroyMovieClip(item0_mc);

        // In `optionsetting.gfx`, `Widgets/ComboBox` (Sprite 57) has `Cursor` (Sprite 56) as a
        // direct child of `ComboBox`, containing both the golden glow (id=49) and the `<|` / `|>`
        // arrows (id=55 at depths 4 and 6).
        alignas(16) u8 cursor_mc[0x60] = {};
        get_sub(cursor_mc, combo_mc, "Cursor");
        SetMovieClipVisible(cursor_mc, is_focused ? 1 : 0);
        DestroyMovieClip(cursor_mc);
    } else {
        SetMovieClipVisible(slider_mc, 0);
        SetMovieClipVisible(combo_mc, 0);
        SetMovieClipVisible(row + 0x10, 1);
    }

    DestroyMovieClip(combo_mc);
    DestroyMovieClip(slider_mc);
    DestroyMovieClip(item_mc);
}

void SyncSlotSliderWidget(u8* row, int slot, bool is_focused, int* out_mouse_target = nullptr) {
    const ControlsRowDesc desc = ResolveControlsItem(controls_scroll + slot);
    const char16_t* combo_text =
        IsControlsInlineToggle(desc.kind) ? TextOf(ControlsSlotVal + u32(slot)) : nullptr;
    int smin = 0, smax = 10;
    GetItemSliderRange(desc.kind, smin, smax);
    SyncPageSlotSliderWidget(active_controls_page, row, slot, GetItemSliderValue(desc.kind), is_focused,
                             combo_text, out_mouse_target, smin, smax);
}

void PopulateSelectRowChoices(u8* row, int field_idx, const std::vector<u32>& choice_ids, int selected_idx) {
    if (!row || choice_ids.empty()) return;
    u8* items = row + RowValues;
    items += (0 - reinterpret_cast<std::uintptr_t>(items)) & 7;
    u64& count = *reinterpret_cast<u64*>(row + RowCount);
    const u64 want = std::min<u64>(choice_ids.size(), 32);
    const bool in_place = *reinterpret_cast<u64*>(items + 0x30) < 8;
    if (count > 0 && want <= 32 && (want <= count || in_place)) {
        for (u64 i = count; i < want; ++i) {
            std::memcpy(items + i * ValueSize, items, ValueSize);
        }
        for (u64 i = 0; i < want; ++i) {
            *reinterpret_cast<u32*>(items + i * ValueSize) = u32(i);
            *reinterpret_cast<const char16_t**>(items + i * ValueSize + 8) = TextOf(choice_ids[i]);
        }
        count = want;
        Game<void (PS4_SYSV_ABI*)(void*, u32)>(ListSetCount)(row + RowList, u32(want));
    }
    const int clamped = std::clamp(selected_idx, 0, int(want) - 1);
    values[field_idx] = clamped;
    applied[field_idx] = clamped;
    default_values[field_idx] = DefaultResetSentinel;
    *reinterpret_cast<int*>(row + RowDefault) = DefaultResetSentinel;
    Game<int (PS4_SYSV_ABI*)(void*, u32)>(ListSelect)(row + RowList, u32(clamped));
    Game<void (PS4_SYSV_ABI*)(void*)>(ListShow)(row + RowList);
    Game<void (PS4_SYSV_ABI*)(void*)>(RowShowValue)(row);
    Game<void (PS4_SYSV_ABI*)(void*)>(ListDraw)(row + RowList);
}

void BuildControlsSlotChoices(int slot, std::vector<u32>& out_choices, int& out_selected_idx) {
    out_choices.clear();
    out_selected_idx = 0;
    const ControlsRowDesc desc = ResolveControlsItem(controls_scroll + slot);
    const u32 base_id = ControlsSlotChoices + u32(slot * MaxChoicesPerSlot);
    auto add_choice = [&](const char* en, const char* ru) {
        if (int(out_choices.size()) >= MaxChoicesPerSlot) return;
        const u32 id = base_id + u32(out_choices.size());
        SetDynamic(id, en, ru);
        out_choices.push_back(id);
    };
    if (desc.kind == ControlsRowKind::ControlType) {
        add_choice("Auto", "Авто");
        add_choice("Keyboard & Mouse", "Клавиатура и мышь");
        add_choice("Gamepad (PlayStation)", "Геймпад (PlayStation)");
        add_choice("Gamepad (Xbox)", "Геймпад (Xbox)");
        out_selected_idx = std::clamp(
            BbSettings::Get().control_type.load(std::memory_order_relaxed),
            0, BbSettings::ControlTypeCount - 1);
    } else if (desc.kind == ControlsRowKind::MenuMouseCursor) {
        add_choice("Auto", "Авто");
        add_choice("On", "Вкл");
        add_choice("Off", "Выкл");
        out_selected_idx = std::clamp(
            BbSettings::Get().menu_mouse_cursor.load(std::memory_order_relaxed),
            0, BbSettings::MenuCursorCount - 1);
    } else if (desc.kind == ControlsRowKind::CameraFollow) {
        add_choice("Original (PS4)", "Оригинал (PS4)");
        add_choice("Balanced", "Баланс");
        add_choice("Locked (Rigid 1:1)", "Жёсткая (1:1)");
        out_selected_idx = std::clamp(
            BbSettings::Get().camera_follow_mode.load(std::memory_order_relaxed),
            0, BbSettings::CameraFollowCount - 1);
    } else if (desc.kind == ControlsRowKind::KbTurnSpeed) {
        add_choice("Snappy", "Резкая");
        add_choice("Balanced", "Баланс");
        add_choice("Smooth", "Плавная");
        out_selected_idx = std::clamp(
            BbSettings::Get().kb_turn_mode.load(std::memory_order_relaxed),
            0, BbSettings::KbTurnCount - 1);
    } else if (desc.kind == ControlsRowKind::InstantSprint) {
        add_choice("Off", "Выкл");
        add_choice("On", "Вкл");
        out_selected_idx =
            BbSettings::Get().instant_sprint.load(std::memory_order_relaxed) ? 1 : 0;
    } else if (desc.kind == ControlsRowKind::CameraX) {
        add_choice("Normal", "Обычная");
        add_choice("Inverted", "Инверсия");
        out_selected_idx = (active_game_settings && active_game_settings[0x9] == 0) ? 1 : 0;
    } else if (desc.kind == ControlsRowKind::CameraY) {
        add_choice("Normal", "Обычная");
        add_choice("Inverted", "Инверсия");
        out_selected_idx = (active_game_settings && active_game_settings[0xa] == 0) ? 1 : 0;
    } else if (desc.kind == ControlsRowKind::AutoTarget) {
        add_choice("Off", "Выкл");
        add_choice("On", "Вкл");
        out_selected_idx = (!active_game_settings || active_game_settings[0xb] != 0) ? 1 : 0;
    } else if (desc.kind == ControlsRowKind::CameraAdjust) {
        add_choice("Off", "Выкл");
        add_choice("On", "Вкл");
        out_selected_idx = (!active_game_settings || active_game_settings[0xc] != 0) ? 1 : 0;
    } else if (desc.kind == ControlsRowKind::LoadingTipsTimer) {
        add_choice("Off", "Выкл");
        add_choice("On", "Вкл");
        out_selected_idx =
            BbSettings::Get().loading_tips_timer.load(std::memory_order_relaxed) ? 1 : 0;
    } else if (desc.kind == ControlsRowKind::ItemHotkeyMode) {
        add_choice("Select Only", "Только выбор");
        add_choice("Select & Use", "Выбрать и прим.");
        out_selected_idx =
            BbSettings::Get().item_hotkey_use.load(std::memory_order_relaxed) ? 1 : 0;
    }
}

void UpdateSlotRowDisplay(u8* row, int slot) {
    if (!row) return;
    const ControlsRowDesc desc = ResolveControlsItem(controls_scroll + slot);
    if (IsControlsSelectChoice(desc.kind)) {
        std::vector<u32> choice_ids;
        int selected_idx = 0;
        BuildControlsSlotChoices(slot, choice_ids, selected_idx);
        PopulateSelectRowChoices(row, FirstSlot + slot, choice_ids, selected_idx);
    } else {
        const std::vector<u32> single = {ControlsSlotVal + u32(slot), ControlsSlotVal + u32(slot)};
        PopulateSelectRowChoices(row, FirstSlot + slot, single, 0);
    }
    const int sel = GetSelectedControlsRow();
    SyncSlotSliderWidget(row, slot, slot == sel);
}

void RefreshControlsPage() {
    controls_scroll = std::clamp(controls_scroll, 0, ActiveMaxControlsScroll());
    for (int slot = 0; slot < ControlsSlotCount; ++slot) {
        RefreshSlotTexts(slot);
    }
    if (!ValidateActivePageRows(active_controls_page, ControlsSlotCount, &values[FirstSlot], slot_rows)) {
        return;
    }
    u8* const rows_begin = *reinterpret_cast<u8**>(active_controls_page + 0xe58);
    for (int slot = 0; slot < ControlsSlotCount; ++slot) {
        u8* const entry = rows_begin + slot * 0x90;
        *reinterpret_cast<const char16_t**>(entry + 0x00) = TextOf(ControlsSlotName + u32(slot));
        *reinterpret_cast<const char16_t**>(entry + 0x40) = TextOf(ControlsSlotHelp + u32(slot));
    }
    Game<void (PS4_SYSV_ABI*)(void*)>(ListDraw)(active_controls_page + 0xa70);
    Game<void (PS4_SYSV_ABI*)(void*)>(UpdatePageHelpBar)(active_controls_page);
    Game<void (PS4_SYSV_ABI*)(void*)>(UpdatePageButtonGuide)(active_controls_page);
    for (int slot = 0; slot < ControlsSlotCount; ++slot) {
        UpdateSlotRowDisplay(slot_rows[slot], slot);
    }
    BbMenuEngine::SyncPortScrollBar(
        active_controls_page + BbMenuEngine::OptionPageLayout::kRootMovieClip, image_base,
        controls_scroll, ControlsSlotCount, ActiveControlsCount());
}

// ---- Unified Native CSOptionsData <-> bbport.ini <-> SPRJ0005/userdata0010 Sync ----
std::mutex native_options_mutex;
BbMenuEngine::CSOptionsData pending_native_options{};
std::atomic<bool> native_options_dirty{false};
std::atomic<long long> native_options_dirty_ms{0};
std::atomic<bool> native_options_bootstrapped{false};

BbMenuEngine::CSOptionsData* ActiveSystemOptions() {
    if (!image_base) return nullptr;
    u8* const gdm = *reinterpret_cast<u8* const*>(image_base + BbMenuEngine::Vma::GameDataManPtr);
    if (!gdm) return nullptr;
    return *reinterpret_cast<BbMenuEngine::CSOptionsData**>(gdm + 0x48);
}

void RequestNativeSaveFlag() {
    if (!image_base) return;
    u8* const slm = *reinterpret_cast<u8* const*>(image_base + BbMenuEngine::Vma::FrpgSaveLoadManPtr);
    if (!slm) return;
    if (slm[BbMenuEngine::FrpgSaveLoadManLayout::kSaveEnabled] != 0) {
        slm[BbMenuEngine::FrpgSaveLoadManLayout::kRequestSaveSystemArg] = 0;
        slm[BbMenuEngine::FrpgSaveLoadManLayout::kRequestSaveSystemData] = 1;
    }
}

std::string PasswordToUtf8(const char16_t pw[9]) {
    std::string out;
    for (int i = 0; i < 8 && pw[i] != 0; ++i) {
        const u32 c = u32(pw[i]);
        if (c < 0x80) {
            out.push_back(char(c));
        } else if (c < 0x800) {
            out.push_back(char(0xc0 | (c >> 6)));
            out.push_back(char(0x80 | (c & 0x3f)));
        } else {
            out.push_back(char(0xe0 | (c >> 12)));
            out.push_back(char(0x80 | ((c >> 6) & 0x3f)));
            out.push_back(char(0x80 | (c & 0x3f)));
        }
    }
    return out;
}

void Utf8ToPassword(const std::string& utf8, char16_t out[9]) {
    std::memset(out, 0, sizeof(char16_t) * 9);
    const std::u16string wide = Utf16(utf8.c_str());
    const std::size_t n = std::min<std::size_t>(wide.size(), 8);
    for (std::size_t i = 0; i < n; ++i) {
        out[i] = wide[i];
    }
    out[8] = 0;
}

void QueueNativeOptionsDiskSync(const BbMenuEngine::CSOptionsData& opt) {
    {
        std::scoped_lock lock{native_options_mutex};
        pending_native_options = opt;
    }
    native_options_dirty_ms.store(NowSteadyMs(), std::memory_order_relaxed);
    native_options_dirty.store(true, std::memory_order_release);
}

bool FlushNativeOptionsDiskSync(bool wait_if_busy) {
    if (!native_options_dirty.load(std::memory_order_acquire)) {
        return true;
    }
    BbMenuEngine::CSOptionsData snap{};
    if (const auto* live = ActiveSystemOptions()) {
        snap = *live;
    } else {
        std::scoped_lock lock{native_options_mutex};
        snap = pending_native_options;
    }
    const int tries = wait_if_busy ? 40 : 1;
    for (int attempt = 0; attempt < tries; ++attempt) {
        if (runtime_savedata_sync_options(&snap)) {
            native_options_dirty.store(false, std::memory_order_release);
            return true;
        }
        if (wait_if_busy) {
            SDL_Delay(10);
        }
    }
    return false;
}

constexpr u32 kAllNonLangNativeBits =
    BbSettings::Values::NativeBgmVolume | BbSettings::Values::NativeSeVolume |
    BbSettings::Values::NativeVoiceVolume | BbSettings::Values::NativeDisplayHud |
    BbSettings::Values::NativeSubtitles | BbSettings::Values::NativeGameBrightness |
    BbSettings::Values::NativeCameraSpeed | BbSettings::Values::NativePadVibration |
    BbSettings::Values::NativeCameraInvertX | BbSettings::Values::NativeCameraInvertY |
    BbSettings::Values::NativeAutoTarget | BbSettings::Values::NativeCameraAutoAdjust |
    BbSettings::Values::NativeNetworkRegion | BbSettings::Values::NativePlayerNameDisplay |
    BbSettings::Values::NativeNetworkPassword;

/// Reconciles bbport.ini and CSOptionsData on startup / save load:
/// keys already present in bbport.ini override userdata0010; keys absent on first upgrade adopt userdata0010.
void ReconcileNativeOptionsOnLoad(BbMenuEngine::CSOptionsData* opt) {
    if (!opt) return;
    auto& s = BbSettings::Get();
    const u32 mask = s.native_chosen_mask.load(std::memory_order_relaxed);
    bool modified_opt = false;

    auto sync_u8 = [&](u32 bit, std::atomic<int>& setting, u8& field, int lo, int hi) {
        if (mask & bit) {
            const u8 wanted = u8(std::clamp(setting.load(std::memory_order_relaxed), lo, hi));
            if (field != wanted) {
                field = wanted;
                modified_opt = true;
            }
        } else {
            setting.store(std::clamp(int(field), lo, hi), std::memory_order_relaxed);
        }
    };
    auto sync_bool = [&](u32 bit, std::atomic<bool>& setting, u8& field, bool inverted) {
        if (mask & bit) {
            const bool b = setting.load(std::memory_order_relaxed);
            const u8 wanted = inverted ? (b ? 0 : 1) : (b ? 1 : 0);
            if (field != wanted) {
                field = wanted;
                modified_opt = true;
            }
        } else {
            setting.store(inverted ? (field == 0) : (field != 0), std::memory_order_relaxed);
        }
    };

    constexpr u32 kAudioVolBits = BbSettings::Values::NativeBgmVolume |
                                  BbSettings::Values::NativeSeVolume |
                                  BbSettings::Values::NativeVoiceVolume;
    if ((mask & kAudioVolBits) == 0u &&
        opt->music_volume == 10 && opt->se_volume == 10 && opt->voice_volume == 10) {
        // Fresh PS4 save defaults to deafening 10/10/10; start new PC installs at a comfortable 5/5/5.
        opt->music_volume = 5;
        opt->se_volume = 5;
        opt->voice_volume = 5;
        s.bgm_volume.store(5, std::memory_order_relaxed);
        s.se_volume.store(5, std::memory_order_relaxed);
        s.voice_volume.store(5, std::memory_order_relaxed);
        modified_opt = true;
    } else {
        sync_u8(BbSettings::Values::NativeBgmVolume, s.bgm_volume, opt->music_volume, 0, 10);
        sync_u8(BbSettings::Values::NativeSeVolume, s.se_volume, opt->se_volume, 0, 10);
        sync_u8(BbSettings::Values::NativeVoiceVolume, s.voice_volume, opt->voice_volume, 0, 10);
    }
    sync_bool(BbSettings::Values::NativeSubtitles, s.subtitles, opt->subtitles, false);
    sync_bool(BbSettings::Values::NativeDisplayHud, s.display_hud, opt->hud_display, false);
    sync_u8(BbSettings::Values::NativeGameBrightness, s.game_brightness, opt->brightness, 0, 10);
    sync_u8(BbSettings::Values::NativeCameraSpeed, s.camera_speed, opt->camera_speed, 0, 10);
    sync_u8(BbSettings::Values::NativePadVibration, s.pad_vibration, opt->pad_vibration, 0, 10);
    sync_bool(BbSettings::Values::NativeCameraInvertX, s.camera_invert_x, opt->camera_left_right, true);
    sync_bool(BbSettings::Values::NativeCameraInvertY, s.camera_invert_y, opt->camera_up_down, true);
    sync_bool(BbSettings::Values::NativeAutoTarget, s.auto_target, opt->auto_target, false);
    sync_bool(BbSettings::Values::NativeCameraAutoAdjust, s.camera_auto_adjust, opt->camera_auto_adjust, false);
    sync_u8(BbSettings::Values::NativeNetworkRegion, s.network_region, opt->network_region, 0, 1);
    sync_u8(BbSettings::Values::NativePlayerNameDisplay, s.player_name_display, opt->player_name_display, 0, 1);

    if (mask & BbSettings::Values::NativeNetworkPassword) {
        char16_t wanted_pw[9]{};
        Utf8ToPassword(BbSettings::GetNetworkPassword(), wanted_pw);
        if (std::memcmp(opt->password, wanted_pw, sizeof(wanted_pw)) != 0) {
            std::memcpy(opt->password, wanted_pw, sizeof(wanted_pw));
            modified_opt = true;
        }
    } else {
        BbSettings::SetNetworkPassword(PasswordToUtf8(opt->password));
    }

    if ((mask & BbSettings::Values::NativeGameTextLanguage) && s.game_text_language.load() >= 0) {
        const s32 wanted = std::clamp(s.game_text_language.load(), 0, BbSettings::GameLanguageCount - 1);
        if (opt->text_language != wanted) {
            opt->text_language = wanted;
            modified_opt = true;
        }
    }

    if ((mask & BbSettings::Values::NativeGameVoiceLanguage) && s.game_voice_language.load() >= 0) {
        const s32 wanted = std::clamp(s.game_voice_language.load(), 0, BbSettings::GameVoiceLanguageCount - 1);
        if (opt->voice_language != wanted) {
            opt->voice_language = wanted;
            modified_opt = true;
        }
    }

    const u32 all_bits = kAllNonLangNativeBits;
    const bool adopted_new_keys = (mask & all_bits) != all_bits;
    s.native_chosen_mask.fetch_or(all_bits, std::memory_order_relaxed);
    native_options_bootstrapped.store(true, std::memory_order_release);

    if (adopted_new_keys) {
        BbSettings::Save();
    }
    if (modified_opt) {
        QueueNativeOptionsDiskSync(*opt);
    }
}

/// Applies external Launcher edits from bbport.ini directly into live CSOptionsData in RAM.
void ApplySettingsToLiveNativeOptions(BbMenuEngine::CSOptionsData* opt) {
    if (!opt) return;
    const auto& s = BbSettings::Get();
    opt->music_volume = u8(std::clamp(s.bgm_volume.load(), 0, 10));
    opt->se_volume = u8(std::clamp(s.se_volume.load(), 0, 10));
    opt->voice_volume = u8(std::clamp(s.voice_volume.load(), 0, 10));
    opt->subtitles = s.subtitles.load() ? 1 : 0;
    opt->hud_display = s.display_hud.load() ? 1 : 0;
    opt->brightness = u8(std::clamp(s.game_brightness.load(), 0, 10));
    opt->camera_speed = u8(std::clamp(s.camera_speed.load(), 0, 10));
    opt->pad_vibration = u8(std::clamp(s.pad_vibration.load(), 0, 10));
    opt->camera_left_right = s.camera_invert_x.load() ? 0 : 1;
    opt->camera_up_down = s.camera_invert_y.load() ? 0 : 1;
    opt->auto_target = s.auto_target.load() ? 1 : 0;
    opt->camera_auto_adjust = s.camera_auto_adjust.load() ? 1 : 0;
    opt->network_region = u8(std::clamp(s.network_region.load(), 0, 1));
    opt->player_name_display = u8(std::clamp(s.player_name_display.load(), 0, 1));
    Utf8ToPassword(BbSettings::GetNetworkPassword(), opt->password);
    if (s.game_text_language.load() >= 0) {
        opt->text_language = std::clamp(s.game_text_language.load(), 0, BbSettings::GameLanguageCount - 1);
    }
    if (s.game_voice_language.load() >= 0) {
        opt->voice_language = std::clamp(s.game_voice_language.load(), 0, BbSettings::GameVoiceLanguageCount - 1);
    }
    if (in_controls_page.load(std::memory_order_relaxed) && active_game_settings) {
        active_game_settings[0x0] = opt->camera_speed;
        active_game_settings[0x1] = opt->pad_vibration;
        active_game_settings[0x9] = opt->camera_left_right;
        active_game_settings[0xa] = opt->camera_up_down;
        active_game_settings[0xb] = opt->auto_target;
        active_game_settings[0xc] = opt->camera_auto_adjust;
        RefreshControlsPage();
    }
    QueueNativeOptionsDiskSync(*opt);
}

/// Captures any in-game OptionPage commit (Environment, Brightness, Controls, Language, Network)
/// into BbSettings (bbport.ini -> Launcher) and queues immediate persistence to userdata0010.
void CaptureNativeOptionsFromGame(const BbMenuEngine::CSOptionsData& opt,
                                  const BbMenuEngine::CSOptionsData* prev_opt) {
    auto& s = BbSettings::Get();
    s.bgm_volume.store(std::clamp(int(opt.music_volume), 0, 10), std::memory_order_relaxed);
    s.se_volume.store(std::clamp(int(opt.se_volume), 0, 10), std::memory_order_relaxed);
    s.voice_volume.store(std::clamp(int(opt.voice_volume), 0, 10), std::memory_order_relaxed);
    s.subtitles.store(opt.subtitles != 0, std::memory_order_relaxed);
    s.display_hud.store(opt.hud_display != 0, std::memory_order_relaxed);
    s.game_brightness.store(std::clamp(int(opt.brightness), 0, 10), std::memory_order_relaxed);
    s.camera_speed.store(std::clamp(int(opt.camera_speed), 0, 10), std::memory_order_relaxed);
    s.pad_vibration.store(std::clamp(int(opt.pad_vibration), 0, 10), std::memory_order_relaxed);
    s.camera_invert_x.store(opt.camera_left_right == 0, std::memory_order_relaxed);
    s.camera_invert_y.store(opt.camera_up_down == 0, std::memory_order_relaxed);
    s.auto_target.store(opt.auto_target != 0, std::memory_order_relaxed);
    s.camera_auto_adjust.store(opt.camera_auto_adjust != 0, std::memory_order_relaxed);
    s.network_region.store(std::clamp(int(opt.network_region), 0, 1), std::memory_order_relaxed);
    s.player_name_display.store(std::clamp(int(opt.player_name_display), 0, 1), std::memory_order_relaxed);
    BbSettings::SetNetworkPassword(PasswordToUtf8(opt.password));

    if (!prev_opt || opt.text_language != prev_opt->text_language) {
        s.game_text_language.store(
            (opt.text_language >= 0 && opt.text_language < BbSettings::GameLanguageCount)
                ? int(opt.text_language)
                : -1,
            std::memory_order_relaxed);
    }
    if (!prev_opt || opt.voice_language != prev_opt->voice_language) {
        s.game_voice_language.store(
            (opt.voice_language >= 0 && opt.voice_language < BbSettings::GameVoiceLanguageCount)
                ? int(opt.voice_language)
                : -1,
            std::memory_order_relaxed);
    }

    s.native_chosen_mask.fetch_or(
        kAllNonLangNativeBits | BbSettings::Values::NativeGameTextLanguage |
            BbSettings::Values::NativeGameVoiceLanguage,
        std::memory_order_relaxed);
    BbSettings::Save();
    QueueNativeOptionsDiskSync(opt);
    RequestNativeSaveFlag();
}

void CommitActiveControlsNativeSettings() {
    if (!active_controls_page || !image_base) return;
    Game<void (PS4_SYSV_ABI*)(void*)>(BbMenuEngine::Vma::NotifyOptionPageChanged)(active_controls_page);
}

void ApplyControlsSlotChoiceIndex(u8* row, int slot, int choice_idx) {
    const ControlsRowDesc desc = ResolveControlsItem(controls_scroll + slot);
    if (desc.kind == ControlsRowKind::ControlType) {
        const int m = std::clamp(choice_idx, 0, BbSettings::ControlTypeCount - 1);
        BbSettings::Get().control_type.store(m, std::memory_order_relaxed);
        BbSettings::Save();
        RefreshControlsPage();
        return;
    }
    if (desc.kind == ControlsRowKind::MenuMouseCursor) {
        const int m = std::clamp(choice_idx, 0, BbSettings::MenuCursorCount - 1);
        BbSettings::Get().menu_mouse_cursor.store(m, std::memory_order_relaxed);
        BbSettings::Save();
        RefreshSlotTexts(slot);
        UpdateSlotRowDisplay(row, slot);
        return;
    }
    if (desc.kind == ControlsRowKind::CameraFollow) {
        const int m = std::clamp(choice_idx, 0, BbSettings::CameraFollowCount - 1);
        BbSettings::Get().camera_follow_mode.store(m, std::memory_order_relaxed);
        BbSettings::Save();
        RefreshSlotTexts(slot);
        UpdateSlotRowDisplay(row, slot);
        return;
    }
    if (desc.kind == ControlsRowKind::KbTurnSpeed) {
        const int m = std::clamp(choice_idx, 0, BbSettings::KbTurnCount - 1);
        BbSettings::Get().kb_turn_mode.store(m, std::memory_order_relaxed);
        BbSettings::Save();
        RefreshSlotTexts(slot);
        UpdateSlotRowDisplay(row, slot);
        return;
    }
    if (desc.kind == ControlsRowKind::InstantSprint) {
        BbSettings::Get().instant_sprint.store(choice_idx != 0, std::memory_order_relaxed);
        BbSettings::Save();
        RefreshSlotTexts(slot);
        UpdateSlotRowDisplay(row, slot);
        return;
    }
    if (desc.kind == ControlsRowKind::LoadingTipsTimer) {
        const bool on = choice_idx != 0;
        BbSettings::Get().loading_tips_timer.store(on, std::memory_order_relaxed);
        BbFastLoad::SyncLoadingTipsTimer(on);
        BbSettings::Save();
        RefreshSlotTexts(slot);
        UpdateSlotRowDisplay(row, slot);
        return;
    }
    if (desc.kind == ControlsRowKind::ItemHotkeyMode) {
        BbSettings::Get().item_hotkey_use.store(choice_idx != 0, std::memory_order_relaxed);
        BbSettings::Save();
        RefreshSlotTexts(slot);
        UpdateSlotRowDisplay(row, slot);
        return;
    }
    const int idx = std::clamp(choice_idx, 0, 1);
    bool native_changed = false;
    if (desc.kind == ControlsRowKind::CameraX && active_game_settings) {
        active_game_settings[0x9] = idx == 0 ? 1 : 0; // 1 = Normal, 0 = Inverted (CSOptionsData +0x0a)
        native_changed = true;
    } else if (desc.kind == ControlsRowKind::CameraY && active_game_settings) {
        active_game_settings[0xa] = idx == 0 ? 1 : 0; // 1 = Normal, 0 = Inverted (CSOptionsData +0x0b)
        native_changed = true;
    } else if (desc.kind == ControlsRowKind::AutoTarget && active_game_settings) {
        active_game_settings[0xb] = idx == 1 ? 1 : 0; // 1 = On, 0 = Off
        native_changed = true;
    } else if (desc.kind == ControlsRowKind::CameraAdjust && active_game_settings) {
        active_game_settings[0xc] = idx == 1 ? 1 : 0; // 1 = On, 0 = Off
        native_changed = true;
    }
    if (native_changed) {
        CommitActiveControlsNativeSettings();
    }
    RefreshSlotTexts(slot);
    UpdateSlotRowDisplay(row, slot);
}

void StepSlotSetting(u8* row, int slot, int delta, bool wrap) {
    const ControlsRowDesc desc = ResolveControlsItem(controls_scroll + slot);
    bool is_slider = false;
    bool changed = false;
    bool refresh_whole_page = false;
    if (desc.kind == ControlsRowKind::ControlType) {
        auto& s = BbSettings::Get();
        const int cur = std::clamp(s.control_type.load(std::memory_order_relaxed),
                                   0, BbSettings::ControlTypeCount - 1);
        int next = cur + delta;
        next = wrap ? (next + BbSettings::ControlTypeCount) % BbSettings::ControlTypeCount
                    : std::clamp(next, 0, BbSettings::ControlTypeCount - 1);
        if (next != cur) {
            s.control_type.store(next, std::memory_order_relaxed);
            BbSettings::Save();
            changed = true;
            refresh_whole_page = true;
        }
    } else if (desc.kind == ControlsRowKind::MenuMouseCursor) {
        auto& s = BbSettings::Get();
        const int cur = std::clamp(s.menu_mouse_cursor.load(std::memory_order_relaxed),
                                   0, BbSettings::MenuCursorCount - 1);
        int next = cur + delta;
        next = wrap ? (next + BbSettings::MenuCursorCount) % BbSettings::MenuCursorCount
                    : std::clamp(next, 0, BbSettings::MenuCursorCount - 1);
        if (next != cur) {
            s.menu_mouse_cursor.store(next, std::memory_order_relaxed);
            BbSettings::Save();
            changed = true;
        }
    } else if (desc.kind == ControlsRowKind::MouseSpeed) {
        is_slider = true;
        const int cur = CurrentMouseSpeedStep();
        int step = cur + delta;
        step = wrap ? (step + MouseSensSteps) % MouseSensSteps : std::clamp(step, 0, MouseSensSteps - 1);
        if (step != cur) {
            SetMouseSpeedStep(step);
            changed = true;
        }
    } else if (desc.kind == ControlsRowKind::Vibration && active_game_settings) {
        is_slider = true;
        const int cur = std::clamp(int(active_game_settings[0x1]), 0, 10);
        int vib = cur + delta;
        vib = wrap ? (vib + 11) % 11 : std::clamp(vib, 0, 10);
        if (vib != cur) {
            active_game_settings[0x1] = u8(vib);
            changed = true;
        }
    } else if (desc.kind == ControlsRowKind::CameraSens && active_game_settings) {
        is_slider = true;
        const int cur = std::clamp(int(active_game_settings[0x0]), 0, 10);
        int sens = cur + delta;
        sens = wrap ? (sens + 11) % 11 : std::clamp(sens, 0, 10);
        if (sens != cur) {
            active_game_settings[0x0] = u8(sens);
            changed = true;
        }
    } else if (desc.kind == ControlsRowKind::CameraFov) {
        is_slider = true;
        auto& s = BbSettings::Get();
        const int cur = std::clamp(s.camera_fov.load(std::memory_order_relaxed),
                                   BbSettings::Values::CameraFovMin, BbSettings::Values::CameraFovMax);
        const int span = BbSettings::Values::CameraFovMax - BbSettings::Values::CameraFovMin + 1;
        int next = cur + delta;
        next = wrap ? (BbSettings::Values::CameraFovMin +
                       ((next - BbSettings::Values::CameraFovMin + span) % span))
                    : std::clamp(next, BbSettings::Values::CameraFovMin, BbSettings::Values::CameraFovMax);
        if (next != cur) {
            s.camera_fov.store(next, std::memory_order_relaxed);
            BbSettings::Save();
            changed = true;
        }
    } else if (desc.kind == ControlsRowKind::CameraDistance) {
        is_slider = true;
        auto& s = BbSettings::Get();
        const int cur = std::clamp(s.camera_distance.load(std::memory_order_relaxed),
                                   BbSettings::Values::CameraDistanceMin,
                                   BbSettings::Values::CameraDistanceMax);
        const int span = BbSettings::Values::CameraDistanceMax - BbSettings::Values::CameraDistanceMin + 1;
        int next = cur + delta;
        next = wrap ? (BbSettings::Values::CameraDistanceMin +
                       ((next - BbSettings::Values::CameraDistanceMin + span) % span))
                    : std::clamp(next, BbSettings::Values::CameraDistanceMin,
                                 BbSettings::Values::CameraDistanceMax);
        if (next != cur) {
            s.camera_distance.store(next, std::memory_order_relaxed);
            BbSettings::Save();
            changed = true;
        }
    } else if (desc.kind == ControlsRowKind::CameraFollow) {
        auto& s = BbSettings::Get();
        const int cur = std::clamp(s.camera_follow_mode.load(std::memory_order_relaxed),
                                   0, BbSettings::CameraFollowCount - 1);
        int next = cur + delta;
        next = wrap ? (next + BbSettings::CameraFollowCount) % BbSettings::CameraFollowCount
                    : std::clamp(next, 0, BbSettings::CameraFollowCount - 1);
        if (next != cur) {
            s.camera_follow_mode.store(next, std::memory_order_relaxed);
            BbSettings::Save();
            changed = true;
        }
    } else if (desc.kind == ControlsRowKind::KbTurnSpeed) {
        auto& s = BbSettings::Get();
        const int cur = std::clamp(s.kb_turn_mode.load(std::memory_order_relaxed),
                                   0, BbSettings::KbTurnCount - 1);
        int next = cur + delta;
        next = wrap ? (next + BbSettings::KbTurnCount) % BbSettings::KbTurnCount
                    : std::clamp(next, 0, BbSettings::KbTurnCount - 1);
        if (next != cur) {
            s.kb_turn_mode.store(next, std::memory_order_relaxed);
            BbSettings::Save();
            changed = true;
        }
    } else if (desc.kind == ControlsRowKind::InstantSprint) {
        auto& s = BbSettings::Get();
        const bool next = !s.instant_sprint.load(std::memory_order_relaxed);
        s.instant_sprint.store(next, std::memory_order_relaxed);
        BbSettings::Save();
        changed = true;
    } else if (desc.kind == ControlsRowKind::CameraX && active_game_settings) {
        active_game_settings[0x9] = active_game_settings[0x9] ? 0 : 1;
        changed = true;
    } else if (desc.kind == ControlsRowKind::CameraY && active_game_settings) {
        active_game_settings[0xa] = active_game_settings[0xa] ? 0 : 1;
        changed = true;
    } else if (desc.kind == ControlsRowKind::AutoTarget && active_game_settings) {
        active_game_settings[0xb] = active_game_settings[0xb] ? 0 : 1;
        changed = true;
    } else if (desc.kind == ControlsRowKind::CameraAdjust && active_game_settings) {
        active_game_settings[0xc] = active_game_settings[0xc] ? 0 : 1;
        changed = true;
    } else if (desc.kind == ControlsRowKind::LoadingTipsTimer) {
        auto& s = BbSettings::Get();
        const bool next = !s.loading_tips_timer.load(std::memory_order_relaxed);
        s.loading_tips_timer.store(next, std::memory_order_relaxed);
        BbFastLoad::SyncLoadingTipsTimer(next);
        BbSettings::Save();
        changed = true;
    } else if (desc.kind == ControlsRowKind::ItemHotkeyMode) {
        auto& s = BbSettings::Get();
        const bool next = !s.item_hotkey_use.load(std::memory_order_relaxed);
        s.item_hotkey_use.store(next, std::memory_order_relaxed);
        BbSettings::Save();
        changed = true;
    }
    if (changed) {
        if (desc.kind == ControlsRowKind::Vibration || desc.kind == ControlsRowKind::CameraSens ||
            desc.kind == ControlsRowKind::CameraX || desc.kind == ControlsRowKind::CameraY ||
            desc.kind == ControlsRowKind::AutoTarget || desc.kind == ControlsRowKind::CameraAdjust) {
            CommitActiveControlsNativeSettings();
        }
        if (is_slider) {
            PlayMenuSliderSound();
        } else {
            PlayMenuStepSound();
        }
    }
    if (refresh_whole_page) {
        RefreshControlsPage();
    } else {
        RefreshSlotTexts(slot);
        UpdateSlotRowDisplay(row, slot);
        if ((desc.kind == ControlsRowKind::CameraFov || desc.kind == ControlsRowKind::CameraDistance) &&
            active_controls_page) {
            Game<void (PS4_SYSV_ABI*)(void*)>(UpdatePageHelpBar)(active_controls_page);
        }
    }
}

// ---- Scrollable 9-item System -> Display Window ----
constexpr int GameAaEffectIdx = 4; // "effect_game_aa" in BbSettings::Effects
constexpr int FpsPresets[] = {0, 15, 30, 60, 72, 75, 90, 100, 120, 144, 165, 170, 180, 200, 240, 280, 300, 360, 480};
constexpr int FpsPresetCount = int(sizeof(FpsPresets) / sizeof(FpsPresets[0]));
constexpr int AnisoValues[] = {1, 4, 8, 16};
constexpr int AnisoValueCount = 4;

enum NativeAaMode : int {
    AaOff = 0,
    AaFxaa = 1,
    AaTaa = 2,
    AaDlaa = 3,
    AaDlaaCnn = 4,
    AaSmaa = 5,
    AaSmaaT2x = 6,
};

enum DisplayUpscalerChoice : int {
    DispUpOff = 0,
    DispUpDlss4 = 1,   // Preset K = 11 (DLSS 4.0 Transformer)
    DispUpDlss45M = 2, // Preset M = 13 (DLSS 4.5 2nd-Gen Transformer)
    DispUpDlss45L = 3, // Preset L = 12 (DLSS 4.5 2nd-Gen Transformer Ultra)
    DispUpDlss3 = 4,   // Preset F = 6 (DLSS 3.7 CNN Fast / Low Load)
    DispUpFsr31 = 5,
    DispUpFsr4 = 6,
    DispUpFsr411 = 7,
};

int disp_aspect = BbSettings::AspectAuto;
int disp_output_idx = 0;
int disp_aa_mode = AaOff;
DisplayUpscalerChoice disp_upscaler_choice = DispUpOff;
int disp_upscale_preset = BbSettings::NativeAA;
std::atomic<bool> display_heavy_dirty{false};
std::atomic<long long> display_heavy_dirty_ms{0};

void MarkDisplayHeavyDirty() {
    display_heavy_dirty_ms.store(NowSteadyMs(), std::memory_order_relaxed);
    display_heavy_dirty.store(true, std::memory_order_release);
}

void SyncDisplayStateFromSettings() {
    if (display_heavy_dirty.load(std::memory_order_acquire)) {
        return;
    }
    const auto& s = BbSettings::Get();
    disp_aspect = std::clamp(s.aspect.load(), 0, BbSettings::AspectCount - 1);
    menu_outputs = BbSettings::Outputs(disp_aspect);
    disp_output_idx = MenuOutputIndex(
        disp_aspect, BbSettings::NearestOutput(disp_aspect, BbSettings::UnpackSize(s.output_res.load())));
    const int up = std::clamp(s.upscaler.load(), 0, BbSettings::UpscalerCount - 1);
    const int dlss_p = s.dlss_preset.load();
    const int preset = std::clamp(s.preset.load(), 0, BbSettings::PresetCount - 1);

    disp_aa_mode = std::clamp(s.aa_mode.load(), 0, BbSettings::AaCount - 1);
    disp_upscale_preset = preset;
    if (up == BbSettings::UpscalerOff || up == BbSettings::UpscalerTaa) {
        disp_upscaler_choice = DispUpOff;
    } else if (up == BbSettings::UpscalerDlss) {
        disp_upscaler_choice = dlss_p == 13                           ? DispUpDlss45M
                               : dlss_p == 12                         ? DispUpDlss45L
                               : (dlss_p == 6 || dlss_p == 5 || dlss_p == 0) ? DispUpDlss3
                                                                      : DispUpDlss4;
    } else if (up == BbSettings::UpscalerFsr4) {
        disp_upscaler_choice = DispUpFsr4;
    } else if (up == BbSettings::UpscalerFsr411) {
        disp_upscaler_choice = DispUpFsr411;
    } else {
        disp_upscaler_choice = DispUpFsr31;
    }
}

int CurrentSharpnessStep() {
    const auto& s = BbSettings::Get();
    return s.sharpen
               ? std::clamp(int(std::lround(s.sharpness / SharpnessStep)), 1, SharpnessSteps - 1)
               : 0;
}

void SetSharpnessStep(int step, bool save = true) {
    auto& s = BbSettings::Get();
    step = std::clamp(step, 0, SharpnessSteps - 1);
    s.sharpen = step != 0;
    if (step != 0) {
        s.sharpness = step * SharpnessStep;
    }
    values[Sharpness] = step;
    applied[Sharpness] = step;
    bytes[Sharpness] = u8(step);
    if (save) {
        BbSettings::Save();
    }
}

int GetDisplayItemSliderValue(int item_idx) {
    if (item_idx == DispItemSharpness) {
        return CurrentSharpnessStep();
    }
    return -1;
}

bool IsDispTemporalMotionMode() noexcept {
    return disp_upscaler_choice != DispUpOff || disp_aa_mode == AaTaa ||
           disp_aa_mode == AaDlaa || disp_aa_mode == AaDlaaCnn ||
           disp_aa_mode == AaSmaaT2x ||
           BbSettings::EffectiveFrameGen() != BbSettings::FrameGenOff;
}

int BuildVisibleGraphicsList(int (&out)[GraphicsPageMaxItems]) {
    int n = 0;
    const bool show_motion = IsDispTemporalMotionMode();
    for (int id = GraphicsPageFirstItem; id < TotalDisplayItems; ++id) {
        if (id == DispItemObjectMotion && !show_motion) {
            continue;
        }
        out[n++] = id;
    }
    return n;
}

int ResolveDisplayItem(int slot) {
    if (!active_display_is_graphics) {
        return std::clamp(display_scroll + slot, 0, DisplayPageItemCount - 1);
    }
    int items[GraphicsPageMaxItems];
    const int cnt = BuildVisibleGraphicsList(items);
    return items[std::clamp(display_scroll + slot, 0, cnt - 1)];
}

bool CurrentDisplayHudEnabled() {
    if (const auto* opt = ActiveSystemOptions()) {
        return opt->hud_display != 0;
    }
    return BbSettings::Get().display_hud.load(std::memory_order_relaxed);
}

bool CurrentSubtitlesEnabled() {
    if (const auto* opt = ActiveSystemOptions()) {
        return opt->subtitles != 0;
    }
    return BbSettings::Get().subtitles.load(std::memory_order_relaxed);
}

void SetNativeDisplayHud(bool want_on, bool save_now) {
    auto& s = BbSettings::Get();
    auto* opt = ActiveSystemOptions();
    const bool prev_setting = s.display_hud.load(std::memory_order_relaxed);
    const bool prev_opt = opt ? (opt->hud_display != 0) : prev_setting;
    s.display_hud.store(want_on, std::memory_order_relaxed);
    s.native_chosen_mask.fetch_or(BbSettings::Values::NativeDisplayHud, std::memory_order_relaxed);
    if (opt) {
        opt->hud_display = want_on ? 1 : 0;
    }
    if (save_now && (prev_setting != want_on || prev_opt != want_on)) {
        BbSettings::Save();
        if (opt) {
            QueueNativeOptionsDiskSync(*opt);
            RequestNativeSaveFlag();
        }
    }
}

void SetNativeSubtitles(bool want_on, bool save_now) {
    auto& s = BbSettings::Get();
    auto* opt = ActiveSystemOptions();
    const bool prev_setting = s.subtitles.load(std::memory_order_relaxed);
    const bool prev_opt = opt ? (opt->subtitles != 0) : prev_setting;
    s.subtitles.store(want_on, std::memory_order_relaxed);
    s.native_chosen_mask.fetch_or(BbSettings::Values::NativeSubtitles, std::memory_order_relaxed);
    if (opt) {
        opt->subtitles = want_on ? 1 : 0;
    }
    if (save_now && (prev_setting != want_on || prev_opt != want_on)) {
        BbSettings::Save();
        if (opt) {
            QueueNativeOptionsDiskSync(*opt);
            RequestNativeSaveFlag();
        }
    }
}

bool IsDisplayInlineOnOffToggle(int item_idx) noexcept {
    // Strictly pure 2-state Off / On toggles use inline `< Off / On >` ComboBox arrows;
    // every 3+ choice option and non-On/Off selector opens the native pop-up box on Confirm.
    if (item_idx == DispItemHdr10 || item_idx == DispItemTrueBlack ||
        item_idx == DispItemDisplayHud || item_idx == DispItemSubtitles ||
        item_idx == DispItemObjectMotion || item_idx == DispItemUiUpscale ||
        item_idx == DispItemUiInterp) {
        return true;
    }
    if (item_idx == DispItemLowLatency) {
        return BbSettings::Get().low_latency_backend.load(std::memory_order_relaxed) ==
               BbSettings::LowLatencyBackendAmdAntiLag;
    }
    return false;
}

void SyncDisplaySlotSliderWidget(u8* row, int slot, bool is_focused,
                                 int* out_mouse_target = nullptr) {
    const int item_idx = ResolveDisplayItem(slot);
    const char16_t* combo_text =
        IsDisplayInlineOnOffToggle(item_idx) ? TextOf(DisplaySlotVal + u32(slot)) : nullptr;
    SyncPageSlotSliderWidget(active_display_page, row, slot, GetDisplayItemSliderValue(item_idx), is_focused,
                             combo_text, out_mouse_target);
}

std::vector<int> BuildFpsValuesList(int* out_cur_idx) {
    const auto& s = BbSettings::Get();
    const bool is_auto = s.fps_limit_auto.load(std::memory_order_relaxed);
    std::vector<int> vals;
    vals.reserve(MaxChoicesPerSlot);
    vals.push_back(-1); // Auto (Monitor Hz)
    for (int p : FpsPresets) {
        vals.push_back(p);
    }
    const int mon_hz = BbSettings::MonitorRefreshHz();
    if (mon_hz >= 30 && std::find(vals.begin(), vals.end(), mon_hz) == vals.end() &&
        int(vals.size()) < MaxChoicesPerSlot) {
        vals.push_back(mon_hz);
    }
    const int cur = std::max(0, BbFrameRate::Limit());
    if (!is_auto && cur > 0 && std::find(vals.begin(), vals.end(), cur) == vals.end() &&
        int(vals.size()) < MaxChoicesPerSlot) {
        vals.push_back(cur);
    }
    // Keep -1 (Auto) and 0 (Uncapped) at the front, sort positive FPS targets ascending.
    if (vals.size() > 2) {
        std::sort(vals.begin() + 2, vals.end());
    }
    int cur_idx = 0;
    if (!is_auto) {
        for (int i = 1; i < int(vals.size()); ++i) {
            if (vals[i] == cur) {
                cur_idx = i;
                break;
            }
        }
    }
    if (out_cur_idx) *out_cur_idx = cur_idx;
    return vals;
}

std::vector<int> BuildBackgroundFpsValuesList(int* out_cur_idx) {
    std::vector<int> vals;
    vals.reserve(MaxChoicesPerSlot);
    for (int p : FpsPresets) {
        vals.push_back(p); // 0 = Off, followed by 15, 30, 60, ...
    }
    const int cur = std::max(0, BbSettings::Get().background_fps_limit.load(std::memory_order_relaxed));
    if (cur > 0 && std::find(vals.begin(), vals.end(), cur) == vals.end() &&
        int(vals.size()) < MaxChoicesPerSlot) {
        vals.push_back(cur);
    }
    if (vals.size() > 1) {
        std::sort(vals.begin() + 1, vals.end());
    }
    int cur_idx = 0;
    for (int i = 0; i < int(vals.size()); ++i) {
        if (vals[i] == cur) {
            cur_idx = i;
            break;
        }
    }
    if (out_cur_idx) *out_cur_idx = cur_idx;
    return vals;
}

std::vector<DisplayUpscalerChoice> GetAvailableUpscalerChoices() {
    const auto& s = BbSettings::Get();
    std::vector<DisplayUpscalerChoice> choices = {DispUpOff};
    if (s.dlss_supported.load()) {
        choices.push_back(DispUpDlss45M);
        choices.push_back(DispUpDlss45L);
        choices.push_back(DispUpDlss4);
        choices.push_back(DispUpDlss3);
    }
    choices.push_back(DispUpFsr31);
    if (!s.dlss_supported.load() || disp_upscaler_choice == DispUpFsr4 || disp_upscaler_choice == DispUpFsr411) {
        if (s.fsr4_supported.load()) choices.push_back(DispUpFsr4);
        if (s.fsr411_supported.load()) choices.push_back(DispUpFsr411);
    }
    return choices;
}

void UpscalerChoiceLabels(DisplayUpscalerChoice c, const char*& out_en, const char*& out_ru) {
    switch (c) {
    case DispUpOff:
        out_en = "Off (Native 100%)";
        out_ru = "Выкл (Натив 100%)";
        break;
    case DispUpDlss45M:
        out_en = "DLSS 4.5 (Preset M)";
        out_ru = "DLSS 4.5 (Preset M)";
        break;
    case DispUpDlss45L:
        out_en = "DLSS 4.5 (Preset L)";
        out_ru = "DLSS 4.5 (Preset L)";
        break;
    case DispUpDlss4:
        out_en = "DLSS 4 (Preset K)";
        out_ru = "DLSS 4 (Preset K)";
        break;
    case DispUpDlss3:
        out_en = "DLSS 3.7 CNN (Fast)";
        out_ru = "DLSS 3.7 CNN (Быстрый)";
        break;
    case DispUpFsr4:
        out_en = "FSR 4";
        out_ru = "FSR 4";
        break;
    case DispUpFsr411:
        out_en = "FSR 4.1.1";
        out_ru = "FSR 4.1.1";
        break;
    case DispUpFsr31:
    default:
        out_en = "FSR 3.1";
        out_ru = "FSR 3.1";
        break;
    }
}

bool IsDispUpscalerDlss(DisplayUpscalerChoice c) noexcept {
    return c == DispUpDlss4 || c == DispUpDlss45M || c == DispUpDlss45L || c == DispUpDlss3;
}

void UpscalerModeLabels(int preset, const char*& out_en, const char*& out_ru) {
    switch (std::clamp(preset, int(BbSettings::NativeAA), int(BbSettings::UltraPerformance))) {
    case BbSettings::NativeAA:
        if (IsDispUpscalerDlss(disp_upscaler_choice)) {
            out_en = "Native 100% (DLAA)";
            out_ru = "Натив 100% (DLAA)";
        } else {
            out_en = "Native AA (100%)";
            out_ru = "Натив AA (100%)";
        }
        break;
    case BbSettings::Quality:
        out_en = "Quality (67% Scale)";
        out_ru = "Качество (67%)";
        break;
    case BbSettings::Balanced:
        out_en = "Balanced (58% Scale)";
        out_ru = "Баланс (58%)";
        break;
    case BbSettings::Performance:
        out_en = "Performance (50% Scale)";
        out_ru = "Производит. (50%)";
        break;
    case BbSettings::UltraPerformance:
    default:
        out_en = "Ultra Perf. (33% Scale)";
        out_ru = "Ультра-произв. (33%)";
        break;
    }
}

std::vector<int> BuildFrameGenModes(const BbSettings::Values& s) {
    std::vector<int> modes = {BbSettings::FrameGenOff};
    if (s.frame_generation_supported.load(std::memory_order_relaxed)) {
        modes.push_back(BbSettings::FrameGenFsr3);
        modes.push_back(BbSettings::FrameGenFsr3_3x);
        modes.push_back(BbSettings::FrameGenFsr3_4x);
    }
    if (s.dlssg_supported.load(std::memory_order_relaxed)) {
        const int max_multi = std::max(1, s.dlssg_max_multi_frame.load(std::memory_order_relaxed));
        modes.push_back(BbSettings::FrameGenDlss2x);
        if (max_multi >= 2) modes.push_back(BbSettings::FrameGenDlss3x);
        if (max_multi >= 3) modes.push_back(BbSettings::FrameGenDlss4x);
    }
    return modes;
}

void BuildDisplaySlotChoices(int slot, std::vector<u32>& out_choices, int& out_selected_idx) {
    out_choices.clear();
    out_selected_idx = 0;
    const int item_idx = ResolveDisplayItem(slot);
    const u32 base_id = DisplaySlotChoices + u32(slot * MaxChoicesPerSlot);
    const auto& s = BbSettings::Get();
    auto add_choice = [&](const char* en, const char* ru) {
        if (int(out_choices.size()) >= MaxChoicesPerSlot) return;
        const u32 id = base_id + u32(out_choices.size());
        SetDynamic(id, en, ru);
        out_choices.push_back(id);
    };

    if (item_idx == DispItemAspect) {
        const std::string group = BbSettings::AspectKey(BbSettings::ResolvedAspect(BbSettings::AspectAuto));
        add_choice(("Auto (" + group + ")").c_str(), ("Авто (" + group + ")").c_str());
        for (int a = BbSettings::AspectAuto + 1; a < BbSettings::AspectCount; ++a) {
            const char* k = BbSettings::AspectKey(a);
            add_choice(k, k);
        }
        out_selected_idx = std::clamp(disp_aspect, 0, int(out_choices.size()) - 1);
        return;
    }

    if (item_idx == DispItemResolution) {
        const int n = std::clamp(menu_outputs.count, 1, MaxChoicesPerSlot);
        for (int i = 0; i < n; ++i) {
            const auto o = MenuOutput(disp_aspect, i);
            const std::string txt = fmt::format("{} x {}", o.width, o.height);
            add_choice(txt.c_str(), txt.c_str());
        }
        out_selected_idx = std::clamp(disp_output_idx, 0, int(out_choices.size()) - 1);
        return;
    }

    if (item_idx == DispItemWindowMode) {
        add_choice("Fullscreen", "Полный экран");
        add_choice("Borderless Windowed", "Окно без рамки");
        add_choice("Windowed", "В окне");
        out_selected_idx = std::clamp(s.window_mode.load(), 0, BbSettings::WindowModeCount - 1);
        return;
    }

    if (item_idx == DispItemFpsLimit) {
        int cur_idx = 0;
        const std::vector<int> fps_vals = BuildFpsValuesList(&cur_idx);
        const int mon_hz = BbSettings::MonitorRefreshHz();
        const int fg_mult = BbSettings::FrameGenMultiplier(BbSettings::EffectiveFrameGen());
        const bool fg_ui = fg_mult > 1;
        for (int fps : fps_vals) {
            if (fps < 0) {
                if (fg_ui && mon_hz >= 60) {
                    const int base_hz = std::max(30, mon_hz / fg_mult);
                    const std::string en = fmt::format("Auto ({} -> {} Hz)", base_hz, base_hz * fg_mult);
                    const std::string ru = fmt::format("Авто ({} -> {} Гц)", base_hz, base_hz * fg_mult);
                    add_choice(en.c_str(), ru.c_str());
                } else {
                    const std::string en = mon_hz >= 30 ? fmt::format("Auto ({} Hz)", mon_hz) : "Auto";
                    const std::string ru = mon_hz >= 30 ? fmt::format("Авто ({} Гц)", mon_hz) : "Авто";
                    add_choice(en.c_str(), ru.c_str());
                }
            } else if (fps == 0) {
                add_choice("Uncapped", "Без лимита");
            } else if (fg_ui) {
                const int base_fps = (mon_hz >= 60 && fps >= mon_hz) ? std::max(30, fps / fg_mult) : fps;
                const std::string en = fmt::format("{} -> {} FPS", base_fps, base_fps * fg_mult);
                add_choice(en.c_str(), en.c_str());
            } else {
                bool is_preset = false;
                for (int p : FpsPresets) {
                    if (p == fps) is_preset = true;
                }
                const std::string en = is_preset ? fmt::format("{} FPS", fps) : fmt::format("{} FPS (Custom)", fps);
                const std::string ru = is_preset ? fmt::format("{} FPS", fps) : fmt::format("{} FPS (Свой)", fps);
                add_choice(en.c_str(), ru.c_str());
            }
        }
        out_selected_idx = std::clamp(cur_idx, 0, int(out_choices.size()) - 1);
        return;
    }

    if (item_idx == DispItemBackgroundFps) {
        int cur_idx = 0;
        const std::vector<int> bg_vals = BuildBackgroundFpsValuesList(&cur_idx);
        for (int fps : bg_vals) {
            if (fps <= 0) {
                add_choice("Off", "Выкл");
            } else {
                bool is_preset = false;
                for (int p : FpsPresets) {
                    if (p == fps) is_preset = true;
                }
                const std::string en = is_preset ? fmt::format("{} FPS", fps) : fmt::format("{} FPS (Custom)", fps);
                const std::string ru = is_preset ? fmt::format("{} FPS", fps) : fmt::format("{} FPS (Свой)", fps);
                add_choice(en.c_str(), ru.c_str());
            }
        }
        out_selected_idx = std::clamp(cur_idx, 0, int(out_choices.size()) - 1);
        return;
    }

    if (item_idx == DispItemVsync) {
        add_choice("Fast (Default)", "Быстрый (по умолч.)");
        add_choice("On", "Вкл");
        add_choice("Off", "Выкл");
        out_selected_idx = std::clamp(s.vsync_mode.load(), 0, BbSettings::VsyncModeCount - 1);
        return;
    }

    if (item_idx == DispItemLowLatency) {
        const int ll_backend = s.low_latency_backend.load(std::memory_order_relaxed);
        if (ll_backend == BbSettings::LowLatencyBackendNvReflex) {
            const int eff_ll = Vulkan::LowLatency::EffectiveMode(ll_backend, s.low_latency.load());
            if (BbSettings::IsDlssFrameGen(BbSettings::EffectiveFrameGen())) {
                add_choice("On", "Вкл");
                add_choice("On + Boost", "Вкл + Boost");
                out_selected_idx = (eff_ll == BbSettings::LowLatencyBoost) ? 1 : 0;
            } else {
                add_choice("Off", "Выкл");
                add_choice("On", "Вкл");
                add_choice("On + Boost", "Вкл + Boost");
                out_selected_idx = std::clamp(eff_ll, 0, BbSettings::LowLatencyCount - 1);
            }
        } else if (ll_backend == BbSettings::LowLatencyBackendAmdAntiLag) {
            add_choice("Off", "Выкл");
            add_choice("On", "Вкл");
            out_selected_idx = s.low_latency.load() != BbSettings::LowLatencyOff ? 1 : 0;
        } else {
            add_choice("Unavailable", "Недоступно");
            out_selected_idx = 0;
        }
        return;
    }

    if (item_idx == DispItemHdr10) {
        add_choice("Off", "Выкл");
        add_choice("On", "Вкл");
        out_selected_idx = s.hdr_output.load() ? 1 : 0;
        return;
    }

    if (item_idx == DispItemHdrPeak) {
        const float os_peak = s.display_hdr_peak_nits.load(std::memory_order_relaxed);
        const bool is_auto = !s.hdr_peak_chosen.load(std::memory_order_relaxed);
        const float cur = s.hdr_peak_nits.load(std::memory_order_relaxed);
        if (os_peak >= 300.0f) {
            const int d = int(std::lround(os_peak / 10.0f) * 10.0f);
            add_choice(fmt::format("Auto ({} nits)", d).c_str(),
                       fmt::format("Авто ({} нит)", d).c_str());
        } else {
            add_choice("Auto (1000 nits)", "Авто (1000 нит)");
        }
        int best = 0;
        float best_diff = 1e9f;
        for (int i = 1; i < kHdrPeakCount; ++i) {
            const std::string en = fmt::format("{} nits", kHdrPeakSteps[i]);
            const std::string ru = fmt::format("{} нит", kHdrPeakSteps[i]);
            add_choice(en.c_str(), ru.c_str());
            if (!is_auto) {
                const float diff = std::abs(float(kHdrPeakSteps[i]) - cur);
                if (diff < best_diff) {
                    best_diff = diff;
                    best = i;
                }
            }
        }
        out_selected_idx = is_auto ? 0 : best;
        return;
    }

    if (item_idx == DispItemHdrPaperWhite) {
        const float cur = s.hdr_paper_white.load(std::memory_order_relaxed);
        int best = 6; // 200 nits default
        float best_diff = 1e9f;
        for (int i = 0; i < kHdrPaperWhiteCount; ++i) {
            const std::string en = fmt::format("{} nits", kHdrPaperWhiteSteps[i]);
            const std::string ru = fmt::format("{} нит", kHdrPaperWhiteSteps[i]);
            add_choice(en.c_str(), ru.c_str());
            const float diff = std::abs(float(kHdrPaperWhiteSteps[i]) - cur);
            if (diff < best_diff) {
                best_diff = diff;
                best = i;
            }
        }
        out_selected_idx = best;
        return;
    }

    if (item_idx == DispItemHdrUi) {
        const float cur = s.hdr_ui_nits.load(std::memory_order_relaxed);
        int best = 6; // 200 nits default
        float best_diff = 1e9f;
        for (int i = 0; i < kHdrPaperWhiteCount; ++i) {
            const std::string en = fmt::format("{} nits", kHdrPaperWhiteSteps[i]);
            const std::string ru = fmt::format("{} нит", kHdrPaperWhiteSteps[i]);
            add_choice(en.c_str(), ru.c_str());
            const float diff = std::abs(float(kHdrPaperWhiteSteps[i]) - cur);
            if (diff < best_diff) {
                best_diff = diff;
                best = i;
            }
        }
        out_selected_idx = best;
        return;
    }

    if (item_idx == DispItemHdrBoost) {
        const float cur = s.hdr_highlight_boost.load(std::memory_order_relaxed);
        int best = 3; // High (100%) default
        float best_diff = 1e9f;
        for (int i = 0; i < kHdrBoostCount; ++i) {
            add_choice(kHdrBoostEn[i], kHdrBoostRu[i]);
            const float diff = std::abs(kHdrBoostSteps[i] - cur);
            if (diff < best_diff) {
                best_diff = diff;
                best = i;
            }
        }
        out_selected_idx = best;
        return;
    }

    if (item_idx == DispItemTrueBlack) {
        add_choice("Off", "Выкл");
        add_choice("On", "Вкл");
        out_selected_idx = s.true_black_hdr.load() ? 1 : 0;
        return;
    }

    if (item_idx == DispItemDisplayHud) {
        add_choice("Off", "Выкл");
        add_choice("On", "Вкл");
        out_selected_idx = CurrentDisplayHudEnabled() ? 1 : 0;
        return;
    }

    if (item_idx == DispItemSubtitles) {
        add_choice("Off", "Выкл");
        add_choice("On", "Вкл");
        out_selected_idx = CurrentSubtitlesEnabled() ? 1 : 0;
        return;
    }

    if (item_idx == DispItemPerfHud) {
        add_choice("Off", "Выкл");
        add_choice("Compact (F8)", "Компактный (F8)");
        add_choice("Detailed (F9)", "Подробный (F9)");
        if (!s.show_fps.load()) {
            out_selected_idx = 0;
        } else {
            out_selected_idx = s.show_additional_debug.load() ? 2 : 1;
        }
        return;
    }

    if (item_idx == DispItemAntiAliasing) {
        std::vector<int> modes = {AaOff, AaFxaa, AaSmaa, AaSmaaT2x, AaTaa};
        add_choice("Off", "Выкл");
        add_choice("FXAA", "FXAA");
        add_choice("SMAA 1x", "SMAA 1x");
        add_choice("SMAA T2x", "SMAA T2x");
        add_choice("TAA", "TAA");
        if (s.dlss_supported.load()) {
            modes.push_back(AaDlaa);
            modes.push_back(AaDlaaCnn);
            add_choice("DLAA 4 (Transformer)", "DLAA 4 (Трансформер)");
            add_choice("DLAA 3 (CNN Fast)", "DLAA 3 (CNN Быстрый)");
        }
        int sel = 0;
        for (int i = 0; i < int(modes.size()); ++i) {
            if (modes[i] == disp_aa_mode) sel = i;
        }
        out_selected_idx = sel;
        return;
    }

    if (item_idx == DispItemUpscaler) {
        const auto choices = GetAvailableUpscalerChoices();
        int sel = 0;
        for (int i = 0; i < int(choices.size()); ++i) {
            const char *en = nullptr, *ru = nullptr;
            UpscalerChoiceLabels(choices[i], en, ru);
            add_choice(en, ru);
            if (choices[i] == disp_upscaler_choice) sel = i;
        }
        out_selected_idx = sel;
        return;
    }

    if (item_idx == DispItemUpscalerMode) {
        for (int p = int(BbSettings::NativeAA); p <= int(BbSettings::UltraPerformance); ++p) {
            const char *en = nullptr, *ru = nullptr;
            UpscalerModeLabels(p, en, ru);
            add_choice(en, ru);
        }
        out_selected_idx =
            std::clamp(disp_upscale_preset, int(BbSettings::NativeAA), int(BbSettings::UltraPerformance));
        return;
    }

    if (item_idx == DispItemFrameGeneration) {
        const auto modes = BuildFrameGenModes(s);
        if (modes.size() > 1) {
            const int eff = BbSettings::EffectiveFrameGen();
            int sel = 0;
            for (int i = 0; i < int(modes.size()); ++i) {
                add_choice(BbSettings::FrameGenLabel(modes[i], false),
                           BbSettings::FrameGenLabel(modes[i], true));
                if (modes[i] == eff) sel = i;
            }
            out_selected_idx = sel;
        } else {
            add_choice("Unavailable", "Недоступно");
            out_selected_idx = 0;
        }
        return;
    }

    if (item_idx == DispItemObjectMotion) {
        add_choice("Off", "Выкл");
        add_choice("On", "Вкл");
        out_selected_idx = s.object_motion.load(std::memory_order_relaxed) ? 1 : 0;
        return;
    }

    if (item_idx == DispItemTextureQuality) {
        add_choice("Default", "Стандарт");
        add_choice("Medium", "Среднее");
        add_choice("Low", "Низкое");
        add_choice("Very Low", "Очень низкое");
        out_selected_idx = std::clamp(s.texture_quality.load(), 0, 3);
        return;
    }

    if (item_idx == DispItemShadowQuality) {
        add_choice("Off", "Выкл");
        add_choice("Low", "Низкое");
        add_choice("Default", "Стандарт");
        add_choice("High", "Высокое");
        add_choice("Ultra", "Ультра");
        out_selected_idx = std::clamp(s.shadow_quality.load(), 0, 4);
        return;
    }

    if (item_idx == DispItemAnisotropic) {
        add_choice("Off", "Выкл");
        add_choice("4x (Medium)", "4x (Средняя)");
        add_choice("8x (High)", "8x (Высокая)");
        add_choice("16x (Ultra)", "16x (Ультра)");
        const int aniso = s.anisotropic.load();
        out_selected_idx = aniso >= 16 ? 3 : aniso >= 8 ? 2 : aniso >= 4 ? 1 : 0;
        return;
    }

    if (item_idx == DispItemModelLod) {
        add_choice("Highest", "Максимальная");
        add_choice("Default", "Стандарт");
        add_choice("Lower", "Ниже");
        add_choice("Lowest", "Минимальная");
        const int lod = s.model_lod.load();
        out_selected_idx = lod <= -2 ? 0 : lod == 0 ? 1 : lod == 1 ? 2 : 3;
        return;
    }

    if (item_idx == DispItemDistantCharacters) {
        add_choice("Default", "По умолчанию");
        add_choice("Smooth", "Плавно");
        out_selected_idx = s.distant_characters_smooth.load() ? 1 : 0;
        return;
    }

    if (item_idx == DispItemUiUpscale) {
        add_choice("Off", "Выкл");
        add_choice("On (AI / SDF 2x-4x)", "Вкл (AI / SDF 2x-4x)");
        out_selected_idx = s.ui_upscale.load() ? 1 : 0;
        return;
    }

    if (item_idx == DispItemUiInterp) {
        add_choice("Off", "Выкл");
        add_choice("On", "Вкл");
        out_selected_idx = s.ui_interp.load() ? 1 : 0;
        return;
    }

    if (item_idx == DispItemClothPhysics) {
        add_choice("Classic", "Классическая");
        add_choice("Native Smooth", "Плавная (любой FPS)");
        add_choice("Enhanced (XPBD)", "Улучшенная (XPBD)");
        const auto cur_mode = BbClothExp::GetMode();
        out_selected_idx = (cur_mode == BbClothExp::ClothExpMode::XpbdEnhanced) ? 2
                         : (cur_mode == BbClothExp::ClothExpMode::LocalFp64)    ? 1
                                                                                : 0;
    }
}

void RefreshDisplaySlotTexts(int slot) {
    const int item_idx = ResolveDisplayItem(slot);
    const u32 name_id = DisplaySlotName + u32(slot);
    const u32 help_id = DisplaySlotHelp + u32(slot);
    const u32 val_id = DisplaySlotVal + u32(slot);
    const auto& s = BbSettings::Get();

    if (item_idx == DispItemAspect) {
        SetDynamic(name_id, "Aspect Ratio", "Соотношение сторон");
        SetDynamic(help_id,
                   "Of the final frame: wider sees more to the sides, the UI keeps to the screen edges",
                   "Готового кадра: шире — больше видно по бокам, интерфейс у краёв экрана");
        if (disp_aspect == BbSettings::AspectAuto) {
            const std::string group = BbSettings::AspectKey(BbSettings::ResolvedAspect(BbSettings::AspectAuto));
            SetDynamic(val_id, ("Auto (" + group + ")").c_str(), ("Авто (" + group + ")").c_str());
        } else {
            const char* k = BbSettings::AspectKey(disp_aspect);
            SetDynamic(val_id, k, k);
        }
        return;
    }

    if (item_idx == DispItemResolution) {
        SetDynamic(name_id, "Resolution", "Разрешение");
        SetDynamic(help_id, "Size of the final frame and UI (applies live without restart)",
                   "Размер готового кадра и интерфейса (применяется сразу без перезапуска)");
        const auto o = MenuOutput(disp_aspect, disp_output_idx);
        const std::string txt = fmt::format("{} x {}", o.width, o.height);
        SetDynamic(val_id, txt.c_str(), txt.c_str());
        return;
    }

    if (item_idx == DispItemWindowMode) {
        SetDynamic(name_id, "Window Mode", "Режим экрана");
        SetDynamic(help_id,
                   "Fullscreen, Borderless Windowed or Windowed mode (applies live, Alt+Enter toggles)",
                   "Полный экран, окно без рамки или оконный режим (применяется сразу, Alt+Enter)");
        const int wm = std::clamp(s.window_mode.load(), 0, BbSettings::WindowModeCount - 1);
        if (wm == BbSettings::WindowModeFullscreen) {
            SetDynamic(val_id, "Fullscreen", "Полный экран");
        } else if (wm == BbSettings::WindowModeBorderless) {
            SetDynamic(val_id, "Borderless Windowed", "Окно без рамки");
        } else {
            SetDynamic(val_id, "Windowed", "В окне");
        }
        return;
    }

    if (item_idx == DispItemFpsLimit) {
        SetDynamic(name_id, "FPS Limit", "Лимит FPS");
        SetDynamic(help_id,
                   "FPS limit: Auto (monitor Hz), Uncapped, or fixed cap (shows Base -> FG with Frame Gen)",
                   "Лимит FPS: Авто (герцовка экрана), без лимита или точный (с FG: База -> Выход)");
        const int fps = BbFrameRate::Limit();
        const int mon_hz = BbSettings::MonitorRefreshHz();
        const int fg_mult = BbSettings::FrameGenMultiplier(BbSettings::EffectiveFrameGen());
        const bool fg_ui = fg_mult > 1;
        if (s.fps_limit_auto.load(std::memory_order_relaxed)) {
            if (fg_ui && mon_hz >= 60) {
                const int base_hz = std::max(30, mon_hz / fg_mult);
                const std::string en = fmt::format("Auto ({} -> {} Hz)", base_hz, base_hz * fg_mult);
                const std::string ru = fmt::format("Авто ({} -> {} Гц)", base_hz, base_hz * fg_mult);
                SetDynamic(val_id, en.c_str(), ru.c_str());
            } else {
                const std::string en = mon_hz >= 30 ? fmt::format("Auto ({} Hz)", mon_hz) : "Auto";
                const std::string ru = mon_hz >= 30 ? fmt::format("Авто ({} Гц)", mon_hz) : "Авто";
                SetDynamic(val_id, en.c_str(), ru.c_str());
            }
        } else if (fps <= 0) {
            SetDynamic(val_id, "Uncapped", "Без лимита");
        } else if (fg_ui) {
            const int base_fps = (mon_hz >= 60 && fps >= mon_hz) ? std::max(30, fps / fg_mult) : fps;
            const std::string txt = fmt::format("{} -> {} FPS", base_fps, base_fps * fg_mult);
            SetDynamic(val_id, txt.c_str(), txt.c_str());
        } else {
            bool is_preset = false;
            for (int p : FpsPresets) {
                if (p == fps) is_preset = true;
            }
            const std::string en = is_preset ? fmt::format("{} FPS", fps) : fmt::format("{} FPS (Custom)", fps);
            const std::string ru = is_preset ? fmt::format("{} FPS", fps) : fmt::format("{} FPS (Свой)", fps);
            SetDynamic(val_id, en.c_str(), ru.c_str());
        }
        return;
    }

    if (item_idx == DispItemBackgroundFps) {
        SetDynamic(name_id, "Background FPS", "Фоновый FPS");
        SetDynamic(help_id,
                   "Frame rate limit when the game window is unfocused or minimized (Off uses FPS Limit; applies live)",
                   "Лимит кадров, когда окно игры не в фокусе или свёрнуто (Выкл — как Лимит FPS; применяется сразу)");
        const int bg_fps = std::max(0, s.background_fps_limit.load(std::memory_order_relaxed));
        if (bg_fps <= 0) {
            SetDynamic(val_id, "Off", "Выкл");
        } else {
            bool is_preset = false;
            for (int p : FpsPresets) {
                if (p == bg_fps) is_preset = true;
            }
            const std::string en = is_preset ? fmt::format("{} FPS", bg_fps) : fmt::format("{} FPS (Custom)", bg_fps);
            const std::string ru = is_preset ? fmt::format("{} FPS", bg_fps) : fmt::format("{} FPS (Свой)", bg_fps);
            SetDynamic(val_id, en.c_str(), ru.c_str());
        }
        return;
    }

    if (item_idx == DispItemVsync) {
        SetDynamic(name_id, "VSync", "Вертикальная синхронизация");
        SetDynamic(help_id,
                   "Fast (no tearing/drops), On (VSync), Off (lowest latency, best for G-Sync/FreeSync)",
                   "Быстрый (без разрывов и провалов), Вкл (VSync), Выкл (мин. задержка, для G-Sync/FreeSync)");
        const int vs = std::clamp(s.vsync_mode.load(), 0, BbSettings::VsyncModeCount - 1);
        if (vs == BbSettings::VsyncOn) {
            SetDynamic(val_id, "On", "Вкл");
        } else if (vs == BbSettings::VsyncOff) {
            SetDynamic(val_id, "Off", "Выкл");
        } else {
            SetDynamic(val_id, "Fast (Default)", "Быстрый (по умолч.)");
        }
        return;
    }

    if (item_idx == DispItemLowLatency) {
        const int ll_backend = s.low_latency_backend.load(std::memory_order_relaxed);
        if (ll_backend == BbSettings::LowLatencyBackendNvReflex) {
            SetDynamic(name_id, "NVIDIA Reflex", "NVIDIA Reflex");
            SetDynamic(help_id,
                       "Reduces input latency when GPU-bound (On) and keeps GPU boost clocks steady (On + Boost)",
                       "Снижает задержку ввода при высокой нагрузке GPU (Вкл) и удерживает частоты (Вкл + Boost)");
            const int ll = Vulkan::LowLatency::EffectiveMode(ll_backend, s.low_latency.load());
            if (ll == BbSettings::LowLatencyBoost) {
                SetDynamic(val_id, "On + Boost", "Вкл + Boost");
            } else if (ll == BbSettings::LowLatencyOn) {
                SetDynamic(val_id, "On", "Вкл");
            } else {
                SetDynamic(val_id, "Off", "Выкл");
            }
        } else if (ll_backend == BbSettings::LowLatencyBackendAmdAntiLag) {
            SetDynamic(name_id, "AMD Anti-Lag 2", "AMD Anti-Lag 2");
            SetDynamic(help_id,
                       "Reduces input latency on AMD GPUs when GPU-bound (applies live)",
                       "Снижает задержку ввода на видеокартах AMD при высокой нагрузке GPU (применяется сразу)");
            if (s.low_latency.load() != BbSettings::LowLatencyOff) {
                SetDynamic(val_id, "On", "Вкл");
            } else {
                SetDynamic(val_id, "Off", "Выкл");
            }
        } else {
            SetDynamic(name_id, "Low Latency", "Низкая задержка");
            SetDynamic(help_id,
                       "Requires NVIDIA Reflex (VK_NV_low_latency2) or AMD Anti-Lag 2 (VK_AMD_anti_lag)",
                       "Требуется поддержка NVIDIA Reflex (VK_NV_low_latency2) или AMD Anti-Lag 2 (VK_AMD_anti_lag)");
            SetDynamic(val_id, "Unavailable", "Недоступно");
        }
        return;
    }

    if (item_idx == DispItemHdr10) {
        SetDynamic(name_id, "Native HDR10 (PQ)", "Настоящий HDR10 (PQ)");
        SetDynamic(help_id,
                   "True 16-bit Pre-Tonemap HDR10 (Rec.2020 PQ) output with pure 2.2 OLED blacks (enable HDR in OS)",
                   "Настоящий 16-битный HDR10 (Rec.2020 PQ) с глубоким чёрным 2.2 для OLED (включи HDR в ОС)");
        SetDynamic(val_id, s.hdr_output.load() ? "On" : "Off", s.hdr_output.load() ? "Вкл" : "Выкл");
        return;
    }

    if (item_idx == DispItemHdrPeak) {
        SetDynamic(name_id, "HDR Peak Brightness", "Пиковая яркость HDR");
        SetDynamic(help_id,
                   "Maximum HDR10 highlight brightness in nits — set to your display's peak (e.g. 1000 nits on OLED)",
                   "Максимальная пиковая яркость HDR10 в нитах — выбери пик своего экрана (напр., 1000 нит на OLED)");
        const int nits = int(std::lround(s.hdr_peak_nits.load(std::memory_order_relaxed)));
        const bool is_auto = !s.hdr_peak_chosen.load(std::memory_order_relaxed);
        const std::string en = is_auto ? fmt::format("Auto ({} nits)", nits)
                                       : fmt::format("{} nits", nits);
        const std::string ru = is_auto ? fmt::format("Авто ({} нит)", nits)
                                       : fmt::format("{} нит", nits);
        SetDynamic(val_id, en.c_str(), ru.c_str());
        return;
    }

    if (item_idx == DispItemHdrPaperWhite) {
        SetDynamic(name_id, "HDR Paper White", "Базовый белый HDR");
        SetDynamic(help_id,
                   "Overall 3D scene diffuse white level in nits (independent of Peak Brightness and UI Brightness)",
                   "Базовая яркость 3D-сцены в нитах (независимо от пиковой яркости и яркости интерфейса)");
        const int nits = int(std::lround(s.hdr_paper_white.load(std::memory_order_relaxed)));
        const std::string en = fmt::format("{} nits", nits);
        const std::string ru = fmt::format("{} нит", nits);
        SetDynamic(val_id, en.c_str(), ru.c_str());
        return;
    }

    if (item_idx == DispItemHdrUi) {
        SetDynamic(name_id, "HDR UI Brightness", "Яркость интерфейса HDR");
        SetDynamic(help_id,
                   "HUD, menus, and text brightness in nits (independent of 3D scene Paper White and Peak Brightness)",
                   "Отдельная яркость HUD, меню и текста в нитах (независимо от сцены и пиковой яркости)");
        const int nits = int(std::lround(s.hdr_ui_nits.load(std::memory_order_relaxed)));
        const std::string en = fmt::format("{} nits", nits);
        const std::string ru = fmt::format("{} нит", nits);
        SetDynamic(val_id, en.c_str(), ru.c_str());
        return;
    }

    if (item_idx == DispItemHdrBoost) {
        SetDynamic(name_id, "HDR Highlight Boost", "Усиление ярких огней HDR");
        SetDynamic(help_id,
                   "Boosts moonlight, torches, candles, and bonfires toward Peak Brightness without lifting shadows or UI",
                   "Усиливает луну, факелы, свечи и костры до пиковой яркости экрана без засвета теней и UI");
        const float cur = s.hdr_highlight_boost.load(std::memory_order_relaxed);
        int best = 3;
        float best_diff = 1e9f;
        for (int i = 0; i < kHdrBoostCount; ++i) {
            const float diff = std::abs(kHdrBoostSteps[i] - cur);
            if (diff < best_diff) {
                best_diff = diff;
                best = i;
            }
        }
        SetDynamic(val_id, kHdrBoostEn[best], kHdrBoostRu[best]);
        return;
    }

    if (item_idx == DispItemTrueBlack) {
        SetDynamic(name_id, "True Black & Vibrance", "Глубокий чёрный и сочность");
        SetDynamic(help_id,
                   "Removes 2015 PS4 LCD grey black-floor haze after 3D LUT + subtle vibrance",
                   "Убирает серую пелену старых LCD 2015 года после 3D LUT и добавляет сочность");
        SetDynamic(val_id, s.true_black_hdr.load() ? "On" : "Off", s.true_black_hdr.load() ? "Вкл" : "Выкл");
        return;
    }

    if (item_idx == DispItemDisplayHud) {
        const bool on = CurrentDisplayHudEnabled();
        SetDynamic(name_id, "Display HUD", "Отобр. инф. панель");
        SetDynamic(help_id,
                   "Turn the in-game HUD ON/OFF (health, stamina, equipped items, Blood Echoes)",
                   "Вкл./выкл. игровую информационную панель (HP, выносливость, предметы, отголоски крови)");
        SetDynamic(val_id, on ? "On" : "Off", on ? "Вкл" : "Выкл");
        return;
    }

    if (item_idx == DispItemSubtitles) {
        const bool on = CurrentSubtitlesEnabled();
        SetDynamic(name_id, "Subtitles", "Субтитры");
        SetDynamic(help_id,
                   "Turn dialogue subtitles ON/OFF",
                   "Вкл./выкл. субтитры в диалогах");
        SetDynamic(val_id, on ? "On" : "Off", on ? "Вкл" : "Выкл");
        return;
    }

    if (item_idx == DispItemPerfHud) {
        SetDynamic(name_id, "Performance Overlay", "Счётчик FPS / мониторинг");
        SetDynamic(help_id,
                   "Show live FPS and CPU/GPU performance overlay in the corner (hotkeys: F8 / F9)",
                   "Показать счётчик FPS и нагрузку CPU/GPU в углу экрана (горячие клавиши: F8 / F9)");
        if (!s.show_fps.load()) {
            SetDynamic(val_id, "Off", "Выкл");
        } else if (s.show_additional_debug.load()) {
            SetDynamic(val_id, "Detailed (F9)", "Подробный (F9)");
        } else {
            SetDynamic(val_id, "Compact (F8)", "Компактный (F8)");
        }
        return;
    }

    if (item_idx == DispItemAntiAliasing) {
        SetDynamic(name_id, "Anti-Aliasing", "Сглаживание");
        SetDynamic(help_id,
                   "Anti-Aliasing mode when Upscaler is Off (Off / FXAA / SMAA 1x / SMAA T2x / TAA / DLAA 4 / DLAA 3)",
                   "Сглаживание при выключенном апскейлере (Выкл / FXAA / SMAA 1x / SMAA T2x / TAA / DLAA 4 / DLAA 3)");
        if (disp_aa_mode == AaOff) {
            SetDynamic(val_id, "Off", "Выкл");
        } else if (disp_aa_mode == AaFxaa) {
            SetDynamic(val_id, "FXAA", "FXAA");
        } else if (disp_aa_mode == AaSmaa) {
            SetDynamic(val_id, "SMAA 1x", "SMAA 1x");
        } else if (disp_aa_mode == AaSmaaT2x) {
            SetDynamic(val_id, "SMAA T2x", "SMAA T2x");
        } else if (disp_aa_mode == AaTaa) {
            SetDynamic(val_id, "TAA", "TAA");
        } else if (disp_aa_mode == AaDlaaCnn) {
            SetDynamic(val_id, "DLAA 3 (CNN Fast)", "DLAA 3 (CNN Быстрый)");
        } else {
            SetDynamic(val_id, "DLAA 4 (Transformer)", "DLAA 4 (Трансформер)");
        }
        return;
    }

    if (item_idx == DispItemUpscaler) {
        SetDynamic(name_id, "Upscaler", "Апскейлер");
        SetDynamic(help_id,
                   "Super-resolution upscaler (Off = Native 100%; DLSS 4.5/4/3.7, FSR 3.1 / FSR 4)",
                   "Апскейлер (Выкл = Натив 100%; DLSS 4.5/4/3.7, FSR 3.1 / FSR 4)");
        const char *en = nullptr, *ru = nullptr;
        UpscalerChoiceLabels(disp_upscaler_choice, en, ru);
        SetDynamic(val_id, en, ru);
        return;
    }

    if (item_idx == DispItemUpscalerMode) {
        SetDynamic(name_id, "Upscaler Mode", "Режим апскейлера");
        SetDynamic(help_id,
                   IsDispUpscalerDlss(disp_upscaler_choice)
                       ? "3D render scale: Native 100% (DLAA), Quality (67%), Balanced (58%), Performance (50%), Ultra Perf. (33%)"
                       : "3D render scale: Native AA (100%), Quality (67%), Balanced (58%), Performance (50%), Ultra Perf. (33%)",
                   IsDispUpscalerDlss(disp_upscaler_choice)
                       ? "Масштаб 3D-рендера: Натив 100% (DLAA), Качество (67%), Баланс (58%), Производ. (50%), Ультра (33%)"
                       : "Масштаб 3D-рендера: Натив AA (100%), Качество (67%), Баланс (58%), Производ. (50%), Ультра (33%)");
        const char *p_en = nullptr, *p_ru = nullptr;
        UpscalerModeLabels(disp_upscale_preset, p_en, p_ru);
        SetDynamic(val_id, p_en, p_ru);
        return;
    }

    if (item_idx == DispItemSharpness) {
        SetDynamic(name_id, "Sharpness (RCAS)", "Резкость (RCAS)");
        SetDynamic(help_id, "Contrast-adaptive sharpening (RCAS): 0 off, 10 strongest (Left/Right)",
                   "Адаптивная резкость (RCAS): 0 выкл, 10 сильнее всего (Влево/Вправо)");
        const int step = CurrentSharpnessStep();
        const std::string txt = fmt::format("{}", step);
        SetDynamic(val_id, txt.c_str(), txt.c_str());
        return;
    }

    if (item_idx == DispItemFrameGeneration) {
        SetDynamic(name_id, "Frame Generation", "Генерация кадров");
        const auto modes = BuildFrameGenModes(s);
        if (modes.size() > 1) {
            SetDynamic(help_id,
                       "Frame generation: FSR 3.1 2x-4x (any GPU) or DLSS 2x-4x (RTX 40/50+, auto-Reflex)",
                       "Генерация кадров: FSR 3.1 2x-4x (любая GPU) или DLSS 2x-4x (RTX 40/50+, Reflex)");
            const int eff = BbSettings::EffectiveFrameGen();
            SetDynamic(val_id, BbSettings::FrameGenLabel(eff, false),
                       BbSettings::FrameGenLabel(eff, true));
        } else {
            SetDynamic(help_id,
                       "Requires a Vulkan GPU supporting FSR 3.1 compute or NVIDIA RTX 40+ for DLSS-G",
                       "Требуется видеокарта с поддержкой FSR 3.1 или NVIDIA RTX 40+ для DLSS-G");
            SetDynamic(val_id, "Unavailable", "Недоступно");
        }
        return;
    }

    if (item_idx == DispItemObjectMotion) {
        SetDynamic(name_id, "Character Motion Vectors", "Векторы движения персонажей");
        SetDynamic(
            help_id,
            "Accurate motion vectors for characters, cloaks, and weapons to eliminate ghosting "
            "in DLSS, DLAA, FSR, TAA, SMAA T2x, and Frame Generation (applies live; Off saves ~130 MB VRAM)",
            "Точные векторы движения персонажей, плащей и оружия без шлейфов в DLSS, DLAA, FSR, "
            "TAA, SMAA T2x и генерации кадров (применяется сразу; Выкл экономит ~130 МБ VRAM)");
        const bool on = s.object_motion.load(std::memory_order_relaxed);
        SetDynamic(val_id, on ? "On" : "Off", on ? "Вкл" : "Выкл");
        return;
    }

    if (item_idx == DispItemTextureQuality) {
        SetDynamic(name_id, "Texture Quality", "Качество текстур");
        SetDynamic(help_id,
                   "Texture resolution: Default, Medium, Low, or Very Low (applies live, saves up to ~1 GB VRAM)",
                   "Качество текстур: Стандарт, Среднее, Низкое, Очень низкое (сразу, экономит до ~1 ГБ VRAM)");
        const int tq = std::clamp(s.texture_quality.load(), 0, 3);
        if (tq == 0) {
            SetDynamic(val_id, "Default", "Стандарт");
        } else if (tq == 1) {
            SetDynamic(val_id, "Medium", "Среднее");
        } else if (tq == 2) {
            SetDynamic(val_id, "Low", "Низкое");
        } else {
            SetDynamic(val_id, "Very Low", "Очень низкое");
        }
        return;
    }

    if (item_idx == DispItemShadowQuality) {
        SetDynamic(name_id, "Shadow Quality", "Качество теней");
        SetDynamic(help_id,
                   "Shadow resolution (Off / 1K / 4K / 6K / 8K) & dynamic budget. Off disables all shadows (AO stays)",
                   "Разрешение теней (Выкл / 1K / 4K / 6K / 8K). «Выкл» убирает все тени (AO отдельно) — сразу");
        const int sq = std::clamp(s.shadow_quality.load(), 0, 4);
        if (sq == 0) {
            SetDynamic(val_id, "Off", "Выкл");
        } else if (sq == 1) {
            SetDynamic(val_id, "Low", "Низкое");
        } else if (sq == 2) {
            SetDynamic(val_id, "Default", "Стандарт");
        } else if (sq == 3) {
            SetDynamic(val_id, "High", "Высокое");
        } else {
            SetDynamic(val_id, "Ultra", "Ультра");
        }
        return;
    }

    if (item_idx == DispItemAnisotropic) {
        SetDynamic(name_id, "Anisotropic Filtering", "Фильтрация текстур");
        SetDynamic(help_id,
                   "Sharpens ground, cobblestones and wall textures at oblique angles (applies live)",
                   "Чёткость текстур брусчатки, земли и стен под острым углом (применяется мгновенно)");
        const int aniso = s.anisotropic.load();
        if (aniso >= 16) {
            SetDynamic(val_id, "16x (Ultra)", "16x (Ультра)");
        } else if (aniso >= 8) {
            SetDynamic(val_id, "8x (High)", "8x (Высокая)");
        } else if (aniso >= 4) {
            SetDynamic(val_id, "4x (Medium)", "4x (Средняя)");
        } else {
            SetDynamic(val_id, "Off", "Выкл");
        }
        return;
    }

    if (item_idx == DispItemModelLod) {
        SetDynamic(name_id, "Model Detail (LOD)", "Детализация моделей");
        SetDynamic(help_id, "Level of detail distance for 3D models and geometry (applies live)",
                   "Дальность максимальной детализации 3D-моделей (применяется мгновенно)");
        const int lod = s.model_lod.load();
        if (lod <= -2) {
            SetDynamic(val_id, "Highest", "Максимальная");
        } else if (lod == 0) {
            SetDynamic(val_id, "Default", "Стандарт");
        } else if (lod == 1) {
            SetDynamic(val_id, "Lower", "Ниже");
        } else {
            SetDynamic(val_id, "Lowest", "Минимальная");
        }
        return;
    }

    if (item_idx == DispItemDistantCharacters) {
        SetDynamic(name_id, "Distant Characters", "Дальние персонажи");
        SetDynamic(help_id,
                   "Smooth animates distant on-screen enemies every frame in solo (auto-Default in co-op; live)",
                   "Плавно обновляет дальних врагов в кадре каждый кадр в соло (в коопе авто-стандарт; сразу)");
        if (s.distant_characters_smooth.load()) {
            SetDynamic(val_id, "Smooth", "Плавно");
        } else {
            SetDynamic(val_id, "Default", "По умолчанию");
        }
        return;
    }

    if (item_idx == DispItemUiUpscale) {
        SetDynamic(name_id, "UI & Icons Upscale", "Апскейл иконок и UI");
        SetDynamic(help_id,
                   "2x/4x GPU Super-Resolution (SDF + De-Block + Edge Reconstruction) for logos, icons & HUD (applies live)",
                   "2x/4x апскейл логотипа, иконок оружия/брони/предметов и HUD на видеокарте (применяется мгновенно)");
        if (s.ui_upscale.load()) {
            SetDynamic(val_id, "On (AI / SDF 2x-4x)", "Вкл (AI / SDF 2x-4x)");
        } else {
            SetDynamic(val_id, "Off", "Выкл");
        }
        return;
    }

    if (item_idx == DispItemUiInterp) {
        SetDynamic(name_id, "Smooth High-FPS UI", "Плавный интерфейс (High-FPS)");
        SetDynamic(help_id,
                   "Interpolates 30 FPS menus, cursor glows, boss banners & HUD bars to monitor Hz (live)",
                   "Интерполирует 30 FPS меню, курсор, баннеры и полоски HUD под частоту экрана (сразу)");
        if (s.ui_interp.load()) {
            SetDynamic(val_id, "On", "Вкл");
        } else {
            SetDynamic(val_id, "Off", "Выкл");
        }
        return;
    }

    if (item_idx == DispItemClothPhysics) {
        SetDynamic(name_id, "Cloth Physics", "Физика ткани");
        SetDynamic(help_id,
                   "Cloth physics: Enhanced XPBD (default, any-FPS), Native Smooth, or Classic (live)",
                   "Физика ткани: Улучшенная XPBD (по умолч., любой FPS), Плавная или Классическая");
        const auto cur_mode = BbClothExp::GetMode();
        if (cur_mode == BbClothExp::ClothExpMode::XpbdEnhanced) {
            SetDynamic(val_id, "Enhanced (XPBD)", "Улучшенная (XPBD)");
        } else if (cur_mode == BbClothExp::ClothExpMode::LocalFp64) {
            SetDynamic(val_id, "Native Smooth", "Плавная (любой FPS)");
        } else {
            SetDynamic(val_id, "Classic", "Классическая");
        }
    }
}

void UpdateDisplaySlotRowDisplay(u8* row, int slot) {
    if (!row) return;
    const int item_idx = ResolveDisplayItem(slot);
    if (item_idx == DispItemSharpness) {
        const std::vector<u32> single = {DisplaySlotVal + u32(slot), DisplaySlotVal + u32(slot)};
        PopulateSelectRowChoices(row, FirstDisplaySlot + slot, single, 0);
    } else {
        std::vector<u32> choice_ids;
        int selected_idx = 0;
        BuildDisplaySlotChoices(slot, choice_ids, selected_idx);
        PopulateSelectRowChoices(row, FirstDisplaySlot + slot, choice_ids, selected_idx);
    }
    const int sel = GetSelectedDisplayRow();
    SyncDisplaySlotSliderWidget(row, slot, slot == sel);
}

void RefreshDisplayPage() {
    const int slot_cnt = ActiveDisplaySlotCount();
    display_scroll = std::clamp(display_scroll, 0, ActiveDisplayMaxScroll());
    for (int slot = 0; slot < slot_cnt; ++slot) {
        RefreshDisplaySlotTexts(slot);
    }
    if (!ValidateActivePageRows(active_display_page, slot_cnt, &values[FirstDisplaySlot],
                                display_slot_rows)) {
        return;
    }
    u8* const rows_begin = *reinterpret_cast<u8**>(active_display_page + 0xe58);
    for (int slot = 0; slot < slot_cnt; ++slot) {
        u8* const entry = rows_begin + slot * 0x90;
        *reinterpret_cast<const char16_t**>(entry + 0x00) = TextOf(DisplaySlotName + u32(slot));
        *reinterpret_cast<const char16_t**>(entry + 0x40) = TextOf(DisplaySlotHelp + u32(slot));
    }
    Game<void (PS4_SYSV_ABI*)(void*)>(ListDraw)(active_display_page + 0xa70);
    Game<void (PS4_SYSV_ABI*)(void*)>(UpdatePageHelpBar)(active_display_page);
    for (int slot = 0; slot < slot_cnt; ++slot) {
        UpdateDisplaySlotRowDisplay(display_slot_rows[slot], slot);
    }
    BbMenuEngine::SyncPortScrollBar(
        active_display_page + BbMenuEngine::OptionPageLayout::kRootMovieClip, image_base,
        display_scroll, slot_cnt, ActiveDisplayItemCount());
}

void InitDisplayOrGraphicsPage(void* page, bool is_graphics) {
    ClearActiveCustomPages();
    active_display_page = static_cast<u8*>(page);
    active_display_is_graphics = is_graphics;
    display_scroll = 0;
    display_wrapped_from_top = false;
    LoadValues();
    const int slot_cnt = ActiveDisplaySlotCount();
    for (int slot = 0; slot < slot_cnt; ++slot) {
        RefreshDisplaySlotTexts(slot);
    }
    AddRows(page, pages[is_graphics ? 3 : 0].rows);
    if (ValidateActivePageRows(active_display_page, slot_cnt, &values[FirstDisplaySlot],
                               display_slot_rows)) {
        for (int slot = 0; slot < slot_cnt; ++slot) {
            UpdateDisplaySlotRowDisplay(display_slot_rows[slot], slot);
        }
    }
    BbMenuEngine::SyncPortScrollBar(
        active_display_page + BbMenuEngine::OptionPageLayout::kRootMovieClip, image_base,
        display_scroll, slot_cnt, ActiveDisplayItemCount());
}

void ApplyDisplaySlotChoiceIndex(u8* row, int slot, int choice_idx) {
    auto& s = BbSettings::Get();
    const int item_idx = ResolveDisplayItem(slot);

    if (item_idx == DispItemAspect) {
        const int new_aspect = std::clamp(choice_idx, 0, BbSettings::AspectCount - 1);
        if (new_aspect != disp_aspect) {
            const BbSettings::OutputSize shown = MenuOutput(disp_aspect, disp_output_idx);
            disp_aspect = new_aspect;
            menu_outputs = BbSettings::Outputs(disp_aspect);
            disp_output_idx = MenuOutputIndex(disp_aspect, BbSettings::NearestOutput(disp_aspect, shown));
            MarkDisplayHeavyDirty();
        }
        RefreshDisplayPage();
        return;
    }

    if (item_idx == DispItemResolution) {
        const int n = std::max(1, menu_outputs.count);
        const int new_idx = std::clamp(choice_idx, 0, n - 1);
        if (new_idx != disp_output_idx) {
            disp_output_idx = new_idx;
            MarkDisplayHeavyDirty();
        }
        RefreshDisplayPage();
        return;
    }

    if (item_idx == DispItemWindowMode) {
        const int new_wm = std::clamp(choice_idx, 0, BbSettings::WindowModeCount - 1);
        if (new_wm != s.window_mode.load()) {
            s.window_mode = new_wm;
            s.window_mode_chosen = true;
            BbSettings::Save();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemFpsLimit) {
        const std::vector<int> fps_vals = BuildFpsValuesList(nullptr);
        if (!fps_vals.empty()) {
            const int chosen = fps_vals[std::clamp(choice_idx, 0, int(fps_vals.size()) - 1)];
            if (chosen < 0) {
                const int hz = BbSettings::MonitorRefreshHz();
                const int target = hz >= 30 ? hz : 0;
                const bool changed = !s.fps_limit_auto.load() || target != BbFrameRate::Limit();
                s.fps_limit_auto = true;
                s.fps_limit = target;
                BbFrameRate::SetLimit(target);
                if (changed) {
                    BbSettings::Save();
                }
            } else {
                const bool changed = s.fps_limit_auto.load() || chosen != BbFrameRate::Limit();
                s.fps_limit_auto = false;
                s.fps_limit = chosen;
                BbFrameRate::SetLimit(chosen);
                if (changed) {
                    BbSettings::Save();
                }
            }
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemBackgroundFps) {
        const std::vector<int> bg_vals = BuildBackgroundFpsValuesList(nullptr);
        if (!bg_vals.empty()) {
            const int chosen = bg_vals[std::clamp(choice_idx, 0, int(bg_vals.size()) - 1)];
            const bool changed = chosen != s.background_fps_limit.load(std::memory_order_relaxed);
            s.background_fps_limit = chosen;
            BbFrameRate::SetBackgroundLimit(chosen);
            if (changed) {
                BbSettings::Save();
            }
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemVsync) {
        const int new_vs = std::clamp(choice_idx, 0, BbSettings::VsyncModeCount - 1);
        if (new_vs != s.vsync_mode.load()) {
            s.vsync_mode = new_vs;
            s.vsync_mode_chosen = true;
            s.swapchain_generation.fetch_add(1, std::memory_order_relaxed);
            BbSettings::Save();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemLowLatency) {
        const int ll_backend = s.low_latency_backend.load(std::memory_order_relaxed);
        if (ll_backend == BbSettings::LowLatencyBackendNvReflex) {
            const int new_ll = BbSettings::IsDlssFrameGen(BbSettings::EffectiveFrameGen())
                                   ? (choice_idx != 0 ? BbSettings::LowLatencyBoost
                                                      : BbSettings::LowLatencyOn)
                                   : std::clamp(choice_idx, 0, BbSettings::LowLatencyCount - 1);
            if (new_ll != s.low_latency.load()) {
                s.low_latency = new_ll;
                BbSettings::Save();
                Vulkan::LowLatency::SyncModeIfChanged();
                BbSysInfo::LogSettingsIfChanged();
            }
        } else if (ll_backend == BbSettings::LowLatencyBackendAmdAntiLag) {
            const int new_ll = choice_idx != 0 ? BbSettings::LowLatencyOn : BbSettings::LowLatencyOff;
            if (new_ll != s.low_latency.load()) {
                s.low_latency = new_ll;
                BbSettings::Save();
                Vulkan::LowLatency::SyncModeIfChanged();
                BbSysInfo::LogSettingsIfChanged();
            }
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemHdr10) {
        const bool want_hdr = (choice_idx != 0);
        if (s.hdr_output.load() != want_hdr) {
            s.hdr_output = want_hdr;
            s.swapchain_generation.fetch_add(1, std::memory_order_relaxed);
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemHdrPeak) {
        const int idx = std::clamp(choice_idx, 0, kHdrPeakCount - 1);
        if (idx == 0) {
            s.hdr_peak_chosen.store(false, std::memory_order_relaxed);
            const float os_peak = s.display_hdr_peak_nits.load(std::memory_order_relaxed);
            const float auto_peak = (os_peak >= 300.0f && os_peak <= 4000.0f)
                                        ? (std::round(os_peak / 10.0f) * 10.0f)
                                        : 1000.0f;
            s.hdr_peak_nits.store(std::clamp(auto_peak, 300.0f, 4000.0f),
                                  std::memory_order_relaxed);
            BbSettings::Save();
        } else {
            const float nits = float(kHdrPeakSteps[idx]);
            s.hdr_peak_nits.store(nits, std::memory_order_relaxed);
            s.hdr_peak_chosen.store(true, std::memory_order_relaxed);
            BbSettings::Save();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemHdrPaperWhite) {
        const int idx = std::clamp(choice_idx, 0, kHdrPaperWhiteCount - 1);
        const float nits = float(kHdrPaperWhiteSteps[idx]);
        if (std::abs(s.hdr_paper_white.load(std::memory_order_relaxed) - nits) > 0.5f) {
            s.hdr_paper_white.store(nits, std::memory_order_relaxed);
            s.hdr_paper_white_chosen.store(true, std::memory_order_relaxed);
            BbSettings::Save();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemHdrUi) {
        const int idx = std::clamp(choice_idx, 0, kHdrPaperWhiteCount - 1);
        const float nits = float(kHdrPaperWhiteSteps[idx]);
        if (std::abs(s.hdr_ui_nits.load(std::memory_order_relaxed) - nits) > 0.5f) {
            s.hdr_ui_nits.store(nits, std::memory_order_relaxed);
            s.hdr_ui_nits_chosen.store(true, std::memory_order_relaxed);
            BbSettings::Save();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemHdrBoost) {
        const int idx = std::clamp(choice_idx, 0, kHdrBoostCount - 1);
        const float boost = kHdrBoostSteps[idx];
        if (std::abs(s.hdr_highlight_boost.load(std::memory_order_relaxed) - boost) > 1e-3f) {
            s.hdr_highlight_boost.store(boost, std::memory_order_relaxed);
            BbSettings::Save();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemTrueBlack) {
        const bool want_tb = (choice_idx != 0);
        if (s.true_black_hdr.load() != want_tb) {
            s.true_black_hdr = want_tb;
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemDisplayHud) {
        SetNativeDisplayHud(choice_idx != 0, true);
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemSubtitles) {
        SetNativeSubtitles(choice_idx != 0, true);
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemPerfHud) {
        const int mode = std::clamp(choice_idx, 0, 2);
        if (mode == 0) {
            s.show_fps = false;
        } else if (mode == 1) {
            s.show_fps = true;
            s.show_additional_debug = false;
        } else {
            s.show_fps = true;
            s.show_additional_debug = true;
        }
        BbSettings::Save();
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemAntiAliasing) {
        std::vector<int> modes = {AaOff, AaFxaa, AaSmaa, AaSmaaT2x, AaTaa};
        if (s.dlss_supported.load()) {
            modes.push_back(AaDlaa);
            modes.push_back(AaDlaaCnn);
        }
        const int new_mode = modes[std::clamp(choice_idx, 0, int(modes.size()) - 1)];
        if (new_mode != disp_aa_mode) {
            disp_aa_mode = new_mode;
            MarkDisplayHeavyDirty();
        }
        RefreshDisplayPage();
        return;
    }

    if (item_idx == DispItemUpscaler) {
        const auto choices = GetAvailableUpscalerChoices();
        const auto new_up = choices[std::clamp(choice_idx, 0, int(choices.size()) - 1)];
        if (new_up != disp_upscaler_choice) {
            const bool was_off = (disp_upscaler_choice == DispUpOff);
            disp_upscaler_choice = new_up;
            if (new_up == DispUpOff) {
                disp_upscale_preset = BbSettings::NativeAA;
            } else if (was_off && disp_upscale_preset == BbSettings::NativeAA) {
                disp_upscale_preset = BbSettings::Quality;
            }
            MarkDisplayHeavyDirty();
        }
        RefreshDisplayPage();
        return;
    }

    if (item_idx == DispItemUpscalerMode) {
        const int new_preset = std::clamp(choice_idx, int(BbSettings::NativeAA), int(BbSettings::UltraPerformance));
        if (new_preset != disp_upscale_preset ||
            (new_preset != BbSettings::NativeAA && disp_upscaler_choice == DispUpOff)) {
            disp_upscale_preset = new_preset;
            if (new_preset != BbSettings::NativeAA && disp_upscaler_choice == DispUpOff) {
                disp_upscaler_choice = s.dlss_supported.load() ? DispUpDlss45M : DispUpFsr31;
            }
            MarkDisplayHeavyDirty();
        }
        RefreshDisplayPage();
        return;
    }

    if (item_idx == DispItemFrameGeneration) {
        const auto modes = BuildFrameGenModes(s);
        if (modes.size() > 1) {
            const int new_fg = modes[std::clamp(choice_idx, 0, int(modes.size()) - 1)];
            if (new_fg != s.frame_generation.load(std::memory_order_relaxed)) {
                s.frame_generation = new_fg;
                if (BbSettings::IsDlssFrameGen(new_fg) &&
                    s.low_latency_backend.load(std::memory_order_relaxed) ==
                        BbSettings::LowLatencyBackendNvReflex &&
                    s.low_latency.load(std::memory_order_relaxed) == BbSettings::LowLatencyOff) {
                    s.low_latency = BbSettings::LowLatencyOn;
                }
                BbGuestHooks::ApplyGameEffects();
                BbSettings::Save();
                Vulkan::LowLatency::SyncModeIfChanged();
                BbSysInfo::LogSettingsIfChanged();
            }
        }
        RefreshDisplayPage();
        return;
    }

    if (item_idx == DispItemObjectMotion) {
        const bool want = (choice_idx != 0);
        if (want != s.object_motion.load(std::memory_order_relaxed) ||
            !s.object_motion_chosen.load(std::memory_order_relaxed)) {
            s.object_motion.store(want, std::memory_order_relaxed);
            s.object_motion_chosen.store(true, std::memory_order_relaxed);
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemTextureQuality) {
        const int new_tq = std::clamp(choice_idx, 0, 3);
        if (new_tq != s.texture_quality.load() || !s.texture_quality_chosen.load()) {
            s.texture_quality = new_tq;
            s.texture_quality_chosen = true;
            BbSettings::Save();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemShadowQuality) {
        const int old_sq = std::clamp(s.shadow_quality.load(), 0, 4);
        const int new_sq = std::clamp(choice_idx, 0, 4);
        if (new_sq != old_sq || !s.shadow_quality_chosen.load()) {
            s.shadow_quality = new_sq;
            s.shadow_quality_chosen = true;
            BbGuestHooks::ApplyGameEffects();
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemAnisotropic) {
        const int new_aniso = AnisoValues[std::clamp(choice_idx, 0, AnisoValueCount - 1)];
        if (new_aniso != s.anisotropic.load()) {
            s.anisotropic = new_aniso;
            BbSettings::Save();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemModelLod) {
        const int idx = std::clamp(choice_idx, 0, 3);
        const int new_lod = LodValues[idx];
        if (new_lod != s.model_lod.load()) {
            s.model_lod = new_lod;
            values[ModelLod] = idx;
            applied[ModelLod] = idx;
            BbGuestHooks::ApplyGameEffects();
            BbSettings::Save();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemDistantCharacters) {
        const bool new_smooth = (choice_idx != 0);
        if (new_smooth != s.distant_characters_smooth.load()) {
            s.distant_characters_smooth = new_smooth;
            BbSettings::Save();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemUiUpscale) {
        const bool new_ui_up = (choice_idx != 0);
        if (new_ui_up != s.ui_upscale.load()) {
            s.ui_upscale = new_ui_up;
            BbSettings::Save();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemUiInterp) {
        const bool new_ui_interp = (choice_idx != 0);
        if (new_ui_interp != s.ui_interp.load()) {
            s.ui_interp = new_ui_interp;
            BbSettings::Save();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }

    if (item_idx == DispItemClothPhysics) {
        const auto new_mode =
            (choice_idx == 2) ? BbClothExp::ClothExpMode::XpbdEnhanced
                              : (choice_idx == 1) ? BbClothExp::ClothExpMode::LocalFp64
                                                  : BbClothExp::ClothExpMode::Off;
        if (new_mode != BbClothExp::GetMode() ||
            s.cloth_exp_mode.load() != static_cast<int>(new_mode)) {
            BbClothExp::SetMode(new_mode);
            s.cloth_exp_mode = static_cast<int>(new_mode);
            s.cloth_exp_chosen = true;
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
    }
}

void StepDisplaySlotSetting(u8* row, int slot, int delta, bool wrap) {
    const int item_idx = ResolveDisplayItem(slot);
    if (item_idx == DispItemSharpness) {
        const int cur = CurrentSharpnessStep();
        int step = cur + delta;
        step = wrap ? (step + SharpnessSteps) % SharpnessSteps : std::clamp(step, 0, SharpnessSteps - 1);
        if (step != cur) {
            SetSharpnessStep(step);
            PlayMenuSliderSound();
        }
        RefreshDisplaySlotTexts(slot);
        UpdateDisplaySlotRowDisplay(row, slot);
        return;
    }
    std::vector<u32> choice_ids;
    int cur_idx = 0;
    BuildDisplaySlotChoices(slot, choice_ids, cur_idx);
    const int n = std::max(1, int(choice_ids.size()));
    const int next_idx = (cur_idx + delta + n) % n;
    if (next_idx != cur_idx) {
        PlayMenuStepSound();
        ApplyDisplaySlotChoiceIndex(row, slot, next_idx);
    }
}

struct EffectsItemMeta {
    const char* name_en;
    const char* name_ru;
    const char* help_en;
    const char* help_ru;
    bool default_on;
};

constexpr EffectsItemMeta EffectsItems[TotalEffectsItems] = {
    {"Chromatic Aberration", "Хром. аберрация",
     "Color fringing intensity near screen edges (0% = Off, default 100%, range 0..200%, step 10%)",
     "Интенсивность хром. аберрации (0% — выкл, станд. 100%, диапазон 0..200%, шаг 10%)", false},
    {"Depth of Field (DoF)", "Глубина резкости (DoF)",
     "Cinematic background blur for objects outside the camera focus plane",
     "Кинематографическое размытие дальнего фона и объектов вне фокуса камеры", true},
    {"Camera Motion Blur", "Размытие камеры",
     "FPS-normalized world blur when turning the camera (Off / Low / Default / High — 0 extra CPU draws)",
     "Размытие мира при повороте камеры под любой FPS (Выкл / Низкий / Стандарт / Высокий — 0 нагрузки CPU)", true},
    {"Object Motion Blur", "Размытие объектов",
     "Per-object velocity blur for characters, weapons, and cloth (Off / Low / Default / High — Off saves CPU)",
     "Пообъектное размытие персонажей, оружия и плащей (Выкл / Низкий / Стандарт / Высокий — Выкл экономит CPU)", true},
    {"Ambient Occlusion", "Затенение AO",
     "Off / Default (SSAO) / XeGTAO / VBAO / RTAO (hardware ray-traced 3D AO)",
     "Выкл / Стандарт (SSAO) / XeGTAO / VBAO / RTAO (аппаратное 3D затенение)", true},
    {"Dynamic Shadows", "Динамические тени",
     "Off / Default / Enhanced (Balanced-Full) / RT Low (0.25x) / RT Medium (0.50x) / RT High (1.00x hardware RT)",
     "Выкл / Стандарт / Улучшенные (Баланс-Полные) / RT Низкие (0.25x) / RT Средние (0.50x) / RT Высокие (1.00x RT)", true},
    {"Reflections", "Отражения",
     "Specular reflections on puddles, wet stone, blood, and armor (Off / SSR Standard / SSR Ultra / RT Low / RT Medium / RT High)",
     "Отражения в лужах, мокром камне, крови и броне (Выкл / SSR Стандарт / SSR Ультра / RT Низкие / RT Средние / RT Высокие)", false},
    {"Bloom", "Свечение (Bloom)",
     "Bloom glow intensity (0% = Off, default 100%, range 0..250%, step 10%)",
     "Интенсивность свечения Bloom (0% — выкл, по умолч. 100%, диапазон 0..250%, шаг 10%)", true},
    {"Ground-Truth AO (VBAO)", "Улучшенный AO (VBAO)",
     "Full-resolution Vulkan 1.3 Ambient Occlusion (VBAO / XeGTAO) with natural shading and zero halos",
     "Полноразмерный Vulkan 1.3 Ambient Occlusion (VBAO / XeGTAO) с естественными тенями без ореолов", false},
    {"Contact Micro-Shadows", "Контактные микро-тени",
     "Vulkan 1.3 Remaster: 12-tap Golden-Angle Vogel soft PCF + 8-step screen-space contact shadows",
     "Ремастер Vulkan 1.3: мягкие тени (12-Tap Vogel PCF) и трассировка контактных микро-теней", false},
    {"PCSS Soft Shadows", "Мягкие тени PCSS",
     "Physical contact-hardening soft shadows for 4K sun/moon CSM and torch/bonfire lights",
     "Физически мягкие тени PCSS (чёткие у основания, мягкие вдали) для луны и костров", false},
    {"GI Intensity", "Интенсивность GI",
     "Global Illumination indirect bounce intensity (default 100%, range 20..200%, step 10%)",
     "Интенсивность отражённого света GI (станд. 100%, диапазон 20..200%, шаг 10%)", false},
    {"Fire Heat Haze", "Тепловое марево огня",
     "3D hot-air shimmer above bonfires and torches (built-in depth-tested refraction)",
     "3D-марево горячего воздуха над кострами и факелами (встроенное преломление)", true},
    {"Aberration Style", "Стиль аберрации",
     "Default: classic linear shift. Optical: clean center with radial 5/7-tap spectral edges",
     "Стандарт: линейный сдвиг. Оптическая: чистый центр и плавный радиальный спектр по краям", false},
    {"Player Light", "Подсветка персонажа",
     "Invisible aura light around the Hunter (0% = Off, default 100%, up to 400%, step 10%)",
     "Невидимая аура света вокруг охотника (0% — выкл, станд. 100%, до 400%, шаг 10%)", true},
    {"Multiplayer Light", "Свет в мультиплеере",
     "Co-op, invader, and covenant role aura light (0% = Off, default 100%, up to 400%, step 10%)",
     "Аура света коопа, вторжения и ковенантов (0% — выкл, станд. 100%, до 400%, шаг 10%)", true},
    {"Hand Lantern", "Ручной фонарь",
     "Hand Lantern brightness & reach (0% = Off, default 100%, up to 400%, step 10%)",
     "Яркость и дальность ручного фонаря (0% — выкл, станд. 100%, до 400%, шаг 10%)", true},
    {"Torch Light", "Свет факела",
     "Torch & Hunter's Torch brightness & reach (0% = Off, default 100%, up to 400%, step 10%)",
     "Яркость и дальность факела (0% — выкл, станд. 100%, до 400%, шаг 10%)", true},
    {"Organic Fire Flicker", "Живое мерцание огня",
     "Natural multi-layer flame flicker on bonfires, torches, and lamps instead of rhythmic pulsing",
     "Естественное живое мерцание костров, факелов и ламп вместо равномерной пульсации", true},
    {"Volumetric Fog", "Объёмный туман",
     "Vulkan 1.3 froxel moonlight shafts and fire/lantern halos (Off / Subtle / Atmospheric)",
     "Нативный объёмный туман Vulkan 1.3: лунные лучи и мягкое свечение костров и фонарей (Выкл / Лёгкий / Атмосферный)",
     false},
    {"RT Shadows", "RT Тени",
     "Hardware ray-traced soft shadows for Moonlight and unlimited torches, bonfires, and lanterns (Off / Low 0.25x / Medium 0.50x / High 1.00x)",
     "Аппаратные мягкие трассированные тени от Луны и всех огней без лимита источников (Выкл / Низкие 0.25x / Средние 0.50x / Высокие 1.00x)",
     false},
    {"RT Reflections", "RT Отражения",
     "Hardware ray-traced reflections on wet stone, puddles, blood, and armor with 360-degree off-screen geometry and fires (Off / Low / Medium / High; replaces SSR)",
     "Аппаратные трассированные отражения на мокром камне, в лужах, крови и броне на 360° за экраном (Выкл / Низкие / Средние / Высокие; заменяет SSR)",
     false},
    {"Global Illumination", "Глобальное освещение",
     "Indirect diffuse bounce lighting (Off / SSGI / RT-GI Low 0.25x / RT-GI Medium 0.50x / RT-GI High 1.00x)",
     "Отражённый рассеянный свет (Выкл / SSGI / RT-GI Низкое 0.25x / RT-GI Среднее 0.50x / RT-GI Высокое 1.00x)",
     false},
    {"Ray Tracing", "Трассировка лучей",
     "Hardware Ray Tracing preset (Off / Hybrid Low-Medium-High / Custom; auto-manages AO, Shadows, Reflections & GI)",
     "Пресет аппаратной трассировки лучей (Выкл / Гибрид Низкий-Средний-Высокий / Пользовательский; автоматически настраивает AO, тени, отражения и GI)",
     false},
};

inline int GetEffectsLightPercent(int item_idx) noexcept {
    switch (item_idx) {
    case FxPlayerLight: return BbSettings::EffectivePlayerLightPercent();
    case FxCoopLight: return BbSettings::EffectiveCoopLightPercent();
    case FxHandLantern: return BbSettings::EffectiveHandLanternPercent();
    case FxTorchLight: return BbSettings::EffectiveTorchLightPercent();
    default: return BbSettings::PlayerLightPercentDefault;
    }
}

inline void SetEffectsLightPercent(int item_idx, int pct) noexcept {
    switch (item_idx) {
    case FxPlayerLight: BbSettings::SetPlayerLightPercent(pct); break;
    case FxCoopLight: BbSettings::SetCoopLightPercent(pct); break;
    case FxHandLantern: BbSettings::SetHandLanternPercent(pct); break;
    case FxTorchLight: BbSettings::SetTorchLightPercent(pct); break;
    default: break;
    }
}

int ResolveEffectsItem(int slot) {
    int list[TotalEffectsItems];
    const int cnt = BuildVisibleEffectsList(list);
    return list[std::clamp(effects_scroll + slot, 0, cnt - 1)];
}

constexpr int EffectsItemToEffectIdx(int item_idx) {
    switch (item_idx) {
    // 0 = Chromatic Aberration (0..200% optical spectral lens slider, step 10%, default Off)
    case 1: return 1; // effect_dof
    // 2 = Camera Motion Blur, 3 = Object Motion Blur (4-level Off/Low/Default/High)
    // 4 = Ambient Occlusion (4-level Off / Default / XeGTAO / VBAO)
    // 5 = Dynamic Shadows (Off/On in native menu; WIP Enhanced mode available via Insert overlay)
    // 6 = SSR Reflections (3-level Off/Standard/Ultra via Native Vulkan 1.3 Compute Hi-Z SSR)
    // 7 = Bloom Intensity (0..250% slider, step 10%, default 100% via NativePostFX + Yebis2 toggle)
    default: return -1;
    }
}

bool GetEffectsItemActive(int item_idx) {
    const auto& s = BbSettings::Get();
    const int e = EffectsItemToEffectIdx(item_idx);
    if (e >= 0) return s.effects[e].load();
    switch (item_idx) {
    case 0: return BbSettings::EffectiveCaPercent() > 0;
    case 2: return s.motion_blur_camera.load() > 0;
    case 3: return s.motion_blur_object.load() > 0;
    case 4: return BbSettings::EffectiveAoMode() > 0;
    case 5: return BbSettings::EffectiveDynamicShadowsUiIndex() > 0;
    case 6: return BbSettings::EffectiveReflectionsUiIndex() > 0;
    case 7: return BbSettings::EffectiveBloomPercent() > 0;
    case 8: return BbSettings::EffectiveAoMode() >= 2;
    case 9: return BbSettings::EffectiveContactShadows();
    case 10: return BbSettings::EffectivePcssShadows();
    case 11: return BbSettings::EffectiveGiUiIndex() > 0;
    case FxVolumetricFog: return BbSettings::EffectiveVolumetricFogMode() > 0;
    case FxRtShadows: return BbSettings::EffectiveRtShadowsMode() > 0;
    case FxRtReflections: return BbSettings::EffectiveRtReflectionsMode() > 0;
    case FxRtGi: return BbSettings::EffectiveGiUiIndex() > 0;
    case FxRayTracing: return BbSettings::EffectiveRtPreset() != BbSettings::Values::RtPresetOff;
    case FxHeatHaze: return s.fire_heat_haze.load();
    case FxFireFlicker: return s.realistic_fire_flicker.load();
    case FxCaStyle: return s.native_ca_mode.load() != 0;
    case FxPlayerLight:
    case FxCoopLight:
    case FxHandLantern:
    case FxTorchLight: return GetEffectsLightPercent(item_idx) > 0;
    default: return false;
    }
}

void SyncMotionBlurLegacyFlag() {
    auto& s = BbSettings::Get();
    const bool any_on = (s.motion_blur_camera.load() > 0) || (s.motion_blur_object.load() > 0);
    s.effects[2] = any_on;
    values[FirstEffect + 2] = any_on ? 1 : 0;
    applied[FirstEffect + 2] = any_on ? 1 : 0;
    bytes[FirstEffect + 2] = u8(any_on ? 1 : 0);
}

void SyncSsrLegacyFlag() {
    const bool on = BbSettings::EffectiveSsrMode() > 0;
    values[FirstEffect + 6] = on ? 1 : 0;
    applied[FirstEffect + 6] = on ? 1 : 0;
    bytes[FirstEffect + 6] = u8(on ? 1 : 0);
}

void SyncSsaoLegacyFlag() {
    const bool on = BbSettings::EffectiveAoMode() > 0;
    values[FirstEffect + 3] = on ? 1 : 0;
    applied[FirstEffect + 3] = on ? 1 : 0;
    bytes[FirstEffect + 3] = u8(on ? 1 : 0);
}

void SyncDynamicShadowsLegacyFlag() {
    const bool on = BbSettings::EffectiveDynamicShadowsMode() > 0;
    values[FirstEffect + 5] = on ? 1 : 0;
    applied[FirstEffect + 5] = on ? 1 : 0;
    bytes[FirstEffect + 5] = u8(on ? 1 : 0);
}

void SyncCaLegacyFlag() {
    const bool on = BbSettings::EffectiveCaPercent() > 0;
    values[FirstEffect + 0] = on ? 1 : 0;
    applied[FirstEffect + 0] = on ? 1 : 0;
    bytes[FirstEffect + 0] = u8(on ? 1 : 0);
}

void SyncBloomLegacyFlag() {
    const bool on = BbSettings::EffectiveBloomPercent() > 0;
    values[FirstEffect + 7] = on ? 1 : 0;
    applied[FirstEffect + 7] = on ? 1 : 0;
    bytes[FirstEffect + 7] = u8(on ? 1 : 0);
}

void SetEffectsItemActive(int item_idx, bool active, bool commit = true) {
    auto& s = BbSettings::Get();
    const int e = EffectsItemToEffectIdx(item_idx);
    if (e >= 0) {
        s.effects[e] = active;
        values[FirstEffect + e] = active ? 1 : 0;
        applied[FirstEffect + e] = active ? 1 : 0;
        bytes[FirstEffect + e] = u8(active ? 1 : 0);
    } else {
        switch (item_idx) {
        case 0:
            BbSettings::SetCaPercent(active ? BbSettings::CaPercentDefault : 0);
            SyncCaLegacyFlag();
            break;
        case 2:
            s.motion_blur_camera = active ? 2 : 0; // Default when Reset to Defaults runs
            SyncMotionBlurLegacyFlag();
            break;
        case 3:
            s.motion_blur_object = active ? 2 : 0; // Default when Reset to Defaults runs
            SyncMotionBlurLegacyFlag();
            break;
        case 4:
            s.ao_algo.store(1, std::memory_order_relaxed);
            BbSettings::SetAoMode(active ? 1 : 0); // Default lightweight SSAO when Reset to Defaults runs
            SyncSsaoLegacyFlag();
            break;
        case 5:
            BbSettings::SetDynamicShadowsMode(active ? 1 : 0); // Default when Reset to Defaults runs
            SyncDynamicShadowsLegacyFlag();
            break;
        case 6:
            BbSettings::SetSsrMode(active ? 1 : 0); // Standard when Reset to Defaults runs
            SyncSsrLegacyFlag();
            break;
        case 7:
            BbSettings::SetBloomPercent(active ? 100 : 0);
            SyncBloomLegacyFlag();
            break;
        case 8: break; // Unified into FxSsao (case 4)
        case 9: s.contact_shadows = active; break;
        case 10: s.pcss_shadows = active; break;
        case 11:
            BbSettings::SetSsgiPercent(active ? BbSettings::SsgiPercentDefault : 0);
            break;
        case FxVolumetricFog:
            BbSettings::SetVolumetricFogMode(active ? 1 : 0);
            break;
        case FxRtShadows:
            BbSettings::SetRtShadowsMode(active ? 1 : 0);
            break;
        case FxRtReflections:
            BbSettings::SetRtReflectionsMode(active ? 1 : 0);
            break;
        case FxRtGi:
            BbSettings::SetRtGiMode(active ? 1 : 0);
            break;
        case FxRayTracing:
            BbSettings::SetRtPreset(active ? BbSettings::Values::RtPresetHybridMedium
                                           : BbSettings::Values::RtPresetOff);
            break;
        case FxHeatHaze: s.fire_heat_haze = active; break;
        case FxFireFlicker: s.realistic_fire_flicker = active; break;
        case FxCaStyle: s.native_ca_mode = active ? 1 : 0; break;
        case FxPlayerLight:
        case FxCoopLight:
        case FxHandLantern:
        case FxTorchLight:
            SetEffectsLightPercent(item_idx, active ? BbSettings::PlayerLightPercentDefault : 0);
            break;
        default: break;
        }
    }
    if (commit) {
        BbGuestHooks::ApplyGameEffects();
        BbSettings::Save();
    }
}

int GetMotionBlurItemChoiceIdx(int item_idx) {
    const auto& s = BbSettings::Get();
    if (item_idx == 2) return std::clamp(s.motion_blur_camera.load(), 0, 3);
    if (item_idx == 3) return std::clamp(s.motion_blur_object.load(), 0, 3);
    return 0;
}

void SetRtManagedAutoValueDynamic(u32 id) {
    const int p = BbSettings::EffectiveRtPreset();
    SetDynamic(id, BbSettings::RtPresetAutoLabel(p, false), BbSettings::RtPresetAutoLabel(p, true));
}

void SetRtManagedHelpDynamic(u32 id, const char* active_en, const char* active_ru) {
    const int p = BbSettings::EffectiveRtPreset();
    const std::string en = fmt::format(
        "Managed by Ray Tracing ({}): {}. Switch Ray Tracing to Off or Custom to adjust individually.",
        BbSettings::RtPresetLabel(p, false), active_en);
    const std::string ru = fmt::format(
        "Управляется пресетом «Трассировка лучей» ({}): {}. Выберите Выкл или Пользовательский для ручной настройки.",
        BbSettings::RtPresetLabel(p, true), active_ru);
    SetDynamic(id, en.c_str(), ru.c_str());
}

void BuildEffectsSlotChoices(int slot, std::vector<u32>& out_choices, int& out_selected_idx) {
    out_choices.clear();
    const int item_idx = ResolveEffectsItem(slot);
    const u32 base_id = EffectsSlotChoices + u32(slot * EffectsSlotChoiceStride);
    if (item_idx == FxRayTracing) {
        if (!BbSettings::Get().hw_rt_available.load(std::memory_order_acquire)) {
            SetDynamic(base_id + 0, "Off (No HW RT)", "Выкл (Нет HW RT)");
            out_choices.push_back(base_id + 0);
            out_selected_idx = 0;
            return;
        }
        for (int k = 0; k < BbSettings::Values::RtPresetCount; ++k) {
            SetDynamic(base_id + u32(k), BbSettings::RtPresetLabel(k, false),
                       BbSettings::RtPresetLabel(k, true));
            out_choices.push_back(base_id + u32(k));
        }
        out_selected_idx = BbSettings::EffectiveRtPreset();
        return;
    }
    if (item_idx == FxCaStyle) {
        SetDynamic(base_id + 0, "Default", "Стандарт");
        SetDynamic(base_id + 1, "Optical", "Оптическая");
        out_choices.push_back(base_id + 0);
        out_choices.push_back(base_id + 1);
        out_selected_idx = (BbSettings::Get().native_ca_mode.load(std::memory_order_relaxed) != 0) ? 1 : 0;
        return;
    }
    if (item_idx == 2 || item_idx == 3) {
        SetDynamic(base_id + 0, "Off", "Выкл");
        SetDynamic(base_id + 1, "Low", "Низкий");
        SetDynamic(base_id + 2, "Default", "Стандарт");
        SetDynamic(base_id + 3, "High", "Высокий");
        out_choices.push_back(base_id + 0);
        out_choices.push_back(base_id + 1);
        out_choices.push_back(base_id + 2);
        out_choices.push_back(base_id + 3);
        out_selected_idx = GetMotionBlurItemChoiceIdx(item_idx);
        return;
    }
    if (item_idx == 4) {
        if (IsEffectsItemLockedByRtPreset(item_idx)) {
            SetRtManagedAutoValueDynamic(base_id + 0);
            out_choices.push_back(base_id + 0);
            out_selected_idx = 0;
            return;
        }
        const bool hw_rt = BbSettings::Get().hw_rt_available.load(std::memory_order_acquire);
        SetDynamic(base_id + 0, "Off", "Выкл");
        SetDynamic(base_id + 1, "Default", "Стандарт");
        SetDynamic(base_id + 2, "XeGTAO", "XeGTAO");
        SetDynamic(base_id + 3, "VBAO", "VBAO");
        out_choices.push_back(base_id + 0);
        out_choices.push_back(base_id + 1);
        out_choices.push_back(base_id + 2);
        out_choices.push_back(base_id + 3);
        if (hw_rt) {
            SetDynamic(base_id + 4, "RTAO", "RTAO");
            out_choices.push_back(base_id + 4);
        }
        const int ao_m = BbSettings::EffectiveAoMode();
        const int ao_a = BbSettings::EffectiveAoAlgorithm();
        out_selected_idx = (ao_m <= 0) ? 0
                         : (ao_m == 1) ? 1
                         : (ao_a == 3 && hw_rt) ? 4 : ((ao_a == 2) ? 2 : 3);
        return;
    }
    if (item_idx == 5) {
        if (BbSettings::Get().shadow_quality.load(std::memory_order_relaxed) == 0) {
            SetDynamic(base_id + 0, "Off (Shadows Off)", "Выкл (Тени выкл)");
            out_choices.push_back(base_id + 0);
            out_selected_idx = 0;
            return;
        }
        if (IsEffectsItemLockedByRtPreset(item_idx)) {
            SetRtManagedAutoValueDynamic(base_id + 0);
            out_choices.push_back(base_id + 0);
            out_selected_idx = 0;
            return;
        }
        const bool hw_rt = BbSettings::Get().hw_rt_available.load(std::memory_order_acquire);
        SetDynamic(base_id + 0, "Off", "Выкл");
        SetDynamic(base_id + 1, "Default", "Стандарт");
        SetDynamic(base_id + 2, "Enhanced (Balanced)", "Улучшенные (Баланс)");
        SetDynamic(base_id + 3, "Enhanced (Full)", "Улучшенные (Полные)");
        out_choices.push_back(base_id + 0);
        out_choices.push_back(base_id + 1);
        out_choices.push_back(base_id + 2);
        out_choices.push_back(base_id + 3);
        if (hw_rt) {
            SetDynamic(base_id + 4, "RT Low", "RT Низкие");
            SetDynamic(base_id + 5, "RT Medium", "RT Средние");
            SetDynamic(base_id + 6, "RT High", "RT Высокие");
            out_choices.push_back(base_id + 4);
            out_choices.push_back(base_id + 5);
            out_choices.push_back(base_id + 6);
        }
        out_selected_idx = std::min(BbSettings::EffectiveDynamicShadowsUiIndex(),
                                    static_cast<int>(out_choices.size()) - 1);
        return;
    }
    if (item_idx == 6) {
        if (IsEffectsItemLockedByRtPreset(item_idx)) {
            SetRtManagedAutoValueDynamic(base_id + 0);
            out_choices.push_back(base_id + 0);
            out_selected_idx = 0;
            return;
        }
        const bool hw_rt = BbSettings::Get().hw_rt_available.load(std::memory_order_acquire);
        SetDynamic(base_id + 0, "Off", "Выкл");
        SetDynamic(base_id + 1, "SSR Standard", "SSR Стандарт");
        SetDynamic(base_id + 2, "SSR Ultra", "SSR Ультра");
        out_choices.push_back(base_id + 0);
        out_choices.push_back(base_id + 1);
        out_choices.push_back(base_id + 2);
        if (hw_rt) {
            SetDynamic(base_id + 3, "RT Low", "RT Низкие");
            SetDynamic(base_id + 4, "RT Medium", "RT Средние");
            SetDynamic(base_id + 5, "RT High", "RT Высокие");
            out_choices.push_back(base_id + 3);
            out_choices.push_back(base_id + 4);
            out_choices.push_back(base_id + 5);
        }
        out_selected_idx = std::min(BbSettings::EffectiveReflectionsUiIndex(),
                                    static_cast<int>(out_choices.size()) - 1);
        return;
    }
    if (item_idx == FxVolumetricFog) {
        SetDynamic(base_id + 0, "Off", "Выкл");
        SetDynamic(base_id + 1, "Subtle", "Лёгкий");
        SetDynamic(base_id + 2, "Atmospheric", "Атмосферный");
        out_choices.push_back(base_id + 0);
        out_choices.push_back(base_id + 1);
        out_choices.push_back(base_id + 2);
        out_selected_idx = BbSettings::EffectiveVolumetricFogMode();
        return;
    }
    if (item_idx == FxRtShadows) {
        if (!BbSettings::Get().hw_rt_available.load(std::memory_order_acquire)) {
            SetDynamic(base_id + 0, "Off (No HW RT)", "Выкл (Нет HW RT)");
            out_choices.push_back(base_id + 0);
            out_selected_idx = 0;
            return;
        }
        if (BbSettings::Get().shadow_quality.load(std::memory_order_relaxed) == 0) {
            SetDynamic(base_id + 0, "Off (Shadows Off)", "Выкл (Тени выкл)");
            out_choices.push_back(base_id + 0);
            out_selected_idx = 0;
            return;
        }
        if (IsEffectsItemLockedByRtPreset(item_idx)) {
            SetRtManagedAutoValueDynamic(base_id + 0);
            out_choices.push_back(base_id + 0);
            out_selected_idx = 0;
            return;
        }
        SetDynamic(base_id + 0, "Off", "Выкл");
        SetDynamic(base_id + 1, "Low", "Низкие");
        SetDynamic(base_id + 2, "Medium", "Средние");
        SetDynamic(base_id + 3, "High", "Высокие");
        out_choices.push_back(base_id + 0);
        out_choices.push_back(base_id + 1);
        out_choices.push_back(base_id + 2);
        out_choices.push_back(base_id + 3);
        out_selected_idx = BbSettings::EffectiveRtShadowsMode();
        return;
    }
    if (item_idx == FxRtReflections) {
        if (!BbSettings::Get().hw_rt_available.load(std::memory_order_acquire)) {
            SetDynamic(base_id + 0, "Off (No HW RT)", "Выкл (Нет HW RT)");
            out_choices.push_back(base_id + 0);
            out_selected_idx = 0;
            return;
        }
        SetDynamic(base_id + 0, "Off", "Выкл");
        SetDynamic(base_id + 1, "Low (0.25x RT)", "Низкие (0.25x RT)");
        SetDynamic(base_id + 2, "Medium (0.50x RT)", "Средние (0.50x RT)");
        SetDynamic(base_id + 3, "High (Full RT)", "Высокие (Полный RT)");
        out_choices.push_back(base_id + 0);
        out_choices.push_back(base_id + 1);
        out_choices.push_back(base_id + 2);
        out_choices.push_back(base_id + 3);
        out_selected_idx = BbSettings::EffectiveRtReflectionsMode();
        return;
    }
    if (item_idx == FxRtGi) {
        if (IsEffectsItemLockedByRtPreset(item_idx)) {
            SetRtManagedAutoValueDynamic(base_id + 0);
            out_choices.push_back(base_id + 0);
            out_selected_idx = 0;
            return;
        }
        const bool hw_rt = BbSettings::Get().hw_rt_available.load(std::memory_order_acquire);
        SetDynamic(base_id + 0, "Off", "Выкл");
        SetDynamic(base_id + 1, "SSGI", "SSGI");
        out_choices.push_back(base_id + 0);
        out_choices.push_back(base_id + 1);
        if (hw_rt) {
            SetDynamic(base_id + 2, "RT-GI Low", "RT-GI Низкое");
            SetDynamic(base_id + 3, "RT-GI Medium", "RT-GI Среднее");
            SetDynamic(base_id + 4, "RT-GI High", "RT-GI Высокое");
            out_choices.push_back(base_id + 2);
            out_choices.push_back(base_id + 3);
            out_choices.push_back(base_id + 4);
        }
        out_selected_idx = std::min(BbSettings::EffectiveGiUiIndex(),
                                    static_cast<int>(out_choices.size()) - 1);
        return;
    }
    if (item_idx == FxCa || item_idx == FxBloom || item_idx == FxSsgi ||
        IsEffectsLightSlider(item_idx)) {
        // Rendered via native Scaleform `Widgets/Slider`.
        out_choices.push_back(EffectsSlotVal + u32(slot));
        out_selected_idx = 0;
        return;
    }
    if (IsEffectsRasterShadowAddonLocked(item_idx)) {
        const bool by_rt = BbSettings::EffectiveRtShadowsMode() > 0;
        SetDynamic(base_id + 0, by_rt ? "Off (RT)" : "Off (Shadows Off)",
                   by_rt ? "Выкл (RT)" : "Выкл (Тени выкл)");
        out_choices.push_back(base_id + 0);
        out_selected_idx = 0;
        return;
    }
    SetDynamic(base_id + 0, "Off", "Выкл");
    SetDynamic(base_id + 1, "On", "Вкл");
    out_choices.push_back(base_id + 0);
    out_choices.push_back(base_id + 1);
    out_selected_idx = GetEffectsItemActive(item_idx) ? 1 : 0;
}

void RefreshEffectsSlotTexts(int slot) {
    const int item_idx = ResolveEffectsItem(slot);
    const auto& meta = EffectsItems[item_idx];
    SetDynamic(EffectsSlotName + u32(slot), meta.name_en, meta.name_ru);
    SetDynamic(EffectsSlotHelp + u32(slot), meta.help_en, meta.help_ru);
    if (item_idx == FxRayTracing) {
        if (!BbSettings::Get().hw_rt_available.load(std::memory_order_acquire)) {
            SetDynamic(EffectsSlotHelp + u32(slot),
                       "Requires a GPU with Vulkan hardware ray tracing (VK_KHR_ray_query)",
                       "Требуется видеокарта с аппаратной трассировкой лучей (VK_KHR_ray_query)");
            SetDynamic(EffectsSlotVal + u32(slot), "Off (No HW RT)", "Выкл (Нет HW RT)");
            return;
        }
        const int p = BbSettings::EffectiveRtPreset();
        SetDynamic(EffectsSlotVal + u32(slot), BbSettings::RtPresetLabel(p, false),
                   BbSettings::RtPresetLabel(p, true));
        return;
    }
    if (item_idx == FxCaStyle) {
        const bool opt = BbSettings::Get().native_ca_mode.load(std::memory_order_relaxed) != 0;
        SetDynamic(EffectsSlotVal + u32(slot), opt ? "Optical" : "Default",
                   opt ? "Оптическая" : "Стандарт");
        return;
    }
    if (item_idx == 2 || item_idx == 3) {
        const int idx = GetMotionBlurItemChoiceIdx(item_idx);
        static constexpr const char* kEn[4] = {"Off", "Low", "Default", "High"};
        static constexpr const char* kRu[4] = {"Выкл", "Низкий", "Стандарт", "Высокий"};
        SetDynamic(EffectsSlotVal + u32(slot), kEn[idx], kRu[idx]);
        return;
    }
    if (item_idx == 4) {
        if (IsEffectsItemLockedByRtPreset(item_idx)) {
            const char* ao_lbl = BbSettings::EffectiveAoLogName();
            SetRtManagedHelpDynamic(EffectsSlotHelp + u32(slot), ao_lbl, ao_lbl);
            SetRtManagedAutoValueDynamic(EffectsSlotVal + u32(slot));
            return;
        }
        const bool hw_rt = BbSettings::Get().hw_rt_available.load(std::memory_order_acquire);
        const int ao_m = BbSettings::EffectiveAoMode();
        const int ao_a = BbSettings::EffectiveAoAlgorithm();
        const int idx = (ao_m <= 0) ? 0
                      : (ao_m == 1) ? 1
                      : (ao_a == 3 && hw_rt) ? 4 : ((ao_a == 2) ? 2 : 3);
        static constexpr const char* kEn[5] = {"Off", "Default", "XeGTAO", "VBAO", "RTAO"};
        static constexpr const char* kRu[5] = {"Выкл", "Стандарт", "XeGTAO", "VBAO", "RTAO"};
        SetDynamic(EffectsSlotVal + u32(slot), kEn[idx], kRu[idx]);
        return;
    }
    if (item_idx == 5) {
        if (BbSettings::Get().shadow_quality.load(std::memory_order_relaxed) == 0) {
            SetDynamic(EffectsSlotHelp + u32(slot),
                       "Disabled while Shadow Quality is Off (raise Shadow Quality in Graphics to re-enable)",
                       "Отключено, пока «Качество теней» = Выкл (повысьте «Качество теней» в разделе «Графика»)");
            SetDynamic(EffectsSlotVal + u32(slot), "Off (Shadows Off)", "Выкл (Тени выкл)");
            return;
        }
        const int idx = std::clamp(BbSettings::EffectiveDynamicShadowsUiIndex(), 0, 6);
        static constexpr const char* kEn[7] = {
            "Off", "Default", "Enhanced (Balanced)", "Enhanced (Full)",
            "RT Low", "RT Medium", "RT High"};
        static constexpr const char* kRu[7] = {
            "Выкл", "Стандарт", "Улучшенные (Баланс)", "Улучшенные (Полные)",
            "RT Низкие", "RT Средние", "RT Высокие"};
        if (IsEffectsItemLockedByRtPreset(item_idx)) {
            SetRtManagedHelpDynamic(EffectsSlotHelp + u32(slot), kEn[idx], kRu[idx]);
            SetRtManagedAutoValueDynamic(EffectsSlotVal + u32(slot));
            return;
        }
        SetDynamic(EffectsSlotVal + u32(slot), kEn[idx], kRu[idx]);
        return;
    }
    if (item_idx == 6) {
        const int idx = std::clamp(BbSettings::EffectiveReflectionsUiIndex(), 0, 5);
        static constexpr const char* kEn[6] = {
            "Off", "SSR Standard", "SSR Ultra", "RT Low", "RT Medium", "RT High"};
        static constexpr const char* kRu[6] = {
            "Выкл", "SSR Стандарт", "SSR Ультра", "RT Низкие", "RT Средние", "RT Высокие"};
        if (IsEffectsItemLockedByRtPreset(item_idx)) {
            SetRtManagedHelpDynamic(EffectsSlotHelp + u32(slot), kEn[idx], kRu[idx]);
            SetRtManagedAutoValueDynamic(EffectsSlotVal + u32(slot));
            return;
        }
        SetDynamic(EffectsSlotVal + u32(slot), kEn[idx], kRu[idx]);
        return;
    }
    if (item_idx == FxVolumetricFog) {
        const int idx = std::clamp(BbSettings::EffectiveVolumetricFogMode(), 0, 2);
        static constexpr const char* kEn[3] = {"Off", "Subtle", "Atmospheric"};
        static constexpr const char* kRu[3] = {"Выкл", "Лёгкий", "Атмосферный"};
        SetDynamic(EffectsSlotVal + u32(slot), kEn[idx], kRu[idx]);
        return;
    }
    if (item_idx == FxRtShadows) {
        if (!BbSettings::Get().hw_rt_available.load(std::memory_order_acquire)) {
            SetDynamic(EffectsSlotHelp + u32(slot),
                       "Requires a GPU with Vulkan hardware ray tracing (VK_KHR_ray_query)",
                       "Требуется видеокарта с аппаратной трассировкой лучей (VK_KHR_ray_query)");
            SetDynamic(EffectsSlotVal + u32(slot), "Off (No HW RT)", "Выкл (Нет HW RT)");
            return;
        }
        if (BbSettings::Get().shadow_quality.load(std::memory_order_relaxed) == 0) {
            SetDynamic(EffectsSlotHelp + u32(slot),
                       "Disabled while Shadow Quality is Off (raise Shadow Quality in Graphics to re-enable)",
                       "Отключено, пока «Качество теней» = Выкл (повысьте «Качество теней» в разделе «Графика»)");
            SetDynamic(EffectsSlotVal + u32(slot), "Off (Shadows Off)", "Выкл (Тени выкл)");
            return;
        }
        const int idx = std::clamp(BbSettings::EffectiveRtShadowsMode(), 0, 3);
        static constexpr const char* kEn[4] = {"Off", "Low", "Medium", "High"};
        static constexpr const char* kRu[4] = {"Выкл", "Низкие", "Средние", "Высокие"};
        if (IsEffectsItemLockedByRtPreset(item_idx)) {
            SetRtManagedHelpDynamic(EffectsSlotHelp + u32(slot), kEn[idx], kRu[idx]);
            SetRtManagedAutoValueDynamic(EffectsSlotVal + u32(slot));
            return;
        }
        SetDynamic(EffectsSlotVal + u32(slot), kEn[idx], kRu[idx]);
        return;
    }
    if (item_idx == FxRtReflections) {
        if (!BbSettings::Get().hw_rt_available.load(std::memory_order_acquire)) {
            SetDynamic(EffectsSlotHelp + u32(slot),
                       "Requires a GPU with Vulkan hardware ray tracing (VK_KHR_ray_query)",
                       "Требуется видеокарта с аппаратной трассировкой лучей (VK_KHR_ray_query)");
            SetDynamic(EffectsSlotVal + u32(slot), "Off (No HW RT)", "Выкл (Нет HW RT)");
            return;
        }
        const int idx = std::clamp(BbSettings::EffectiveRtReflectionsMode(), 0, 3);
        static constexpr const char* kEn[4] = {
            "Off", "Low (0.25x RT)", "Medium (0.50x RT)", "High (Full RT)"};
        static constexpr const char* kRu[4] = {
            "Выкл", "Низкие (0.25x RT)", "Средние (0.50x RT)", "Высокие (RT)"};
        SetDynamic(EffectsSlotVal + u32(slot), kEn[idx], kRu[idx]);
        return;
    }
    if (item_idx == FxRtGi) {
        const int idx = std::clamp(BbSettings::EffectiveGiUiIndex(), 0, 4);
        static constexpr const char* kEn[5] = {
            "Off", "SSGI", "RT-GI Low", "RT-GI Medium", "RT-GI High"};
        static constexpr const char* kRu[5] = {
            "Выкл", "SSGI", "RT-GI Низкое", "RT-GI Среднее", "RT-GI Высокое"};
        if (IsEffectsItemLockedByRtPreset(item_idx)) {
            SetRtManagedHelpDynamic(EffectsSlotHelp + u32(slot), kEn[idx], kRu[idx]);
            SetRtManagedAutoValueDynamic(EffectsSlotVal + u32(slot));
            return;
        }
        SetDynamic(EffectsSlotVal + u32(slot), kEn[idx], kRu[idx]);
        return;
    }
    if (item_idx == FxCa) {
        const int pct = BbSettings::EffectiveCaPercent();
        const std::string en_help = fmt::format(
            "Chromatic aberration intensity: {}% (0% = Off, default 100%, range 0..200%, step 10%)", pct);
        const std::string ru_help = fmt::format(
            "Интенсивность хром. аберрации: {}% (0% — выкл, станд. 100%, диапазон 0..200%, шаг 10%)", pct);
        SetDynamic(EffectsSlotHelp + u32(slot), en_help.c_str(), ru_help.c_str());
        const std::string lbl = fmt::format("{}%", pct);
        SetDynamic(EffectsSlotVal + u32(slot), lbl.c_str(), lbl.c_str());
        return;
    }
    if (item_idx == 7) {
        const int pct = BbSettings::EffectiveBloomPercent();
        const std::string en_help = fmt::format(
            "Bloom glow intensity: {}% (0% = Off, default 100%, range 0..250%, step 10%)", pct);
        const std::string ru_help = fmt::format(
            "Интенсивность свечения Bloom: {}% (0% — выкл, станд. 100%, диапазон 0..250%, шаг 10%)", pct);
        SetDynamic(EffectsSlotHelp + u32(slot), en_help.c_str(), ru_help.c_str());
        const std::string lbl = fmt::format("{}%", pct);
        SetDynamic(EffectsSlotVal + u32(slot), lbl.c_str(), lbl.c_str());
        return;
    }
    if (item_idx == FxSsgi) {
        const int pct = BbSettings::EffectiveUnifiedGiIntensityPercent();
        const std::string en_help = fmt::format(
            "Global Illumination bounce intensity: {}% (default 100%, range 20..200%, step 10%)", pct);
        const std::string ru_help = fmt::format(
            "Интенсивность отражённого света GI: {}% (станд. 100%, диапазон 20..200%, шаг 10%)", pct);
        SetDynamic(EffectsSlotHelp + u32(slot), en_help.c_str(), ru_help.c_str());
        const std::string lbl = fmt::format("{}%", pct);
        SetDynamic(EffectsSlotVal + u32(slot), lbl.c_str(), lbl.c_str());
        return;
    }
    if (IsEffectsLightSlider(item_idx)) {
        const int pct = GetEffectsLightPercent(item_idx);
        const std::string en_help = fmt::format("{}: {}% (0% = Off, default 100%, range 0..400%)",
                                                meta.name_en, pct);
        const std::string ru_help = fmt::format("{}: {}% (0% — выкл, станд. 100%, диапазон 0..400%)",
                                                meta.name_ru, pct);
        SetDynamic(EffectsSlotHelp + u32(slot), en_help.c_str(), ru_help.c_str());
        const std::string lbl = fmt::format("{}%", pct);
        SetDynamic(EffectsSlotVal + u32(slot), lbl.c_str(), lbl.c_str());
        return;
    }
    if (IsEffectsRasterShadowAddonLocked(item_idx)) {
        const bool by_rt = BbSettings::EffectiveRtShadowsMode() > 0;
        if (by_rt) {
            SetDynamic(EffectsSlotHelp + u32(slot),
                       "Automatically superseded by Hardware RT Shadows (soft penumbra & 3D contact shadows built-in)",
                       "Автоматически заменено аппаратными RT-тенями (мягкая полутень и 3D контактные тени уже встроены)");
            SetDynamic(EffectsSlotVal + u32(slot), "Off (RT)", "Выкл (RT)");
        } else {
            SetDynamic(EffectsSlotHelp + u32(slot),
                       "Requires Shadow Quality >= Default (raise Shadow Quality in Graphics to enable)",
                       "Требуется «Качество теней» не ниже Стандарт (повысьте в разделе «Графика»)");
            SetDynamic(EffectsSlotVal + u32(slot), "Off (Shadows Off)", "Выкл (Тени выкл)");
        }
        return;
    }
    const bool on = GetEffectsItemActive(item_idx);
    SetDynamic(EffectsSlotVal + u32(slot), on ? "On" : "Off", on ? "Вкл" : "Выкл");
}

inline bool IsEffectsInlineOnOffToggle(int item_idx) noexcept {
    // Strictly pure 2-state Off / On toggles use inline `< Off / On >` ComboBox arrows;
    // multi-choice rows (Motion Blur, AO, Dynamic Shadows, SSR) and named modes (Aberration Style)
    // open the native pop-up selection box on Confirm (while also supporting quick Left/Right).
    if (IsEffectsRasterShadowAddonLocked(item_idx)) {
        return false;
    }
    return item_idx == FxDof || item_idx == FxContactShadows || item_idx == FxPcss ||
           item_idx == FxHeatHaze || item_idx == FxFireFlicker;
}

void SyncEffectsSlotSliderWidget(u8* row, int slot, bool is_focused, int* out_mouse_target = nullptr) {
    const int item_idx = ResolveEffectsItem(slot);
    if (item_idx == FxCa) {
        SyncPageSlotSliderWidget(active_effects_page, row, slot, BbSettings::EffectiveCaPercent(),
                                 is_focused, nullptr, out_mouse_target,
                                 BbSettings::CaPercentMin, BbSettings::CaPercentMax,
                                 BbSettings::CaPercentStep);
        return;
    }
    if (item_idx == FxBloom) {
        SyncPageSlotSliderWidget(active_effects_page, row, slot, BbSettings::EffectiveBloomPercent(),
                                 is_focused, nullptr, out_mouse_target,
                                 BbSettings::BloomPercentMin, BbSettings::BloomPercentMax,
                                 BbSettings::BloomPercentStep);
        return;
    }
    if (item_idx == FxSsgi) {
        SyncPageSlotSliderWidget(active_effects_page, row, slot,
                                 BbSettings::EffectiveUnifiedGiIntensityPercent(),
                                 is_focused, nullptr, out_mouse_target,
                                 BbSettings::RtGiIntensityPercentMin,
                                 BbSettings::RtGiIntensityPercentMax,
                                 BbSettings::RtGiIntensityPercentStep);
        return;
    }
    if (IsEffectsLightSlider(item_idx)) {
        SyncPageSlotSliderWidget(active_effects_page, row, slot, GetEffectsLightPercent(item_idx),
                                 is_focused, nullptr, out_mouse_target,
                                 BbSettings::PlayerLightPercentMin,
                                 BbSettings::PlayerLightPercentMax,
                                 BbSettings::PlayerLightPercentStep);
        return;
    }
    const char16_t* combo_text =
        IsEffectsInlineOnOffToggle(item_idx) ? TextOf(EffectsSlotVal + u32(slot)) : nullptr;
    SyncPageSlotSliderWidget(active_effects_page, row, slot, -1, is_focused, combo_text);
}

void UpdateEffectsSlotRowDisplay(u8* row, int slot) {
    if (!row) return;
    std::vector<u32> choice_ids;
    int selected_idx = 0;
    BuildEffectsSlotChoices(slot, choice_ids, selected_idx);
    PopulateSelectRowChoices(row, FirstEffectsSlot + slot, choice_ids, selected_idx);
    const int sel = GetSelectedEffectsRow();
    SyncEffectsSlotSliderWidget(row, slot, slot == sel);
}

void RefreshEffectsPage() {
    effects_scroll = std::clamp(effects_scroll, 0, MaxEffectsScroll());
    for (int slot = 0; slot < EffectsSlotCount; ++slot) {
        RefreshEffectsSlotTexts(slot);
    }
    if (!ValidateActivePageRows(active_effects_page, EffectsSlotCount, &values[FirstEffectsSlot],
                                effects_slot_rows)) {
        return;
    }
    u8* const rows_begin = *reinterpret_cast<u8**>(active_effects_page + 0xe58);
    for (int slot = 0; slot < EffectsSlotCount; ++slot) {
        u8* const entry = rows_begin + slot * 0x90;
        *reinterpret_cast<const char16_t**>(entry + 0x00) = TextOf(EffectsSlotName + u32(slot));
        *reinterpret_cast<const char16_t**>(entry + 0x40) = TextOf(EffectsSlotHelp + u32(slot));
    }
    Game<void (PS4_SYSV_ABI*)(void*)>(ListDraw)(active_effects_page + 0xa70);
    Game<void (PS4_SYSV_ABI*)(void*)>(UpdatePageHelpBar)(active_effects_page);
    for (int slot = 0; slot < EffectsSlotCount; ++slot) {
        UpdateEffectsSlotRowDisplay(effects_slot_rows[slot], slot);
    }
    BbMenuEngine::SyncPortScrollBar(
        active_effects_page + BbMenuEngine::OptionPageLayout::kRootMovieClip, image_base,
        effects_scroll, EffectsSlotCount, ActiveEffectsItemCount());
}

void InitEffectsPage(void* page) {
    ClearActiveCustomPages();
    active_effects_page = static_cast<u8*>(page);
    effects_scroll = 0;
    effects_wrapped_from_top = false;
    LoadValues();
    for (int slot = 0; slot < EffectsSlotCount; ++slot) {
        RefreshEffectsSlotTexts(slot);
    }
    AddRows(page, pages[1].rows);
    if (ValidateActivePageRows(active_effects_page, EffectsSlotCount, &values[FirstEffectsSlot],
                               effects_slot_rows)) {
        for (int slot = 0; slot < EffectsSlotCount; ++slot) {
            UpdateEffectsSlotRowDisplay(effects_slot_rows[slot], slot);
        }
    }
    BbMenuEngine::SyncPortScrollBar(
        active_effects_page + BbMenuEngine::OptionPageLayout::kRootMovieClip, image_base,
        effects_scroll, EffectsSlotCount, ActiveEffectsItemCount());
}

void ApplyEffectsSlotChoiceIndex(u8* row, int slot, int choice_idx) {
    const int item_idx = ResolveEffectsItem(slot);
    if (item_idx == FxRayTracing) {
        if (!BbSettings::Get().hw_rt_available.load(std::memory_order_acquire)) {
            RefreshEffectsSlotTexts(slot);
            UpdateEffectsSlotRowDisplay(row, slot);
            return;
        }
        const int clamped = BbSettings::ClampRtPreset(choice_idx);
        if (clamped != BbSettings::EffectiveRtPreset()) {
            BbSettings::SetRtPreset(clamped);
            SyncSsaoLegacyFlag();
            SyncDynamicShadowsLegacyFlag();
            SyncSsrLegacyFlag();
            BbGuestHooks::ApplyGameEffects();
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
            RefreshEffectsPage();
            return;
        }
        RefreshEffectsSlotTexts(slot);
        UpdateEffectsSlotRowDisplay(row, slot);
        return;
    }
    if (IsEffectsItemLockedByRtPreset(item_idx)) {
        RefreshEffectsSlotTexts(slot);
        UpdateEffectsSlotRowDisplay(row, slot);
        return;
    }
    if (item_idx == FxCaStyle) {
        const int target_mode = (choice_idx != 0) ? 1 : 0;
        auto& s = BbSettings::Get();
        const int prev_mode = std::clamp(s.native_ca_mode.load(std::memory_order_relaxed), 0, 1);
        if (target_mode != prev_mode) {
            s.native_ca_mode.store(target_mode, std::memory_order_relaxed);
            s.native_postfx_tuning_chosen = true;
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
        }
        RefreshEffectsSlotTexts(slot);
        UpdateEffectsSlotRowDisplay(row, slot);
        return;
    }
    if (item_idx == 2 || item_idx == 3) {
        const int clamped = std::clamp(choice_idx, 0, 3);
        auto& s = BbSettings::Get();
        auto& target = (item_idx == 2) ? s.motion_blur_camera : s.motion_blur_object;
        if (clamped != target.load()) {
            target = clamped;
            SyncMotionBlurLegacyFlag();
            BbGuestHooks::ApplyGameEffects();
            BbSettings::Save();
        }
        RefreshEffectsSlotTexts(slot);
        UpdateEffectsSlotRowDisplay(row, slot);
        return;
    }
    if (item_idx == 4) {
        const bool hw_rt = BbSettings::Get().hw_rt_available.load(std::memory_order_acquire);
        const int max_ao = hw_rt ? 4 : 3;
        const int clamped = std::clamp(choice_idx, 0, max_ao);
        const int prev_preset = BbSettings::EffectiveRtPreset();
        const int prev_m = BbSettings::EffectiveAoMode();
        const int prev_a = BbSettings::EffectiveAoAlgorithm();
        const int prev_idx = (prev_m <= 0) ? 0
                           : (prev_m == 1) ? 1
                           : (prev_a == 3 && hw_rt) ? 4 : ((prev_a == 2) ? 2 : 3);
        if (clamped != prev_idx) {
            if (clamped <= 1) {
                BbSettings::SetAoMode(clamped);
            } else {
                const int target_algo = (clamped == 4) ? 3 : ((clamped == 2) ? 2 : 1);
                BbSettings::SetAoAlgorithm(target_algo);
                BbSettings::SetAoMode(2);
            }
            SyncSsaoLegacyFlag();
            BbGuestHooks::ApplyGameEffects();
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
            if (BbSettings::EffectiveRtPreset() != prev_preset) {
                RefreshEffectsPage();
                return;
            }
        }
        RefreshEffectsSlotTexts(slot);
        UpdateEffectsSlotRowDisplay(row, slot);
        return;
    }
    if (item_idx == 5) {
        if (BbSettings::Get().shadow_quality.load(std::memory_order_relaxed) == 0) {
            RefreshEffectsSlotTexts(slot);
            UpdateEffectsSlotRowDisplay(row, slot);
            return;
        }
        const bool hw_rt = BbSettings::Get().hw_rt_available.load(std::memory_order_acquire);
        const int max_sh = hw_rt ? 6 : 3;
        const int clamped = std::clamp(choice_idx, 0, max_sh);
        const int prev_preset = BbSettings::EffectiveRtPreset();
        const bool prev_rt_on = BbSettings::EffectiveRtShadowsMode() > 0;
        if (clamped != BbSettings::EffectiveDynamicShadowsUiIndex()) {
            BbSettings::SetDynamicShadowsUiIndex(clamped);
            SyncDynamicShadowsLegacyFlag();
            BbGuestHooks::ApplyGameEffects();
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
            const bool now_rt_on = BbSettings::EffectiveRtShadowsMode() > 0;
            if (BbSettings::EffectiveRtPreset() != prev_preset || now_rt_on != prev_rt_on) {
                RefreshEffectsPage();
                return;
            }
        }
        RefreshEffectsSlotTexts(slot);
        UpdateEffectsSlotRowDisplay(row, slot);
        return;
    }
    if (item_idx == 6) {
        const bool hw_rt = BbSettings::Get().hw_rt_available.load(std::memory_order_acquire);
        const int max_r = hw_rt ? 5 : 2;
        const int clamped = std::clamp(choice_idx, 0, max_r);
        const int prev_preset = BbSettings::EffectiveRtPreset();
        if (clamped != BbSettings::EffectiveReflectionsUiIndex()) {
            BbSettings::SetReflectionsUiIndex(clamped);
            SyncSsrLegacyFlag();
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
            if (BbSettings::EffectiveRtPreset() != prev_preset) {
                RefreshEffectsPage();
                return;
            }
        }
        RefreshEffectsSlotTexts(slot);
        UpdateEffectsSlotRowDisplay(row, slot);
        return;
    }
    if (item_idx == FxVolumetricFog) {
        const int clamped = std::clamp(choice_idx, 0, 2);
        if (clamped != BbSettings::EffectiveVolumetricFogMode()) {
            BbSettings::SetVolumetricFogMode(clamped);
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
        }
        RefreshEffectsSlotTexts(slot);
        UpdateEffectsSlotRowDisplay(row, slot);
        return;
    }
    if (item_idx == FxRtShadows) {
        if (!BbSettings::Get().hw_rt_available.load(std::memory_order_acquire) ||
            BbSettings::Get().shadow_quality.load(std::memory_order_relaxed) == 0) {
            RefreshEffectsSlotTexts(slot);
            UpdateEffectsSlotRowDisplay(row, slot);
            return;
        }
        const int clamped = std::clamp(choice_idx, 0, 3);
        const int prev_preset = BbSettings::EffectiveRtPreset();
        if (clamped != BbSettings::EffectiveRtShadowsMode()) {
            BbSettings::SetRtShadowsMode(clamped);
            BbGuestHooks::ApplyGameEffects();
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
            if (BbSettings::EffectiveRtPreset() != prev_preset) {
                RefreshEffectsPage();
                return;
            }
        }
        RefreshEffectsSlotTexts(slot);
        UpdateEffectsSlotRowDisplay(row, slot);
        return;
    }
    if (item_idx == FxRtReflections) {
        if (!BbSettings::Get().hw_rt_available.load(std::memory_order_acquire)) {
            RefreshEffectsSlotTexts(slot);
            UpdateEffectsSlotRowDisplay(row, slot);
            return;
        }
        const int clamped = std::clamp(choice_idx, 0, 3);
        const int prev_preset = BbSettings::EffectiveRtPreset();
        if (clamped != BbSettings::EffectiveRtReflectionsMode()) {
            BbSettings::SetRtReflectionsMode(clamped);
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
            if (BbSettings::EffectiveRtPreset() != prev_preset) {
                RefreshEffectsPage();
                return;
            }
        }
        RefreshEffectsSlotTexts(slot);
        UpdateEffectsSlotRowDisplay(row, slot);
        return;
    }
    if (item_idx == FxRtGi) {
        const bool hw_rt = BbSettings::Get().hw_rt_available.load(std::memory_order_acquire);
        const int max_gi = hw_rt ? 4 : 1;
        const int prev_preset = BbSettings::EffectiveRtPreset();
        const int prev_gi = BbSettings::EffectiveGiUiIndex();
        const int clamped = std::clamp(choice_idx, 0, max_gi);
        const bool vis_changed = (prev_gi > 0) != (clamped > 0);
        if (clamped != prev_gi) {
            BbSettings::SetGiUiIndex(clamped);
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
        }
        if (vis_changed || BbSettings::EffectiveRtPreset() != prev_preset) {
            RefreshEffectsPage();
            return;
        }
        RefreshEffectsSlotTexts(slot);
        UpdateEffectsSlotRowDisplay(row, slot);
        return;
    }
    if (item_idx == FxCa) {
        const int prev_pct = BbSettings::EffectiveCaPercent();
        const int target_pct =
            std::clamp(choice_idx, BbSettings::CaPercentMin, BbSettings::CaPercentMax);
        const bool visibility_changed = (prev_pct > 0) != (target_pct > 0);
        if (target_pct != prev_pct) {
            BbSettings::SetCaPercent(target_pct);
            SyncCaLegacyFlag();
            BbGuestHooks::ApplyGameEffects();
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
        }
        if (visibility_changed) {
            RefreshEffectsPage();
            return;
        }
        RefreshEffectsSlotTexts(slot);
        if (active_effects_page &&
            ValidateActivePageRows(active_effects_page, EffectsSlotCount, &values[FirstEffectsSlot],
                                   effects_slot_rows)) {
            u8* const rows_begin = *reinterpret_cast<u8**>(active_effects_page + 0xe58);
            u8* const entry = rows_begin + slot * 0x90;
            *reinterpret_cast<const char16_t**>(entry + 0x40) = TextOf(EffectsSlotHelp + u32(slot));
            Game<void (PS4_SYSV_ABI*)(void*)>(UpdatePageHelpBar)(active_effects_page);
        }
        UpdateEffectsSlotRowDisplay(row, slot);
        return;
    }
    if (item_idx == 7) {
        const int prev_pct = BbSettings::EffectiveBloomPercent();
        const int target_pct =
            std::clamp(choice_idx, BbSettings::BloomPercentMin, BbSettings::BloomPercentMax);
        const bool haze_state_changed = (prev_pct > 0) != (target_pct > 0);
        if (target_pct != prev_pct) {
            BbSettings::SetBloomPercent(target_pct);
            SyncBloomLegacyFlag();
            BbGuestHooks::ApplyGameEffects();
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
        }
        if (haze_state_changed) {
            RefreshEffectsPage();
            return;
        }
        RefreshEffectsSlotTexts(slot);
        if (active_effects_page &&
            ValidateActivePageRows(active_effects_page, EffectsSlotCount, &values[FirstEffectsSlot],
                                   effects_slot_rows)) {
            u8* const rows_begin = *reinterpret_cast<u8**>(active_effects_page + 0xe58);
            u8* const entry = rows_begin + slot * 0x90;
            *reinterpret_cast<const char16_t**>(entry + 0x40) = TextOf(EffectsSlotHelp + u32(slot));
            Game<void (PS4_SYSV_ABI*)(void*)>(UpdatePageHelpBar)(active_effects_page);
        }
        UpdateEffectsSlotRowDisplay(row, slot);
        return;
    }
    if (item_idx == FxSsgi) {
        const int target_pct = std::clamp(choice_idx, BbSettings::RtGiIntensityPercentMin,
                                          BbSettings::RtGiIntensityPercentMax);
        if (target_pct != BbSettings::EffectiveUnifiedGiIntensityPercent()) {
            BbSettings::SetUnifiedGiIntensityPercent(target_pct);
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
        }
        RefreshEffectsSlotTexts(slot);
        if (active_effects_page &&
            ValidateActivePageRows(active_effects_page, EffectsSlotCount, &values[FirstEffectsSlot],
                                   effects_slot_rows)) {
            u8* const rows_begin = *reinterpret_cast<u8**>(active_effects_page + 0xe58);
            u8* const entry = rows_begin + slot * 0x90;
            *reinterpret_cast<const char16_t**>(entry + 0x40) = TextOf(EffectsSlotHelp + u32(slot));
            Game<void (PS4_SYSV_ABI*)(void*)>(UpdatePageHelpBar)(active_effects_page);
        }
        UpdateEffectsSlotRowDisplay(row, slot);
        return;
    }
    if (IsEffectsLightSlider(item_idx)) {
        const int target_pct = std::clamp(choice_idx, BbSettings::PlayerLightPercentMin,
                                          BbSettings::PlayerLightPercentMax);
        if (target_pct != GetEffectsLightPercent(item_idx)) {
            SetEffectsLightPercent(item_idx, target_pct);
            BbSettings::Save();
            BbSysInfo::LogSettingsIfChanged();
        }
        RefreshEffectsSlotTexts(slot);
        if (active_effects_page &&
            ValidateActivePageRows(active_effects_page, EffectsSlotCount, &values[FirstEffectsSlot],
                                   effects_slot_rows)) {
            u8* const rows_begin = *reinterpret_cast<u8**>(active_effects_page + 0xe58);
            u8* const entry = rows_begin + slot * 0x90;
            *reinterpret_cast<const char16_t**>(entry + 0x40) = TextOf(EffectsSlotHelp + u32(slot));
            Game<void (PS4_SYSV_ABI*)(void*)>(UpdatePageHelpBar)(active_effects_page);
        }
        UpdateEffectsSlotRowDisplay(row, slot);
        return;
    }
    const bool new_active = (choice_idx != 0);
    if (new_active != GetEffectsItemActive(item_idx)) {
        SetEffectsItemActive(item_idx, new_active);
    }
    RefreshEffectsSlotTexts(slot);
    UpdateEffectsSlotRowDisplay(row, slot);
}

void StepEffectsSlotSetting(u8* row, int slot, int delta) {
    if (delta == 0) return;
    const int item_idx = ResolveEffectsItem(slot);
    if (item_idx == FxRayTracing) {
        if (!BbSettings::Get().hw_rt_available.load(std::memory_order_acquire)) {
            return;
        }
        const int count = BbSettings::Values::RtPresetCount;
        const int cur = BbSettings::EffectiveRtPreset();
        const int next = (cur + (delta > 0 ? 1 : (count - 1))) % count;
        PlayMenuStepSound();
        ApplyEffectsSlotChoiceIndex(row, slot, next);
        return;
    }
    if (IsEffectsItemLockedByRtPreset(item_idx) || IsEffectsRasterShadowAddonLocked(item_idx)) {
        return;
    }
    if (item_idx == FxCaStyle) {
        const int cur = (BbSettings::Get().native_ca_mode.load(std::memory_order_relaxed) != 0) ? 1 : 0;
        PlayMenuStepSound();
        ApplyEffectsSlotChoiceIndex(row, slot, cur ? 0 : 1);
        return;
    }
    if (item_idx == 2 || item_idx == 3) {
        const int cur = GetMotionBlurItemChoiceIdx(item_idx);
        const int next = (cur + (delta > 0 ? 1 : 3)) % 4;
        PlayMenuStepSound();
        ApplyEffectsSlotChoiceIndex(row, slot, next);
        return;
    }
    if (item_idx == 4) {
        const bool hw_rt = BbSettings::Get().hw_rt_available.load(std::memory_order_acquire);
        const int count = hw_rt ? 5 : 4;
        const int ao_m = BbSettings::EffectiveAoMode();
        const int ao_a = BbSettings::EffectiveAoAlgorithm();
        const int cur = (ao_m <= 0) ? 0
                      : (ao_m == 1) ? 1
                      : (ao_a == 3 && hw_rt) ? 4 : ((ao_a == 2) ? 2 : 3);
        const int next = (cur + (delta > 0 ? 1 : (count - 1))) % count;
        PlayMenuStepSound();
        ApplyEffectsSlotChoiceIndex(row, slot, next);
        return;
    }
    if (item_idx == 5) {
        if (BbSettings::Get().shadow_quality.load(std::memory_order_relaxed) == 0) {
            return;
        }
        const bool hw_rt = BbSettings::Get().hw_rt_available.load(std::memory_order_acquire);
        const int count = hw_rt ? 7 : 4;
        const int cur = std::min(BbSettings::EffectiveDynamicShadowsUiIndex(), count - 1);
        const int next = (cur + (delta > 0 ? 1 : (count - 1))) % count;
        PlayMenuStepSound();
        ApplyEffectsSlotChoiceIndex(row, slot, next);
        return;
    }
    if (item_idx == 6) {
        const bool hw_rt = BbSettings::Get().hw_rt_available.load(std::memory_order_acquire);
        const int count = hw_rt ? 6 : 3;
        const int cur = std::min(BbSettings::EffectiveReflectionsUiIndex(), count - 1);
        const int next = (cur + (delta > 0 ? 1 : (count - 1))) % count;
        PlayMenuStepSound();
        ApplyEffectsSlotChoiceIndex(row, slot, next);
        return;
    }
    if (item_idx == FxRtGi) {
        const bool hw_rt = BbSettings::Get().hw_rt_available.load(std::memory_order_acquire);
        const int count = hw_rt ? 5 : 2;
        const int cur = std::min(BbSettings::EffectiveGiUiIndex(), count - 1);
        const int next = (cur + (delta > 0 ? 1 : (count - 1))) % count;
        PlayMenuStepSound();
        ApplyEffectsSlotChoiceIndex(row, slot, next);
        return;
    }
    if (item_idx == FxVolumetricFog) {
        const int cur = BbSettings::EffectiveVolumetricFogMode();
        const int next = (cur + (delta > 0 ? 1 : 2)) % 3;
        PlayMenuStepSound();
        ApplyEffectsSlotChoiceIndex(row, slot, next);
        return;
    }
    if (item_idx == FxRtShadows) {
        if (!BbSettings::Get().hw_rt_available.load(std::memory_order_acquire) ||
            BbSettings::Get().shadow_quality.load(std::memory_order_relaxed) == 0) {
            return;
        }
        const int cur = BbSettings::EffectiveRtShadowsMode();
        const int next = (cur + (delta > 0 ? 1 : 3)) % 4;
        PlayMenuStepSound();
        ApplyEffectsSlotChoiceIndex(row, slot, next);
        return;
    }
    if (item_idx == FxRtReflections) {
        if (!BbSettings::Get().hw_rt_available.load(std::memory_order_acquire)) {
            return;
        }
        const int cur = BbSettings::EffectiveRtReflectionsMode();
        const int next = (cur + (delta > 0 ? 1 : 3)) % 4;
        PlayMenuStepSound();
        ApplyEffectsSlotChoiceIndex(row, slot, next);
        return;
    }
    if (item_idx == 0) {
        const int cur = BbSettings::EffectiveCaPercent();
        const int raw = std::clamp(cur + delta, BbSettings::CaPercentMin, BbSettings::CaPercentMax);
        const int next = std::clamp(
            ((raw + BbSettings::CaPercentStep / 2) / BbSettings::CaPercentStep) *
                BbSettings::CaPercentStep,
            BbSettings::CaPercentMin, BbSettings::CaPercentMax);
        if (next != cur) {
            PlayMenuStepSound();
            ApplyEffectsSlotChoiceIndex(row, slot, next);
        }
        return;
    }
    if (item_idx == 7) {
        const int cur = BbSettings::EffectiveBloomPercent();
        const int raw = std::clamp(cur + delta, BbSettings::BloomPercentMin, BbSettings::BloomPercentMax);
        const int next = std::clamp(
            ((raw + BbSettings::BloomPercentStep / 2) / BbSettings::BloomPercentStep) *
                BbSettings::BloomPercentStep,
            BbSettings::BloomPercentMin, BbSettings::BloomPercentMax);
        if (next != cur) {
            PlayMenuStepSound();
            ApplyEffectsSlotChoiceIndex(row, slot, next);
        }
        return;
    }
    if (item_idx == FxSsgi) {
        const int cur = BbSettings::EffectiveUnifiedGiIntensityPercent();
        const int raw = std::clamp(cur + delta, BbSettings::RtGiIntensityPercentMin,
                                   BbSettings::RtGiIntensityPercentMax);
        const int next = std::clamp(
            ((raw + BbSettings::RtGiIntensityPercentStep / 2) / BbSettings::RtGiIntensityPercentStep) *
                BbSettings::RtGiIntensityPercentStep,
            BbSettings::RtGiIntensityPercentMin, BbSettings::RtGiIntensityPercentMax);
        if (next != cur) {
            PlayMenuStepSound();
            ApplyEffectsSlotChoiceIndex(row, slot, next);
        }
        return;
    }
    if (IsEffectsLightSlider(item_idx)) {
        const int cur = GetEffectsLightPercent(item_idx);
        const int raw = std::clamp(cur + delta, BbSettings::PlayerLightPercentMin,
                                   BbSettings::PlayerLightPercentMax);
        const int next = std::clamp(
            ((raw + BbSettings::PlayerLightPercentStep / 2) / BbSettings::PlayerLightPercentStep) *
                BbSettings::PlayerLightPercentStep,
            BbSettings::PlayerLightPercentMin, BbSettings::PlayerLightPercentMax);
        if (next != cur) {
            PlayMenuStepSound();
            ApplyEffectsSlotChoiceIndex(row, slot, next);
        }
        return;
    }
    const bool cur = GetEffectsItemActive(item_idx);
    PlayMenuStepSound();
    ApplyEffectsSlotChoiceIndex(row, slot, cur ? 0 : 1);
}

void ShowCapturePrompt(u8* row, int slot, int k, const std::string& captured_text, bool is_pad) {
    std::string primary, alt;
    if (is_pad) {
        SplitBinding(BbSettings::GetPadBinding(k), primary, alt);
    } else {
        SplitBinding(BbSettings::GetKeyBinding(k), primary, alt);
    }
    std::string en, ru;
    if (!capturing_alt) {
        if (is_pad) {
            en = captured_text.empty() ? "[ Press Button... ]" : ("[ " + captured_text + " ... ]");
            ru = captured_text.empty() ? "[ Нажмите кнопку... ]" : ("[ " + captured_text + " ... ]");
        } else {
            en = captured_text.empty() ? "[ Press Key... ]" : ("[ " + captured_text + " ... ]");
            ru = captured_text.empty() ? "[ Нажмите клавишу... ]" : ("[ " + captured_text + " ... ]");
        }
    } else {
        const std::string a_en = captured_text.empty()
                                     ? (is_pad ? "[ +Alt Button... ]" : "[ +Alt Key... ]")
                                     : ("[ " + captured_text + " ... ]");
        const std::string a_ru = captured_text.empty()
                                     ? (is_pad ? "[ +2-я кн.... ]" : "[ +2-я кл.... ]")
                                     : ("[ " + captured_text + " ... ]");
        if (is_pad) {
            const bool ps = ControlsPlayStationStyle();
            en = BbSettings::FormatPadBinding(primary, ps, false) + " / " + a_en;
            ru = BbSettings::FormatPadBinding(primary, ps, true) + " / " + a_ru;
        } else {
            en = BbSettings::FormatKeyBinding(primary, false) + " / " + a_en;
            ru = BbSettings::FormatKeyBinding(primary, true) + " / " + a_ru;
        }
    }
    SetDynamic(ControlsSlotVal + u32(slot), en.c_str(), ru.c_str());
    UpdateSlotRowDisplay(row, slot);
}

void StepPadCapture(u8* row, int slot, int p) {
    const long long now = NowSteadyMs();
    last_capture_step_ms.store(now, std::memory_order_relaxed);
    bool cancel_down = false;
    bool delete_down = false;
    std::vector<std::string> pad_down = CollectDownGamepadTokens(&cancel_down, &delete_down);
    bool kb_esc = false;
    const std::vector<std::string> kb_down = CollectDownTokens(&kb_esc);
    if (kb_esc) cancel_down = true;

    if (capture_phase == CapturePhase::WaitInitialRelease) {
        captured_wheel.store(0, std::memory_order_relaxed);
        if (!cancel_down && !delete_down && pad_down.empty() && kb_down.empty()) {
            capture_phase = CapturePhase::WaitPressAndRelease;
            capture_started_ms = now;
        }
        return;
    }
    if (capture_phase == CapturePhase::WaitEscapeRelease) {
        if (!cancel_down && pad_down.empty()) {
            RefreshSlotTexts(slot);
            UpdateSlotRowDisplay(row, slot);
            capture_cooldown_ms.store(now + 300, std::memory_order_relaxed);
            capturing_action.store(-1, std::memory_order_relaxed);
            capturing_is_pad = false;
        }
        return;
    }
    if (cancel_down) {
        capture_phase = CapturePhase::WaitEscapeRelease;
        return;
    }
    if (captured_tokens.empty() && capture_started_ms > 0 && now - capture_started_ms > 8000) {
        RefreshSlotTexts(slot);
        UpdateSlotRowDisplay(row, slot);
        capture_cooldown_ms.store(now + 300, std::memory_order_relaxed);
        capturing_action.store(-1, std::memory_order_relaxed);
        capturing_is_pad = false;
        return;
    }
    if (delete_down && captured_tokens.empty()) {
        std::string primary, alt;
        SplitBinding(BbSettings::GetPadBinding(p), primary, alt);
        if (capturing_alt) {
            BbSettings::SetPadBinding(p, primary);
        } else {
            BbSettings::SetPadBinding(p, "");
        }
        BbSettings::Save();
        RefreshControlsPage();
        PlayMenuClickSound();
        capture_cooldown_ms.store(now + 300, std::memory_order_relaxed);
        capturing_action.store(-1, std::memory_order_relaxed);
        capturing_is_pad = false;
        return;
    }
    if (!pad_down.empty() && captured_tokens.empty()) {
        captured_tokens.push_back(pad_down.front());
        const bool ps = ControlsPlayStationStyle();
        const std::string preview = BbSettings::FormatPadBinding(captured_tokens.front(), ps, RussianTexts());
        if (preview != last_capture_preview) {
            last_capture_preview = preview;
            ShowCapturePrompt(row, slot, p, preview, true);
        }
        return;
    }
    if (pad_down.empty() && !captured_tokens.empty()) {
        const std::string new_binding = captured_tokens.front();
        std::string primary, alt;
        SplitBinding(BbSettings::GetPadBinding(p), primary, alt);
        if (capturing_alt) {
            alt = new_binding;
            BbSettings::SetPadBinding(p, JoinBinding(primary, alt));
        } else {
            BbSettings::SetPadBinding(p, new_binding);
        }
        BbSettings::Save();
        RefreshControlsPage();
        PlayMenuClickSound();
        capture_cooldown_ms.store(now + 300, std::memory_order_relaxed);
        capturing_action.store(-1, std::memory_order_relaxed);
        capturing_is_pad = false;
    }
}

void StepKeyCapture(u8* row, int slot, int k) {
    last_capture_step_ms.store(NowSteadyMs(), std::memory_order_relaxed);
    bool escape_down = false;
    std::vector<std::string> down = CollectDownTokens(&escape_down);

    if (capture_phase == CapturePhase::WaitInitialRelease) {
        captured_wheel.store(0, std::memory_order_relaxed);
        if (!escape_down && down.empty()) {
            capture_phase = CapturePhase::WaitPressAndRelease;
        }
        return;
    }
    if (capture_phase == CapturePhase::WaitEscapeRelease) {
        captured_wheel.store(0, std::memory_order_relaxed);
        if (!escape_down && down.empty()) {
            RefreshSlotTexts(slot);
            UpdateSlotRowDisplay(row, slot);
            capture_cooldown_ms.store(NowSteadyMs() + 300, std::memory_order_relaxed);
            capturing_action.store(-1, std::memory_order_relaxed);
        }
        return;
    }
    if (escape_down) {
        capture_phase = CapturePhase::WaitEscapeRelease;
        return;
    }
    const int wheel_dir = captured_wheel.exchange(0, std::memory_order_relaxed);
    if (wheel_dir != 0) {
        const std::string wheel_tok = wheel_dir > 0 ? "Wheel Up" : "Wheel Down";
        for (const std::string& tok : down) {
            if (IsModifierToken(tok) && captured_tokens.size() < 2 &&
                std::find(captured_tokens.begin(), captured_tokens.end(), tok) == captured_tokens.end()) {
                captured_tokens.push_back(tok);
            }
        }
        if (std::find(captured_tokens.begin(), captured_tokens.end(), wheel_tok) == captured_tokens.end()) {
            captured_tokens.push_back(wheel_tok);
        }
        down.clear(); // Commit wheel binding immediately
    }
    for (const std::string& tok : down) {
        if (captured_tokens.size() < 3 &&
            std::find(captured_tokens.begin(), captured_tokens.end(), tok) == captured_tokens.end()) {
            captured_tokens.push_back(tok);
        }
    }
    if (!down.empty() && !captured_tokens.empty()) {
        std::string preview;
        for (std::size_t i = 0; i < captured_tokens.size(); ++i) {
            if (i > 0) preview += " + ";
            preview += captured_tokens[i];
        }
        if (preview != last_capture_preview) {
            last_capture_preview = preview;
            ShowCapturePrompt(row, slot, k, preview, false);
        }
        return;
    }
    if (down.empty() && !captured_tokens.empty()) {
        // Order modifiers first so chords like Left Shift + Mouse Left are canonical.
        std::stable_partition(captured_tokens.begin(), captured_tokens.end(), IsModifierToken);
        std::string new_binding;
        for (std::size_t i = 0; i < captured_tokens.size(); ++i) {
            if (i > 0) new_binding += "+";
            new_binding += captured_tokens[i];
        }
        if (!capturing_alt && new_binding == "Right") {
            capturing_alt = true;
            captured_tokens.clear();
            last_capture_preview.clear();
            PlayMenuClickSound();
            ShowCapturePrompt(row, slot, k, {}, false);
            return;
        }
        std::string primary, alt;
        SplitBinding(BbSettings::GetKeyBinding(k), primary, alt);
        if (capturing_alt) {
            if (new_binding == "Delete") {
                alt.clear();
            } else {
                alt = new_binding;
            }
            BbSettings::SetKeyBinding(k, JoinBinding(primary, alt));
        } else if (new_binding == "Delete") {
            BbSettings::SetKeyBinding(k, "");
        } else {
            BbSettings::SetKeyBinding(k, new_binding);
            if (k == BbSettings::KeyAdditionalDebug &&
                BbSettings::GetKeyBinding(BbSettings::KeyDebug) == new_binding) {
                BbSettings::SetKeyBinding(BbSettings::KeyDebug, "");
            } else if (k == BbSettings::KeyDebug &&
                       BbSettings::GetKeyBinding(BbSettings::KeyAdditionalDebug) == new_binding) {
                BbSettings::SetKeyBinding(BbSettings::KeyAdditionalDebug, "");
            }
        }
        BbSettings::Save();
        RefreshControlsPage();
        PlayMenuClickSound();
        capture_cooldown_ms.store(NowSteadyMs() + 300, std::memory_order_relaxed);
        capturing_action.store(-1, std::memory_order_relaxed);
    }
}

// ---- Hooks ----
using ControlsContentFn = void (PS4_SYSV_ABI*)(void*, u8*);
ControlsContentFn controls_content_original = nullptr;
ControlsContentFn environment_content_original = nullptr;

void PS4_SYSV_ABI EnvironmentContentHook(void* page, u8* game_settings) {
    ClearActiveCustomPages();
    if (!values_valid) {
        LoadValues();
    }
    // Pure System -> Audio page: Music (111003), Sound Effects (111004), Voice (111005), Audio Output.
    // Subtitles and Display HUD now live in System -> Display.
    using SliderFn = void (PS4_SYSV_ABI*)(void*, void*, u8*, const u8*);
    const u8 default_vol = 5; // comfortable PC default (replaces loud PS4 10/10/10 on Reset to Defaults)
    struct AudioSliderSpec {
        std::size_t offset;
        u32 name_id;
        u32 help_id;
    };
    static constexpr AudioSliderSpec kAudioSliders[3] = {
        {BbMenuEngine::OptionPageSettingsLayout::kMusicVolume, 111003, 111103},
        {BbMenuEngine::OptionPageSettingsLayout::kSeVolume,    111004, 111104},
        {BbMenuEngine::OptionPageSettingsLayout::kVoiceVolume, 111005, 111105},
    };
    if (game_settings) {
        for (const auto& sp : kAudioSliders) {
            alignas(16) u8 pair[2 * TextSize] = {};
            MakeTexts(pair, sp.name_id, sp.help_id);
            Game<SliderFn>(SliderRow)(page, pair, game_settings + sp.offset, &default_vol);
            DestroyTexts(pair);
        }
    }
    const int cur_mode = std::clamp(BbSettings::Get().audio_mode.load(std::memory_order_relaxed), 0,
                                    BbSettings::AudioModeCount - 1);
    values[AudioModeField] = cur_mode;
    applied[AudioModeField] = cur_mode;
    default_values[AudioModeField] = BbSettings::AudioStereo;
    AddRows(page, env_audio_rows);
}

void InitControlsOrKeyBindingsPage(void* page, u8* game_settings, bool is_keybinds) {
    ClearActiveCustomPages();
    active_controls_page = static_cast<u8*>(page);
    active_controls_is_keybinds = is_keybinds;
    keybinds_gamepad_layout = is_keybinds && ResolveKeyBindingsGamepadLayout();
    in_controls_page.store(true, std::memory_order_relaxed);
    BbPrompts::SetControlsGuideActive(false);
    if (game_settings) {
        active_game_settings = game_settings;
    }
    controls_scroll = 0;
    controls_wrapped_from_top = false;
    capture_cooldown_ms.store(NowSteadyMs() + 250, std::memory_order_relaxed);
    LoadValues();
    for (int slot = 0; slot < ControlsSlotCount; ++slot) {
        RefreshSlotTexts(slot);
    }
    AddRows(page, controls_rows);
    if (ValidateActivePageRows(active_controls_page, ControlsSlotCount, &values[FirstSlot], slot_rows)) {
        for (int slot = 0; slot < ControlsSlotCount; ++slot) {
            UpdateSlotRowDisplay(slot_rows[slot], slot);
        }
    }
    BbMenuEngine::SyncPortScrollBar(
        active_controls_page + BbMenuEngine::OptionPageLayout::kRootMovieClip, image_base,
        controls_scroll, ControlsSlotCount, ActiveControlsCount());
}

void InitKeyBindingsPage(void* page) {
    InitControlsOrKeyBindingsPage(page, nullptr, true);
}

void PS4_SYSV_ABI ControlsContentHook(void* page, u8* game_settings) {
    InitControlsOrKeyBindingsPage(page, game_settings, false);
}

using OptionsPageNavigateFn = void (PS4_SYSV_ABI*)(u8*, u8*, float);
OptionsPageNavigateFn options_page_navigate_original = nullptr;
std::atomic<long long> last_direct_wheel_ms{0};
const u8* scrollbar_drag_page = nullptr;

bool AnySlotPopupOpen(u8* const* rows, int slot_count) {
    for (int s = 0; s < slot_count; ++s) {
        if (rows[s] && rows[s][0x3c0] != 0) {
            return true;
        }
    }
    return false;
}

void HandleScrollablePageNavigate(u8* page, u8* input, float frame_time, int slot_count, int max_scroll,
                                  int& scroll, bool& wrapped_from_top, const int* first_val_ptr, u8** rows,
                                  int total_items, void (*refresh_fn)(), void (*sync_sliders_fn)(int)) {
    const bool popup_was_open = AnySlotPopupOpen(rows, slot_count);
    if (popup_was_open) {
        scrollbar_drag_page = nullptr;
    }

    if (!popup_was_open && max_scroll > 0) {
        last_direct_wheel_ms.store(NowSteadyMs(), std::memory_order_relaxed);
        if (const int wheel = BbMenuPointer::TakeWheelSteps(); wheel != 0) {
            BbMenuPointer::LockHoverAtCurrentPointer();
            int cur_sel = GetSelectedPageRow(page);
            bool changed = false;
            int rem = -wheel; // +down, -up
            if (rem < 0 && cur_sel == slot_count) {
                // Step off Defaults back onto the last visible setting row first.
                cur_sel = slot_count - 1;
                *reinterpret_cast<int*>(page + 0xae8) = -1;
                *reinterpret_cast<int*>(page + 0xae4) = cur_sel;
                BbMenuPointer::MoveListCursor(page + 0xa70, cur_sel);
                ++rem;
                changed = true;
            }
            if (rem != 0) {
                const int next_scroll = std::clamp(scroll + rem, 0, max_scroll);
                const int used = next_scroll - scroll;
                if (used != 0) {
                    scroll = next_scroll;
                    rem -= used;
                    changed = true;
                }
            }
            if (rem != 0) {
                const int next_sel = std::clamp(cur_sel + rem, 0, slot_count);
                if (next_sel != cur_sel) {
                    *reinterpret_cast<int*>(page + 0xae8) = -1;
                    *reinterpret_cast<int*>(page + 0xae4) = next_sel;
                    BbMenuPointer::MoveListCursor(page + 0xa70, next_sel);
                    changed = true;
                }
            }
            if (changed) {
                wrapped_from_top = false;
                refresh_fn();
                PlayMenuStepSound();
            }
        }

        if (!BbMenuPointer::LeftMouseHeld()) {
            scrollbar_drag_page = nullptr;
        } else if (BbMenuPointer::PointerActive()) {
            const float px = BbMenuPointer::PointerX();
            const float py = BbMenuPointer::PointerY();
            // Full-height PortScrollBarV in ControllSetting (Sprite 138 at stage_y = 206.7,
            // local y = -48.7, sy = 1.62 -> stage_y = 158.0, track span = 536 px).
            constexpr float sb_y = 158.0f;
            constexpr float track_top = sb_y + 8.0f;
            constexpr float track_h = 536.0f;
            constexpr float track_bot = track_top + track_h;
            const bool over_sb_x = (px >= 1396.0f && px <= 1446.0f);
            if (scrollbar_drag_page == page) {
                BbMenuPointer::ConsumePendingClick();
                const float ratio = std::clamp((py - track_top) / track_h, 0.0f, 1.0f);
                const int next_scroll = std::clamp(int(std::lround(ratio * float(max_scroll))), 0, max_scroll);
                if (next_scroll != scroll) {
                    scroll = next_scroll;
                    wrapped_from_top = false;
                    refresh_fn();
                    PlayMenuStepSound();
                }
                BbMenuEngine::SyncPortScrollBar(
                    page + BbMenuEngine::OptionPageLayout::kRootMovieClip, image_base,
                    scroll, slot_count, total_items);
                return;
            }
            if (over_sb_x && py >= sb_y - 24.0f && py <= track_bot + 32.0f &&
                BbMenuPointer::ConsumePendingClick()) {
                if (py < track_top) {
                    if (scroll > 0) {
                        --scroll;
                        wrapped_from_top = false;
                        refresh_fn();
                        PlayMenuStepSound();
                    }
                } else if (py > track_bot) {
                    if (scroll < max_scroll) {
                        ++scroll;
                        wrapped_from_top = false;
                        refresh_fn();
                        PlayMenuStepSound();
                    }
                } else {
                    scrollbar_drag_page = page;
                    const float ratio = std::clamp((py - track_top) / track_h, 0.0f, 1.0f);
                    const int next_scroll = std::clamp(int(std::lround(ratio * float(max_scroll))), 0, max_scroll);
                    if (next_scroll != scroll) {
                        scroll = next_scroll;
                        wrapped_from_top = false;
                        refresh_fn();
                        PlayMenuStepSound();
                    }
                }
                BbMenuEngine::SyncPortScrollBar(
                    page + BbMenuEngine::OptionPageLayout::kRootMovieClip, image_base,
                    scroll, slot_count, total_items);
                return;
            }
        }
    }

    const int pre_sel = GetSelectedPageRow(page);
    options_page_navigate_original(page, input, frame_time);
    if (!ValidateActivePageRows(page, slot_count, first_val_ptr, rows)) {
        return;
    }
    BbMenuEngine::SyncPortScrollBar(
        page + BbMenuEngine::OptionPageLayout::kRootMovieClip, image_base,
        scroll, slot_count, total_items);
    if (popup_was_open || AnySlotPopupOpen(rows, slot_count)) {
        return;
    }
    const int hover_sel = BbMenuPointer::PostHoverCursor(page + 0xa70, pre_sel);
    int new_sel = GetSelectedPageRow(page);
    if (pre_sel == slot_count && hover_sel >= 0 && hover_sel < slot_count && new_sel == slot_count) {
        // Mouse pointer or wheel moved from Defaults onto one of the list rows: activate that row.
        *reinterpret_cast<int*>(page + 0xae8) = -1;
        *reinterpret_cast<int*>(page + 0xae4) = hover_sel;
        new_sel = hover_sel;
        wrapped_from_top = false;
        Game<void (PS4_SYSV_ABI*)(void*)>(UpdatePageHelpBar)(page);
        sync_sliders_fn(new_sel);
        return;
    }
    if (new_sel != hover_sel) {
        if (pre_sel == slot_count - 1 && hover_sel == slot_count - 1 && new_sel == slot_count && scroll < max_scroll) {
            ++scroll;
            wrapped_from_top = false;
            *reinterpret_cast<int*>(page + 0xae8) = -1;
            Game<int (PS4_SYSV_ABI*)(void*, u32)>(ListSelect)(page + 0xa70, u32(slot_count - 1));
            Game<void (PS4_SYSV_ABI*)(void*)>(ListShow)(page + 0xa70);
            refresh_fn();
            return;
        }
        if (pre_sel == 0 && hover_sel == 0 && new_sel == slot_count) {
            if (scroll > 0) {
                --scroll;
                wrapped_from_top = false;
                *reinterpret_cast<int*>(page + 0xae8) = -1;
                Game<int (PS4_SYSV_ABI*)(void*, u32)>(ListSelect)(page + 0xa70, 0);
                Game<void (PS4_SYSV_ABI*)(void*)>(ListShow)(page + 0xa70);
                refresh_fn();
                return;
            }
            wrapped_from_top = true;
        } else if (hover_sel == slot_count && new_sel == slot_count - 1 &&
                   wrapped_from_top && scroll != max_scroll) {
            scroll = max_scroll;
            wrapped_from_top = false;
            refresh_fn();
            return;
        } else if (hover_sel == slot_count && new_sel == 0 && scroll != 0) {
            scroll = 0;
            wrapped_from_top = false;
            refresh_fn();
            return;
        } else {
            wrapped_from_top = false;
        }
    } else if (new_sel != pre_sel) {
        wrapped_from_top = false;
    }
    sync_sliders_fn(new_sel);
}

void SyncAllControlsSliders(int new_sel) {
    if (!ValidateActivePageRows(active_controls_page, ControlsSlotCount, &values[FirstSlot], slot_rows)) {
        return;
    }
    for (int slot = 0; slot < ControlsSlotCount; ++slot) {
        SyncSlotSliderWidget(slot_rows[slot], slot, slot == new_sel);
    }
}

void SyncAllDisplaySliders(int new_sel) {
    const int slot_cnt = ActiveDisplaySlotCount();
    if (!ValidateActivePageRows(active_display_page, slot_cnt, &values[FirstDisplaySlot],
                                display_slot_rows)) {
        return;
    }
    for (int slot = 0; slot < slot_cnt; ++slot) {
        SyncDisplaySlotSliderWidget(display_slot_rows[slot], slot, slot == new_sel);
    }
}

void SyncAllEffectsSliders(int new_sel) {
    if (!ValidateActivePageRows(active_effects_page, EffectsSlotCount, &values[FirstEffectsSlot],
                                effects_slot_rows)) {
        return;
    }
    for (int slot = 0; slot < EffectsSlotCount; ++slot) {
        SyncEffectsSlotSliderWidget(effects_slot_rows[slot], slot, slot == new_sel);
    }
}

void ResetDisplayPageToDefaults() {
    auto& s = BbSettings::Get();
    if (!active_display_is_graphics) {
        // System -> Display defaults (screen/output settings only; keeps Graphics untouched).
        disp_aspect = BbSettings::AspectAuto;
        menu_outputs = BbSettings::Outputs(disp_aspect);
        disp_output_idx =
            MenuOutputIndex(disp_aspect, BbSettings::NearestOutput(disp_aspect, BbSettings::Monitor()));
        s.output_res = BbSettings::PackSize(MenuOutput(disp_aspect, disp_output_idx));
        s.output_res_auto = true;
        MarkDisplayHeavyDirty();
        CommitDebouncedDisplaySettings(s, true);
        s.output_res_auto = true;
        s.window_mode = BbSettings::WindowModeBorderless;
        s.window_mode_chosen = true;
        s.fps_limit_auto = true;
        const int mon_hz = BbSettings::MonitorRefreshHz();
        const int target_fps = (mon_hz >= 30) ? mon_hz : 0;
        s.fps_limit = target_fps;
        BbFrameRate::SetLimit(target_fps);
        s.background_fps_limit = 30;
        BbFrameRate::SetBackgroundLimit(30);
        s.low_latency = BbSettings::LowLatencyOn;
        Vulkan::LowLatency::SyncModeIfChanged();
        bool need_swapchain = false;
        if (s.vsync_mode.load() != BbSettings::VsyncFast) {
            s.vsync_mode = BbSettings::VsyncFast;
            s.vsync_mode_chosen = true;
            need_swapchain = true;
        }
        if (s.hdr_output.load()) {
            s.hdr_output = false;
            need_swapchain = true;
        }
        const float os_peak = s.display_hdr_peak_nits.load(std::memory_order_relaxed);
        const float reset_peak = (os_peak >= 300.0f && os_peak <= 4000.0f)
                                     ? (std::round(os_peak / 10.0f) * 10.0f)
                                     : 1000.0f;
        s.hdr_peak_nits.store(std::clamp(reset_peak, 300.0f, 4000.0f), std::memory_order_relaxed);
        s.hdr_peak_chosen.store(false, std::memory_order_relaxed);
        s.hdr_paper_white.store(200.0f, std::memory_order_relaxed);
        s.hdr_paper_white_chosen.store(false, std::memory_order_relaxed);
        s.hdr_ui_nits.store(200.0f, std::memory_order_relaxed);
        s.hdr_ui_nits_chosen.store(false, std::memory_order_relaxed);
        s.hdr_highlight_boost.store(1.0f, std::memory_order_relaxed);
        s.hdr_color_preserve.store(0.80f, std::memory_order_relaxed);
        s.hdr_compare.store(false, std::memory_order_relaxed);
        s.hdr_debug.store(false, std::memory_order_relaxed);
        s.true_black_hdr = true;
        SetNativeDisplayHud(true, false);
        SetNativeSubtitles(true, false);
        if (auto* opt = ActiveSystemOptions()) {
            QueueNativeOptionsDiskSync(*opt);
            RequestNativeSaveFlag();
        }
        s.show_fps = false;
        s.show_additional_debug = false;
        if (need_swapchain) {
            s.swapchain_generation.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        // System -> Graphics defaults (rendering/quality settings only; keeps Display untouched).
        disp_upscaler_choice = DispUpOff;
        disp_upscale_preset = BbSettings::NativeAA;
        disp_aa_mode = AaFxaa;
        MarkDisplayHeavyDirty();
        CommitDebouncedDisplaySettings(s, true);
        SetSharpnessStep(4, false);
        s.frame_generation = BbSettings::FrameGenOff;
        s.object_motion = true;
        s.object_motion_chosen = false;
        s.texture_quality = 0;
        s.texture_quality_chosen = false;
        s.shadow_quality = 2;
        s.shadow_quality_chosen = false;
        s.anisotropic = 16;
        s.model_lod = 0;
        values[ModelLod] = 1;
        applied[ModelLod] = 1;
        s.distant_characters_smooth = true;
        BbGuestHooks::ApplyGameEffects();
        s.ui_upscale = true;
        s.ui_interp = true;
        BbClothExp::SetMode(BbClothExp::ClothExpMode::XpbdEnhanced);
        s.cloth_exp_mode = static_cast<int>(BbClothExp::ClothExpMode::XpbdEnhanced);
        s.cloth_exp_chosen = true;
    }
    BbSettings::Save();
    BbSysInfo::LogSettingsIfChanged();
    RefreshDisplayPage();
}

void ResetEffectsPageToDefaults() {
    auto& s = BbSettings::Get();
    for (int i = 0; i < TotalEffectsItems; ++i) {
        SetEffectsItemActive(i, EffectsItems[i].default_on, false);
    }
    s.native_postfx = true;
    s.native_bloom_intensity = 1.00f;
    s.native_bloom_threshold = 1.00f;
    s.native_mb_obj_boost = 1.00f;
    s.native_dof_strength = 1.00f;
    s.native_dof_distance = 1.00f;
    s.native_dof_mode = 0;
    s.native_ca_intensity = 1.00f;
    s.native_ca_falloff = 0.55f;
    s.native_ca_mode = 0;
    s.ssgi_intensity = 1.00f;
    s.volumetric_fog.store(0, std::memory_order_relaxed);
    s.volumetric_fog_intensity.store(1.00f, std::memory_order_relaxed);
    s.rt_preset.store(BbSettings::Values::RtPresetOff, std::memory_order_relaxed);
    s.rt_preset_explicit.store(true, std::memory_order_relaxed);
    s.rt_shadows.store(0, std::memory_order_relaxed);
    s.rt_reflections.store(0, std::memory_order_relaxed);
    s.rt_gi.store(0, std::memory_order_relaxed);
    s.rt_gi_intensity.store(1.00f, std::memory_order_relaxed);
    s.player_light_intensity = 1.00f;
    s.coop_light_intensity = 1.00f;
    s.hand_lantern_intensity = 1.00f;
    s.torch_light_intensity = 1.00f;
    s.native_mb_debug_vis = false;
    s.native_postfx_tuning_chosen = true;
    BbGuestHooks::ApplyGameEffects();
    BbSettings::Save();
    BbSysInfo::LogSettingsIfChanged();
    RefreshEffectsPage();
}

void ResetControlsPageToDefaults() {
    if (active_controls_is_keybinds) {
        if (keybinds_gamepad_layout) {
            BbSettings::ResetPadBindingsToDefault();
        } else {
            for (int k = 0; k < BbSettings::KeyActionCount; ++k) {
                BbSettings::SetKeyBinding(k, BbSettings::GetKeyActionDef(k).default_val);
            }
        }
        BbSettings::Save();
        RefreshControlsPage();
        return;
    }
    BbSettings::Get().control_type.store(BbSettings::ControlAuto, std::memory_order_relaxed);
    BbSettings::Get().menu_mouse_cursor.store(BbSettings::MenuCursorAuto,
                                              std::memory_order_relaxed);
    BbSettings::Get().camera_fov.store(BbSettings::Values::CameraFovDefault,
                                       std::memory_order_relaxed);
    BbSettings::Get().camera_distance.store(BbSettings::Values::CameraDistanceDefault,
                                            std::memory_order_relaxed);
    BbSettings::Get().camera_follow_mode.store(BbSettings::CameraFollowBalanced,
                                               std::memory_order_relaxed);
    BbSettings::Get().kb_turn_mode.store(BbSettings::KbTurnBalanced,
                                         std::memory_order_relaxed);
    BbSettings::Get().instant_sprint.store(false, std::memory_order_relaxed);
    BbSettings::Get().loading_tips_timer.store(false, std::memory_order_relaxed);
    BbSettings::Get().item_hotkey_use.store(false, std::memory_order_relaxed);
    BbFastLoad::SyncLoadingTipsTimer(false);
    SetMouseSpeedStep(5); // also saves bbport.ini
    if (active_game_settings) {
        active_game_settings[0x0] = 5;  // Camera Sensitivity
        active_game_settings[0x1] = 10; // Controller Vibration
        active_game_settings[0x9] = 1;  // Camera X-Axis (1 = Normal)
        active_game_settings[0xa] = 1;  // Camera Y-Axis (1 = Normal)
        active_game_settings[0xb] = 0;  // Auto Target Switch (0 = Off, matching CSOptionsData::InitDefaults)
        active_game_settings[0xc] = 1;  // Camera Auto-Adjust (1 = On)
        CommitActiveControlsNativeSettings();
    }
    RefreshControlsPage();
}

using OptionsPageResetDefaultsFn = void (PS4_SYSV_ABI*)(u8*);
OptionsPageResetDefaultsFn options_page_reset_defaults_original = nullptr;

void PS4_SYSV_ABI OptionsPageResetDefaultsHook(u8* page) {
    if (page == active_display_page &&
        ValidateActivePageRows(page, ActiveDisplaySlotCount(), &values[FirstDisplaySlot], display_slot_rows)) {
        ResetDisplayPageToDefaults();
        return;
    }
    if (page == active_effects_page &&
        ValidateActivePageRows(page, EffectsSlotCount, &values[FirstEffectsSlot], effects_slot_rows)) {
        ResetEffectsPageToDefaults();
        return;
    }
    if (page == active_controls_page &&
        ValidateActivePageRows(page, ControlsSlotCount, &values[FirstSlot], slot_rows)) {
        ResetControlsPageToDefaults();
        return;
    }
    options_page_reset_defaults_original(page);
}

void PS4_SYSV_ABI OptionsPageNavigateHook(u8* page, u8* input, float frame_time) {
    BbMenuPointer::NoteMenuActive();
    static const u8* last_option_page = nullptr;
    if (page != last_option_page) {
        last_option_page = page;
        BbMenuPointer::TakeWheelSteps();
    }
    if (page == active_controls_page) {
        if (!ValidateActivePageRows(page, ControlsSlotCount, &values[FirstSlot], slot_rows)) {
            active_controls_page = nullptr;
            in_controls_page.store(false, std::memory_order_relaxed);
            BbPrompts::SetControlsGuideActive(false);
            for (int i = 0; i < ControlsSlotCount; ++i) slot_rows[i] = nullptr;
        } else {
            in_controls_page.store(true, std::memory_order_relaxed);
            const int sel = GetSelectedControlsRow();
            const ControlsRowDesc cur_desc = ResolveControlsItem(controls_scroll + std::max(0, sel));
            BbPrompts::SetControlsGuideActive(sel >= 0 && sel < ControlsSlotCount &&
                                              cur_desc.kind == ControlsRowKind::KeyBind);
            if (capturing_action.load(std::memory_order_relaxed) >= 0 || InCaptureCooldown()) {
                return;
            }
            HandleScrollablePageNavigate(page, input, frame_time, ControlsSlotCount, ActiveMaxControlsScroll(),
                                         controls_scroll, controls_wrapped_from_top, &values[FirstSlot],
                                         slot_rows, ActiveControlsCount(), &RefreshControlsPage, &SyncAllControlsSliders);
            if (ValidateActivePageRows(page, ControlsSlotCount, &values[FirstSlot], slot_rows)) {
                const int new_sel = GetSelectedControlsRow();
                const ControlsRowDesc new_desc = ResolveControlsItem(controls_scroll + std::max(0, new_sel));
                BbPrompts::SetControlsGuideActive(new_sel >= 0 && new_sel < ControlsSlotCount &&
                                                  new_desc.kind == ControlsRowKind::KeyBind);
                Game<void (PS4_SYSV_ABI*)(void*)>(UpdatePageButtonGuide)(page);
            }
            return;
        }
    }
    in_controls_page.store(false, std::memory_order_relaxed);
    BbPrompts::SetControlsGuideActive(false);
    if (page == active_display_page) {
        const int slot_cnt = ActiveDisplaySlotCount();
        if (!ValidateActivePageRows(page, slot_cnt, &values[FirstDisplaySlot], display_slot_rows)) {
            active_display_page = nullptr;
            for (int i = 0; i < DisplaySlotCount; ++i) display_slot_rows[i] = nullptr;
        } else {
            HandleScrollablePageNavigate(page, input, frame_time, slot_cnt, ActiveDisplayMaxScroll(),
                                         display_scroll, display_wrapped_from_top, &values[FirstDisplaySlot],
                                         display_slot_rows, ActiveDisplayItemCount(), &RefreshDisplayPage,
                                         &SyncAllDisplaySliders);
            return;
        }
    }
    if (page == active_effects_page) {
        if (!ValidateActivePageRows(page, EffectsSlotCount, &values[FirstEffectsSlot], effects_slot_rows)) {
            active_effects_page = nullptr;
            for (int i = 0; i < EffectsSlotCount; ++i) effects_slot_rows[i] = nullptr;
        } else {
            HandleScrollablePageNavigate(page, input, frame_time, EffectsSlotCount, MaxEffectsScroll(),
                                         effects_scroll, effects_wrapped_from_top, &values[FirstEffectsSlot],
                                         effects_slot_rows, ActiveEffectsItemCount(), &RefreshEffectsPage,
                                         &SyncAllEffectsSliders);
            return;
        }
    }
    scrollbar_drag_page = nullptr;
    options_page_navigate_original(page, input, frame_time);
}

using RowInputFn = u64 (PS4_SYSV_ABI*)(u8*, u64, u64, u64, u64, u64, double);
RowInputFn row_input_original = nullptr;

int HorizontalMenuStep(u8 in) {
    if (in == 0) return 0;
    if (Game<bool (PS4_SYSV_ABI*)(const u8*)>(IsLeftPressed)(&in)) return -1;
    if (Game<bool (PS4_SYSV_ABI*)(const u8*)>(IsRightPressed)(&in)) return 1;
    const std::int32_t step = Game<std::int32_t (PS4_SYSV_ABI*)(const u8*)>(GetHorizontalStep)(&in);
    return step < 0 ? -1 : (step > 0 ? 1 : 0);
}

u64 PS4_SYSV_ABI RowInputHook(u8* row, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, double frame_time) {
    int* const val_ptr = *reinterpret_cast<int**>(row + RowValue);
    // The game asks the open page's rows: the resolution row is alive while it does.
    if (val_ptr == &values[OutputRes]) {
        RefreshOutputRow(row);
    }
    if (val_ptr >= &values[FirstDisplaySlot] &&
        val_ptr < &values[int(FirstDisplaySlot) + DisplaySlotCount]) {
        const int slot = int(val_ptr - &values[FirstDisplaySlot]);
        display_slot_rows[slot] = row;
        if (values[FirstDisplaySlot + slot] == DefaultResetSentinel) {
            ResetDisplayPageToDefaults();
            return 0;
        }
        const int item_idx = ResolveDisplayItem(slot);
        const u8 in = u8(a1);
        const bool is_focused = (slot == GetSelectedDisplayRow());
        if (item_idx == DispItemSharpness) {
            // Sharpness slider row: supports 1:1 LMB click/drag + arrows and Left/Right keys.
            int mouse_target = -1;
            SyncDisplaySlotSliderWidget(row, slot, is_focused, &mouse_target);
            const int cur_val = GetDisplayItemSliderValue(item_idx);
            if (mouse_target >= 0 && cur_val >= 0 && mouse_target != cur_val) {
                StepDisplaySlotSetting(row, slot, mouse_target - cur_val, false);
                return 0;
            }
            if (is_focused && in != 0) {
                const int step = HorizontalMenuStep(in);
                if (step != 0) {
                    StepDisplaySlotSetting(row, slot, step < 0 ? -1 : 1, false);
                }
            }
            return 0;
        }
        if (IsDisplayInlineOnOffToggle(item_idx)) {
            // Pure 2-choice Off/On toggle rows: use inline <| Off / On |> ComboBox arrows (Left/Right or Confirm).
            SyncDisplaySlotSliderWidget(row, slot, is_focused);
            if (is_focused && in != 0) {
                const int step = HorizontalMenuStep(in);
                const bool confirm =
                    (step == 0) && Game<bool (PS4_SYSV_ABI*)(const u8*)>(IsConfirmPressed)(&in);
                if (step != 0 || confirm) {
                    StepDisplaySlotSetting(row, slot, step != 0 ? step : 1, true);
                }
            }
            return 0;
        }
        // Multi-choice or non-On/Off Display/Graphics row: supports native pop-up dropdown (Confirm) and quick Left/Right step.
        SyncDisplaySlotSliderWidget(row, slot, is_focused);
        if (row[0x3c0] != 0) {
            const u64 res = row_input_original(row, a1, a2, a3, a4, a5, frame_time);
            if (row[0x3c0] == 0) {
                ApplyDisplaySlotChoiceIndex(row, slot, values[FirstDisplaySlot + slot]);
            } else {
                BbMenuPointer::HandleSelectPopupOutsideClick(row, row + RowList);
            }
            return res;
        }
        if (is_focused && in != 0) {
            const int step = HorizontalMenuStep(in);
            if (step != 0) {
                StepDisplaySlotSetting(row, slot, step, false);
                return 0;
            }
        }
        const int before_val = values[FirstDisplaySlot + slot];
        const u64 res = row_input_original(row, a1, a2, a3, a4, a5, frame_time);
        if (row[0x3c0] == 0 && values[FirstDisplaySlot + slot] != before_val) {
            ApplyDisplaySlotChoiceIndex(row, slot, values[FirstDisplaySlot + slot]);
        }
        return res;
    }
    if (val_ptr >= &values[FirstSlot] && val_ptr < &values[int(FirstSlot) + ControlsSlotCount]) {
        const int slot = int(val_ptr - &values[FirstSlot]);
        slot_rows[slot] = row;
        // If the page's "Defaults" button was pressed, it sets values[FirstSlot + slot] = DefaultResetSentinel.
        if (values[FirstSlot + slot] == DefaultResetSentinel) {
            ResetControlsPageToDefaults();
            return 0;
        }
        const ControlsRowDesc desc = ResolveControlsItem(controls_scroll + slot);
        const u8 in = u8(a1);
        const bool is_focused = (slot == GetSelectedControlsRow());
        if (IsControlsBindable(desc.kind)) {
            const int k = desc.bind_idx;
            const bool is_pad = (desc.kind == ControlsRowKind::PadBind);
            const int active_k = capturing_action.load(std::memory_order_relaxed);
            if (active_k == k && capturing_slot == slot && capturing_is_pad == is_pad) {
                if (is_pad) {
                    StepPadCapture(row, slot, k);
                } else {
                    StepKeyCapture(row, slot, k);
                }
                return 0;
            }
            if (active_k < 0 && !InCaptureCooldown() && is_focused) {
                bool right = (in != 0) && (HorizontalMenuStep(in) > 0);
                bool del_pressed = false;
                if (SDL_WasInit(SDL_INIT_VIDEO)) {
                    int num_keys = 0;
                    const bool* keys = SDL_GetKeyboardState(&num_keys);
                    if (keys) {
                        if (!right && num_keys > SDL_SCANCODE_RIGHT && keys[SDL_SCANCODE_RIGHT]) {
                            right = true;
                        }
                        if (num_keys > SDL_SCANCODE_DELETE && keys[SDL_SCANCODE_DELETE]) {
                            del_pressed = true;
                        }
                    }
                }
                if (del_pressed) {
                    if (is_pad) {
                        BbSettings::SetPadBinding(k, "");
                    } else {
                        BbSettings::SetKeyBinding(k, "");
                    }
                    BbSettings::Save();
                    RefreshControlsPage();
                    PlayMenuClickSound();
                    capture_cooldown_ms.store(NowSteadyMs() + 300, std::memory_order_relaxed);
                    return 0;
                }
                const bool confirm =
                    !right && (in != 0) && Game<bool (PS4_SYSV_ABI*)(const u8*)>(IsConfirmPressed)(&in);
                if (right || confirm) {
                    PlayMenuClickSound();
                    captured_tokens.clear();
                    captured_wheel.store(0, std::memory_order_relaxed);
                    last_capture_preview.clear();
                    capture_phase = CapturePhase::WaitInitialRelease;
                    const long long now_ms = NowSteadyMs();
                    last_capture_step_ms.store(now_ms, std::memory_order_relaxed);
                    capture_started_ms = now_ms;
                    capturing_slot = slot;
                    capturing_alt = right;
                    capturing_is_pad = is_pad;
                    capturing_action.store(k, std::memory_order_relaxed);
                    ShowCapturePrompt(row, slot, k, {}, is_pad);
                }
            }
            return 0;
        }
        if (IsControlsSlider(desc.kind)) {
            // Slider row (Mouse Speed, Camera Sensitivity, Controller Vibration):
            // supports 1:1 LMB click/drag + `<`/`>` arrows and Left/Right keys.
            int mouse_target = -1;
            SyncSlotSliderWidget(row, slot, is_focused, &mouse_target);
            const int cur_val = GetItemSliderValue(desc.kind);
            if (mouse_target >= 0 && cur_val >= 0 && mouse_target != cur_val) {
                StepSlotSetting(row, slot, mouse_target - cur_val, false);
                return 0;
            }
            if (is_focused && in != 0 && capturing_action.load(std::memory_order_relaxed) < 0 && !InCaptureCooldown()) {
                const int step = HorizontalMenuStep(in);
                if (step != 0) {
                    const int delta = (desc.kind == ControlsRowKind::CameraDistance)
                                          ? (step < 0 ? -5 : 5)
                                          : (step < 0 ? -1 : 1);
                    StepSlotSetting(row, slot, delta, false);
                }
            }
            return 0;
        }
        if (IsControlsSelectChoice(desc.kind) && !IsControlsInlineToggle(desc.kind)) {
            // Multi-choice or non-On/Off row (Control Type, Menu Mouse Cursor, Camera Follow,
            // Camera X/Y Normal/Inverted, Quick Item Hotkey mode): native pop-up dropdown on Confirm + quick Left/Right.
            SyncSlotSliderWidget(row, slot, is_focused);
            if (row[0x3c0] != 0) {
                const u64 res = row_input_original(row, a1, a2, a3, a4, a5, frame_time);
                if (row[0x3c0] == 0) {
                    ApplyControlsSlotChoiceIndex(row, slot, values[FirstSlot + slot]);
                } else {
                    BbMenuPointer::HandleSelectPopupOutsideClick(row, row + RowList);
                }
                return res;
            }
            if (is_focused && in != 0 && capturing_action.load(std::memory_order_relaxed) < 0 && !InCaptureCooldown()) {
                const int step = HorizontalMenuStep(in);
                if (step != 0) {
                    StepSlotSetting(row, slot, step, false);
                    return 0;
                }
            }
            const int before_val = values[FirstSlot + slot];
            const u64 res = row_input_original(row, a1, a2, a3, a4, a5, frame_time);
            if (row[0x3c0] == 0 && values[FirstSlot + slot] != before_val) {
                ApplyControlsSlotChoiceIndex(row, slot, values[FirstSlot + slot]);
            }
            return res;
        }
        // Camera & Target 2-choice toggle row (CameraX..LoadingTipsTimer): uses <| Normal / Inverted |> ComboBox arrows.
        SyncSlotSliderWidget(row, slot, is_focused);
        if (is_focused && in != 0 && capturing_action.load(std::memory_order_relaxed) < 0 && !InCaptureCooldown()) {
            const int step = HorizontalMenuStep(in);
            const bool confirm =
                (step == 0) && Game<bool (PS4_SYSV_ABI*)(const u8*)>(IsConfirmPressed)(&in);
            if (step != 0 || confirm) {
                StepSlotSetting(row, slot, step != 0 ? step : 1, true);
            }
        }
        return 0;
    }
    if (val_ptr >= &values[FirstEffectsSlot] &&
        val_ptr < &values[int(FirstEffectsSlot) + EffectsSlotCount]) {
        const int slot = int(val_ptr - &values[FirstEffectsSlot]);
        effects_slot_rows[slot] = row;
        if (values[FirstEffectsSlot + slot] == DefaultResetSentinel) {
            ResetEffectsPageToDefaults();
            return 0;
        }
        // Effects 2-choice toggle row: uses <| Off / On |> ComboBox arrows.
        const u8 in = u8(a1);
        const bool is_focused = (slot == GetSelectedEffectsRow());
        const int item_idx = ResolveEffectsItem(slot);
        if (item_idx == FxCa || item_idx == FxBloom || item_idx == FxSsgi ||
            IsEffectsLightSlider(item_idx)) {
            // Percentage slider (supports 1:1 LMB drag + `<`/`>` arrow clicks and Left/Right keys).
            int mouse_target = -1;
            SyncEffectsSlotSliderWidget(row, slot, is_focused, &mouse_target);
            const int cur_val = (item_idx == FxCa)            ? BbSettings::EffectiveCaPercent()
                                : (item_idx == FxBloom)       ? BbSettings::EffectiveBloomPercent()
                                : (item_idx == FxSsgi)        ? BbSettings::EffectiveUnifiedGiIntensityPercent()
                                                              : GetEffectsLightPercent(item_idx);
            const int step_pct = (item_idx == FxCa)           ? BbSettings::CaPercentStep
                                 : (item_idx == FxBloom)      ? BbSettings::BloomPercentStep
                                 : (item_idx == FxSsgi)       ? BbSettings::RtGiIntensityPercentStep
                                                              : BbSettings::PlayerLightPercentStep;
            if (mouse_target >= 0 && mouse_target != cur_val) {
                StepEffectsSlotSetting(row, slot, mouse_target - cur_val);
                return 0;
            }
            if (is_focused && in != 0) {
                const int step = HorizontalMenuStep(in);
                if (step != 0) {
                    const int delta = (step < 0 ? -step_pct : step_pct);
                    StepEffectsSlotSetting(row, slot, delta);
                }
            }
            return 0;
        }
        if (IsEffectsInlineOnOffToggle(item_idx)) {
            // Pure 2-choice Off/On toggle row: uses inline <| Off / On |> ComboBox arrows.
            SyncEffectsSlotSliderWidget(row, slot, is_focused);
            if (is_focused && in != 0) {
                const int step = HorizontalMenuStep(in);
                const bool confirm =
                    (step == 0) && Game<bool (PS4_SYSV_ABI*)(const u8*)>(IsConfirmPressed)(&in);
                if (step != 0 || confirm) {
                    StepEffectsSlotSetting(row, slot, step != 0 ? step : 1);
                }
            }
            return 0;
        }
        // Multi-choice or non-On/Off Effects row (Ray Tracing, Aberration Style, Motion Blur, AO,
        // Dynamic Shadows, Reflections, RT Shadows, Global Illumination, Volumetric Fog):
        // opens native pop-up dropdown on Confirm and also supports quick Left/Right stepping.
        SyncEffectsSlotSliderWidget(row, slot, is_focused);
        const bool hw_rt = BbSettings::Get().hw_rt_available.load(std::memory_order_acquire);
        const bool shadows_off =
            BbSettings::Get().shadow_quality.load(std::memory_order_relaxed) == 0;
        if (IsEffectsItemLockedByRtPreset(item_idx) ||
            IsEffectsRasterShadowAddonLocked(item_idx) ||
            (item_idx == FxRayTracing && !hw_rt) ||
            (item_idx == FxDynShadows && shadows_off) ||
            (item_idx == FxRtShadows && (!hw_rt || shadows_off))) {
            return 0;
        }
        if (row[0x3c0] != 0) {
            const u64 res = row_input_original(row, a1, a2, a3, a4, a5, frame_time);
            if (row[0x3c0] == 0) {
                ApplyEffectsSlotChoiceIndex(row, slot, values[FirstEffectsSlot + slot]);
            } else {
                BbMenuPointer::HandleSelectPopupOutsideClick(row, row + RowList);
            }
            return res;
        }
        if (is_focused && in != 0) {
            const int step = HorizontalMenuStep(in);
            if (step != 0) {
                StepEffectsSlotSetting(row, slot, step);
                return 0;
            }
        }
        const int before_val = values[FirstEffectsSlot + slot];
        const u64 res = row_input_original(row, a1, a2, a3, a4, a5, frame_time);
        if (row[0x3c0] == 0 && values[FirstEffectsSlot + slot] != before_val) {
            ApplyEffectsSlotChoiceIndex(row, slot, values[FirstEffectsSlot + slot]);
        }
        return res;
    }
    const u64 res = row_input_original(row, a1, a2, a3, a4, a5, frame_time);
    if (row && row[0x3c0] != 0) {
        BbMenuPointer::HandleSelectPopupOutsideClick(row, row + RowList);
    }
    return res;
}

using LookupFn = const char16_t* (PS4_SYSV_ABI*)(void*, u32, u32, u32);
using AddFn = void* (PS4_SYSV_ABI*)(void*, void*, void*, void*);
using AddTitleFn = void* (PS4_SYSV_ABI*)(void*, void*, void*, u64);
using BindCommandListFn = void* (PS4_SYSV_ABI*)(void*, void*, void*);
using TitleMenuStepTickFn = u64 (PS4_SYSV_ABI*)(void*, void*);
using NewGameStartMovieFnType = void (PS4_SYSV_ABI*)(void*);
using DeserializeOptionsFn = int (PS4_SYSV_ABI*)(BbMenuEngine::CSOptionsData*, void*);
using CommitPageToOptionsFn = void (PS4_SYSV_ABI*)(BbMenuEngine::CSOptionsData*, const void*);
LookupFn lookup_original = nullptr;
AddFn add_original = nullptr;
AddTitleFn add_title_item_original = nullptr;
BindCommandListFn bind_command_list_original = nullptr;
TitleMenuStepTickFn title_menu_step_tick_original = nullptr;
NewGameStartMovieFnType new_game_start_movie_original = nullptr;
DeserializeOptionsFn deserialize_options_original = nullptr;
CommitPageToOptionsFn commit_page_to_options_original = nullptr;
std::atomic<const void*> controls_item_text{nullptr};
std::atomic<const void*> screen_sound_text{nullptr};

int PS4_SYSV_ABI DeserializeOptionsHook(BbMenuEngine::CSOptionsData* self, void* stream) {
    const int res = deserialize_options_original(self, stream);
    ReconcileNativeOptionsOnLoad(self);
    return res;
}

void PS4_SYSV_ABI CommitPageToOptionsHook(BbMenuEngine::CSOptionsData* dst, const void* src) {
    BbMenuEngine::CSOptionsData prev{};
    const bool had_dst = (dst != nullptr);
    if (had_dst) {
        prev = *dst;
    }
    commit_page_to_options_original(dst, src);
    if (had_dst) {
        CaptureNativeOptionsFromGame(*dst, &prev);
    }
}

const char16_t* PS4_SYSV_ABI LookupHook(void* repository, u32 table, u32 category, u32 id) {
    if (id >= CoopDynamicBase && id < CoopDynamicBase + u32(CoopDynamicSlots)) {
        return coop_dynamic_texts[id - CoopDynamicBase].c_str();
    }
    if (bbcoop_active() && bbcoop_is_psn_sign_in_text(category, id)) {
        if (const char16_t* reason = SignInDialogText()) {
            return reason;
        }
    }
    if (OurText(id)) {
        // BB_GAME_MENU_TRACE=1: how often the game asks for our texts (per 2 s).
        static const bool count = [] {
            const char* env = std::getenv("BB_GAME_MENU_TRACE");
            return env && env[0] == '1';
        }();
        if (count) {
            static std::atomic<u64> lookups{0};
            static std::atomic<long long> printed{0};
            ++lookups;
            const long long now = std::chrono::duration_cast<std::chrono::seconds>(
                                      std::chrono::steady_clock::now().time_since_epoch())
                                      .count();
            if (now - printed.load() >= 2) {
                printed = now;
                std::printf("Game menu: %llu lookups of the port's texts in 2 s (last id %u)\n",
                            (unsigned long long)lookups.exchange(0), id - IdBase);
            }
        }
        return TextOf(id);
    }
    if (const int p = building_page.load(); p >= 0 && category == TextName) {
        if (id == pages[p].layout->title) return TextOf(pages[p].name);
        if (pages[p].layout->subtitle && id == pages[p].layout->subtitle) return TextOf(pages[p].help);
    }
    if (category == 0xca && id == 100003 && in_controls_page.load(std::memory_order_relaxed) &&
        active_controls_page != nullptr) {
        const int sel = GetSelectedControlsRow();
        if (sel >= 0 && sel < ControlsSlotCount) {
            const ControlsRowDesc desc = ResolveControlsItem(controls_scroll + sel);
            if (desc.kind == ControlsRowKind::KeyBind) {
                BbPrompts::SetControlsGuideActive(true);
                static const std::u16string edit_en = Utf16(
                    "Edit　<img src='KG_R_L' vspace='-8'>：Alt Edit　<img src='KG_R_U' vspace='-8'>：Clear");
                static const std::u16string edit_ru = Utf16(
                    "Изменить　<img src='KG_R_L' vspace='-8'>：2-я кл.　<img src='KG_R_U' vspace='-8'>：Убрать");
                return RussianTexts() ? edit_ru.c_str() : edit_en.c_str();
            }
            if (desc.kind == ControlsRowKind::PadBind) {
                static const std::u16string pad_edit_en = Utf16("Edit　D-Pad →：Alt Edit");
                static const std::u16string pad_edit_ru = Utf16("Изменить　→：2-я кнопка");
                return RussianTexts() ? pad_edit_ru.c_str() : pad_edit_en.c_str();
            }
        }
    }
    if (const char16_t* lamp_custom =
            BbLampBonfire::OverrideLampPromptText(id, nullptr, RussianTexts())) {
        return lamp_custom;
    }
    const char16_t* text = lookup_original(repository, table, category, id);
    // BB_MSG_TRACE=1 (diagnostics): the game's text lookups per 2 s by category, with an example
    // id and caller and its text (which menu is on screen, issue #255).
    static const bool msg_trace = [] {
        const char* env = std::getenv("BB_MSG_TRACE");
        return env && env[0] == '1';
    }();
    if (msg_trace) {
        struct Seen {
            u64 count = 0;
            u32 id = 0;
            u64 caller = 0;
            std::string text;
        };
        static std::mutex mutex;
        static std::map<std::pair<u32, u32>, Seen> seen;
        static long long printed = 0;
        std::scoped_lock lock{mutex};
        auto& s = seen[{table, category}];
        if (s.count++ == 0) {
            s.id = id;
            s.caller = reinterpret_cast<u64>(__builtin_return_address(0)) - image_base;
            for (const char16_t* c = text; c && *c && s.text.size() < 40; ++c) {
                s.text += *c < 0x80 ? char(*c) : '?';
            }
        }
        const long long now = std::chrono::duration_cast<std::chrono::seconds>(
                                  std::chrono::steady_clock::now().time_since_epoch())
                                  .count();
        if (now - printed >= 2) {
            printed = now;
            std::string line;
            for (const auto& [key, v] : seen) {
                line += fmt::format(" [{}/{:#x}: {} e.g. {} from {:#x} \"{}\"]", key.first, key.second,
                                    v.count, v.id, v.caller, v.text);
            }
            std::printf("Msg trace (2 s):%s\n", line.c_str());
            seen.clear();
        }
    }
    static const bool trace = [] {
        const char* env = std::getenv("BB_GAME_MENU_TRACE");
        return env && env[0] == '1';
    }();
    if (trace && id >= 110000 && id < 120000) {
        std::printf("Game menu: text %#x/%u%s from %#llx\n", category, id, building_page >= 0 ? " (our page)" : "",
                    (unsigned long long)(reinterpret_cast<u64>(__builtin_return_address(0)) - image_base));
    }
    if (category == TextName &&
        (id == ControlsItem || id == ScreenSoundItem || id == TitleNewGameItem) && text) {
        bool cyrillic = false;
        for (const char16_t* c = text; *c; ++c) {
            cyrillic = cyrillic || (*c >= 0x400 && *c < 0x500);
        }
        game_language = cyrillic ? GameLanguage::Russian : GameLanguage::English;
        if (id == ControlsItem) {
            controls_item_text = text;
        }
        if (id == ScreenSoundItem) {
            const char16_t* audio_txt = (audio_page_name >= IdBase) ? TextOf(audio_page_name) : text;
            screen_sound_text = audio_txt;
            return audio_txt;
        }
    }
    // Rename native "Environment" ("Экран/звук") page title & help strings to "Audio" ("Звук").
    if (category == TextName && id == EnvironmentPageTitle && audio_page_name >= IdBase) {
        return TextOf(audio_page_name);
    }
    if (category == TextHelp && (id == ScreenSoundItem || id == EnvironmentPageHelp) &&
        audio_page_help >= IdBase) {
        return TextOf(audio_page_help);
    }
    // Relabel native "Log In" (0x61f9a) on the Offline Title Menu to "Switch to Online" when a
    // co-op backend is active so it mirrors our "Switch to Offline" toggle cleanly.
    if (id == TitleLogInItem && IsCoopOnlineBackend()) {
        if (category == TextName && switch_online_name >= IdBase) {
            const auto& entry = texts[switch_online_name - IdBase];
            return (game_language == GameLanguage::Russian ? entry.russian : entry.english).c_str();
        }
        if (category == TextHelp && switch_online_help >= IdBase) {
            const auto& entry = texts[switch_online_help - IdBase];
            return (game_language == GameLanguage::Russian ? entry.russian : entry.english).c_str();
        }
    }
    if (const char16_t* lamp_prompt =
            BbLampBonfire::OverrideLampPromptText(id, text, RussianTexts())) {
        return lamp_prompt;
    }
    return text;
}

void AddItem(void* menu, u32 name, u32 help, void* factory) {
    using ToFunction = void* (PS4_SYSV_ABI*)(void*, void*);
    alignas(16) u8 pair[2 * TextSize] = {};
    MakeTexts(pair, name, help);
    alignas(16) u8 source[FunctionSize] = {};
    *reinterpret_cast<u64*>(source) = image_base + FactoryVtable;
    *reinterpret_cast<void**>(source + 8) = factory;
    *reinterpret_cast<void**>(source + 0x20) = source;
    alignas(16) u8 function[FunctionSize] = {};
    *reinterpret_cast<void**>(function + 0x20) = Game<ToFunction>(FactoryToFunction)(source, function);
    alignas(16) u8 out[16] = {};
    add_original(menu, pair, function, out);
    DestroyFunction(function);
    DestroyTexts(pair);
}

void AddTitleItem(void* menu, u32 name, u32 help, void* factory) {
    using ToFunction = void* (PS4_SYSV_ABI*)(void*, void*);
    alignas(16) u8 pair[2 * TextSize] = {};
    MakeTexts(pair, name, help);
    alignas(16) u8 source[FunctionSize] = {};
    *reinterpret_cast<u64*>(source) = image_base + FactoryVtable;
    *reinterpret_cast<void**>(source + 8) = factory;
    *reinterpret_cast<void**>(source + 0x20) = source;
    alignas(16) u8 function[FunctionSize] = {};
    *reinterpret_cast<void**>(function + 0x20) = Game<ToFunction>(FactoryToFunction)(source, function);
    // AddTitleMenuItem (0x1b4c9a0) with result_code=0 sets bit0=1 so CommandList::BuildStep
    // branches on MenuStep::Tick result: 2ULL exits TitleMenuState -> State 6 (TitleLoadState),
    // 3ULL slides the Title Menu back in without rebuilding (matching Continue/LoadGame/System).
    add_title_item_original(menu, pair, function, 0ULL);
    DestroyFunction(function);
    DestroyTexts(pair);
}

void* PS4_SYSV_ABI AddHook(void* menu, void* pair, void* function, void* out) {
    const u64 ret_va = reinterpret_cast<u64>(__builtin_return_address(0)) - image_base;
    if (ret_va == TitleInfoAddRet) {
        // Omit obsolete PS4 PSN server-news "Information" item (0x61f99) on the Title Menu.
        return menu;
    }
    void* result = add_original(menu, pair, function, out);
    const void* item_text = *reinterpret_cast<const void* const*>(pair);
    const void* controls_item = controls_item_text.load();
    const void* screen_sound = screen_sound_text.load();
    // Place Key Bindings (pages[2]) directly under Controls (110000).
    if (controls_item && item_text == controls_item && pages.size() > 2) {
        AddItem(menu, pages[2].name, pages[2].help, factories[2]);
    }
    // Place Display (pages[0]), Graphics (pages[3]), and Effects (pages[1]) directly under Environment (110001).
    if (screen_sound && item_text == screen_sound) {
        if (pages.size() > 0) AddItem(menu, pages[0].name, pages[0].help, factories[0]);
        if (pages.size() > 3) AddItem(menu, pages[3].name, pages[3].help, factories[3]);
        if (pages.size() > 1) AddItem(menu, pages[1].name, pages[1].help, factories[1]);
        if (bbcoop_active()) {
            bbcoop_lobby lobby;
            if (!BbGameMenu::IsOfflineMode() && bbcoop_lobby_view(&lobby)) {
                AddItem(menu, team_page_name, team_page_help,
                        reinterpret_cast<void*>(&CoopTeamPageFactoryImpl<false>));
            }
            AddItem(menu, map_page_name, map_page_help,
                    reinterpret_cast<void*>(&CoopMapPageFactory));
        }
    }
    return result;
}

struct SwitchOfflineStep {
    const void* const* vtable;
    std::atomic<std::int32_t> refs{1};
    explicit SwitchOfflineStep(const void* const* vt) : vtable(vt) {}
};

void PS4_SYSV_ABI SwitchOfflineStepDestroy(void* self) {
    delete static_cast<SwitchOfflineStep*>(self);
}
void PS4_SYSV_ABI SwitchOfflineStepDtor(void*) {}
u64 PS4_SYSV_ABI SwitchOfflineStepTick(void* /*self*/, void* /*ctx*/) {
    // Mirror PlayOffline's exact state writes in 0x1c3feb0: set TitleOnlineContext offline flags
    // (+0x1b4=1, +0x1b5=1, +0x1b6=1) and FrpgNetMan->online_enabled (+0x0a) = 0, then refresh the
    // top-right ONLINE/OFFLINE header and return MenuStepSucceeded with TitleResultGlobal == 0 so
    // TitleMenu's native loop wrapper (0x1b4a090) cleanly rebuilds TitleMenuBuilder in Offline mode.
    if (image_base != 0) {
        if (bbcoop_active()) {
            bbcoop_lobby probe{};
            if (bbcoop_lobby_view(&probe) && probe.in_team) {
                bbcoop_lobby_request(BBCOOP_TEAM_LEAVE, "");
            }
        }
        auto* online_ctx = reinterpret_cast<volatile u8*>(image_base + TitleOnlineContextGlobal);
        online_ctx[0x1b4] = 1;
        online_ctx[0x1b5] = 1;
        online_ctx[0x1b6] = 1;
        auto* net_man = *reinterpret_cast<u8* const*>(image_base + FrpgNetManGlobal);
        if (reinterpret_cast<std::uintptr_t>(net_man) >= 0x10000) {
            net_man[0x0a] = 0;
        }
        *reinterpret_cast<volatile u32*>(image_base + TitleResultGlobal) = 0;
        if (g_continue_functor.title_ctx) {
            using RefreshHeaderFn = void (PS4_SYSV_ABI*)(void*);
            Game<RefreshHeaderFn>(RefreshTitleHeaderFn)(g_continue_functor.title_ctx);
        }
        std::printf("Game menu: switched Title Screen to Offline mode\n");
        std::fflush(stdout);
    }
    return MenuStepSucceeded;
}

const void* const SwitchOfflineStepVtable[] = {
    reinterpret_cast<const void*>(&SwitchOfflineStepDestroy),
    reinterpret_cast<const void*>(&SwitchOfflineStepDtor),
    reinterpret_cast<const void*>(&SwitchOfflineStepDtor),
    reinterpret_cast<const void*>(&SwitchOfflineStepTick),
};

void* PS4_SYSV_ABI SwitchOfflineFactory(void* out, void* /*arg*/) {
    *static_cast<void**>(out) = new SwitchOfflineStep(SwitchOfflineStepVtable);
    return out;
}

std::atomic<bool> g_exit_to_desktop_confirmed{false};
std::atomic<bool> g_exit_to_desktop_saw_save_busy{false};
std::atomic<long long> g_exit_to_desktop_arm_ms{0};
std::atomic<long long> g_exit_to_desktop_idle_since_ms{0};

void PerformCleanExitToDesktop(const char* reason) {
    static std::atomic<bool> exiting{false};
    if (exiting.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    BbGameMenu::FlushPendingSaves();
    bb_mark_clean_shutdown();
    BbHitchLog::FlushAndSummarize();
    std::printf("Game menu: %s\n", reason ? reason : "Exit Game selected by user");
    std::fflush(stdout);
    std::fflush(stderr);
    std::_Exit(0);
}

bool IsInGameplayWorld() noexcept {
    if (image_base == 0) {
        return false;
    }
    const auto* gdm = *reinterpret_cast<const u8* const*>(image_base + GameDataManGlobal);
    if (reinterpret_cast<std::uintptr_t>(gdm) < 0x10000ULL) {
        return false;
    }
    const u64 player_data = *reinterpret_cast<const u64*>(gdm + 0x08);
    if (player_data < 0x10000ULL) {
        return false;
    }
    const auto* slm =
        *reinterpret_cast<const u8* const*>(image_base + BbMenuEngine::Vma::FrpgSaveLoadManPtr);
    if (reinterpret_cast<std::uintptr_t>(slm) < 0x10000ULL) {
        return false;
    }
    const auto active_slot =
        *reinterpret_cast<const std::int32_t*>(slm + BbMenuEngine::FrpgSaveLoadManLayout::kActiveSaveSlot);
    return active_slot >= 0;
}

struct ExitToDesktopStep {
    const void* const* vtable;
    std::atomic<std::int32_t> refs{1};
    void* inner = nullptr;
    ExitToDesktopStep(const void* const* vt, void* inner_step) : vtable(vt), inner(inner_step) {}
};

void PS4_SYSV_ABI ExitToDesktopStepDestroy(void* self) {
    auto* step = static_cast<ExitToDesktopStep*>(self);
    if (step->inner) {
        ReleaseMenuStep(step->inner);
        step->inner = nullptr;
    }
    delete step;
}
void PS4_SYSV_ABI ExitToDesktopStepDtor(void*) {}

u64 PS4_SYSV_ABI ExitToDesktopStepTick(void* self, void* ctx) {
    auto* step = static_cast<ExitToDesktopStep*>(self);
    if (!step->inner) {
        return MenuStepCancelled;
    }
    auto* vt = *reinterpret_cast<void* const* const*>(step->inner);
    using TickFn = u64 (PS4_SYSV_ABI*)(void*, void*);
    const u64 res = reinterpret_cast<TickFn>(vt[3])(step->inner, ctx);
    const u32 code = static_cast<u32>(res & 0xFFFFFFFFULL);
    if (code >= MenuStepSucceeded) {
        bool confirmed_yes = false;
        if (image_base != 0) {
            const auto* menu_man = *reinterpret_cast<const u8* const*>(image_base + MenuManGlobal);
            if (reinterpret_cast<std::uintptr_t>(menu_man) >= 0x10000ULL) {
                confirmed_yes = (*reinterpret_cast<const u32*>(menu_man + 0x25c) != 0u);
            }
        }
        if (confirmed_yes) {
            g_exit_to_desktop_saw_save_busy.store(false, std::memory_order_release);
            g_exit_to_desktop_idle_since_ms.store(0, std::memory_order_release);
            g_exit_to_desktop_arm_ms.store(NowSteadyMs(), std::memory_order_release);
            g_exit_to_desktop_confirmed.store(true, std::memory_order_release);
            std::printf("Game menu: Exit to Desktop confirmed - waiting for native autosave\n");
            std::fflush(stdout);
        }
        ReleaseMenuStep(step->inner);
        step->inner = nullptr;
    }
    return res;
}

const void* const ExitToDesktopStepVtable[] = {
    reinterpret_cast<const void*>(&ExitToDesktopStepDestroy),
    reinterpret_cast<const void*>(&ExitToDesktopStepDtor),
    reinterpret_cast<const void*>(&ExitToDesktopStepDtor),
    reinterpret_cast<const void*>(&ExitToDesktopStepTick),
};

void* PS4_SYSV_ABI ExitToDesktopFactory(void* out, void* arg) {
    using NativeFactoryFn = void* (PS4_SYSV_ABI*)(void*, void*);
    void* inner = nullptr;
    Game<NativeFactoryFn>(ExitGameStepFactory)(&inner, arg);
    if (!inner) {
        *static_cast<void**>(out) = nullptr;
        return out;
    }
    *static_cast<void**>(out) = new ExitToDesktopStep(ExitToDesktopStepVtable, inner);
    return out;
}

void* PS4_SYSV_ABI ExitGameFactory(void* out, void* /*arg*/) {
    *static_cast<u64*>(out) = 0;
    PerformCleanExitToDesktop("Exit Game selected by user");
    return out;
}

void* PS4_SYSV_ABI AddTitleItemHook(void* menu, void* pair, void* function, u64 arg) {
    const u64 ret_va = reinterpret_cast<u64>(__builtin_return_address(0)) - image_base;
    // In Pure Offline (BB_ONLINE=0) or Offline Chalice (local_chalice), omit native "Log In"
    // so offline modes never offer an Online/Offline switch on the Title Menu.
    if (ret_va == TitleLogInAddRet && !IsCoopOnlineBackend()) {
        return menu;
    }
    // Capture TitleMenu's persistent title_ctx (r14) from Continue/Load/NewGame functors (both
    // saves and 0-saves branches) so Title-Screen Multiplayer can directly invoke native Continue
    // (0x1b481d0) and native ChrMakeTop (0x1b399d0).
    if ((ret_va == TitleContinueAddRet || ret_va == TitleLoadGameAddRet ||
         ret_va == TitleNewGameAddRet || ret_va == TitleNewGameNoSavesAddRet) &&
        function) {
        void* callable = *reinterpret_cast<void**>(static_cast<u8*>(function) + 0x20);
        if (callable) {
            g_continue_functor.vtable = reinterpret_cast<void*>(image_base + ContinueFunctorVtable);
            g_continue_functor.title_ctx =
                *reinterpret_cast<void**>(static_cast<u8*>(callable) + 0x08);
        }
    }
    // Inject "Multiplayer" right between "New Game" and "System" on the Root Title Menu
    // whenever Yharnam Together seamless co-op is active AND the player chose "Play Online".
    // Use AddTitleItem (AddTitleMenuItem 0x1b4c9a0, bit0=1, result_code=0 — matching native
    // Continue/Load Game/System) so direct Begin/Join/Solo launch (2ULL) exits TitleMenuState
    // straight into State 6 (TitleLoadState), while normal Close (3ULL) slides the Title Menu
    // buttons back in cleanly without rebuilding the menu.
    if (ret_va == TitleSystemAddRet && bbcoop_active() && !BbGameMenu::IsOfflineMode() &&
        team_page_name != 0) {
        bbcoop_lobby probe{};
        if (bbcoop_lobby_view(&probe)) {
            AddTitleItem(menu, team_page_name, team_page_help,
                         reinterpret_cast<void*>(&CoopTeamPageFactoryImpl<true>));
        }
    }
    void* ret = add_title_item_original(menu, pair, function, arg);
    // In-game System menu (0x1bb3ad0): append "Exit to Desktop" directly below native "Exit Game"
    // (110004). Only when in gameplay so Title Screen -> System's post-call pop removes 110004 cleanly.
    if (ret_va == SystemExitGameAddRet && exit_desktop_name != 0 && IsInGameplayWorld()) {
        AddTitleItem(menu, exit_desktop_name, exit_desktop_help,
                     reinterpret_cast<void*>(&ExitToDesktopFactory));
    }
    return ret;
}

void* PS4_SYSV_ABI BindCommandListHook(void* out, void* menu, void* cmd_list_mc) {
    const u64 ret_va = reinterpret_cast<u64>(__builtin_return_address(0)) - image_base;
    if (ret_va == TitleMenuBindRet || ret_va == TitleOnlineChoiceBindRet) {
        if (g_exit_to_desktop_confirmed.load(std::memory_order_acquire)) {
            PerformCleanExitToDesktop("Exit to Desktop (autosave complete, title reached)");
        }
        BbFastLoad::NotifyTitleMenuReached();
    }
    if (ret_va == TitleMenuBindRet) {
        if (g_direct_char_create_child) {
            g_title_char_create_active.store(false, std::memory_order_release);
            ReleaseMenuStep(g_direct_char_create_child);
            g_direct_char_create_child = nullptr;
        }
        if (g_direct_continue_child) {
            ReleaseMenuStep(g_direct_continue_child);
            g_direct_continue_child = nullptr;
        }
        g_title_menu_step.store(nullptr, std::memory_order_release);
        // When a co-op backend is enabled and we are currently Online, add "Switch to Offline"
        // right above "Exit Game" (Offline state uses native "Log In" relabeled "Switch to Online").
        if (IsCoopOnlineBackend() && !BbGameMenu::IsOfflineMode() && switch_offline_name != 0) {
            AddTitleItem(menu, switch_offline_name, switch_offline_help,
                         reinterpret_cast<void*>(&SwitchOfflineFactory));
        }
        if (exit_game_name != 0) {
            AddItem(menu, exit_game_name, exit_game_help, reinterpret_cast<void*>(&ExitGameFactory));
        }
    }
    void* ret = bind_command_list_original(out, menu, cmd_list_mc);
    if (ret_va == TitleMenuBindRet && out) {
        g_title_menu_step.store(*static_cast<void**>(out), std::memory_order_release);
    }
    return ret;
}

void PS4_SYSV_ABI NewGameStartMovieHook(void* self) {
    if (g_title_char_create_active.load(std::memory_order_acquire)) {
        // Skip opening Blood Minister movie ("Oh, yes... Paleblood...") when launching standalone
        // ChrMakeTop from Multiplayer; WaitMovie (0x1b3c770) immediately advances into ChrMakeTop.
        return;
    }
    new_game_start_movie_original(self);
}

u64 PS4_SYSV_ABI TitleMenuStepTickHook(void* step, void* step_ctx) {
    if (step && step == g_title_menu_step.load(std::memory_order_acquire)) {
        g_title_menu_step_alive_ms.store(NowSteadyMs(), std::memory_order_release);
        void* widget = *reinterpret_cast<void**>(static_cast<u8*>(step) + 0xd0);
        // Drive standalone ChrMakeTop launched from F2 Multiplayer directly on the Title Screen.
        if (g_direct_char_create_child) {
            auto* vt = *reinterpret_cast<void* const* const*>(g_direct_char_create_child);
            using TickFn = u64 (PS4_SYSV_ABI*)(void*, void*);
            const u64 res = reinterpret_cast<TickFn>(vt[3])(g_direct_char_create_child, step_ctx);
            const u32 code = static_cast<u32>(res & 0xFFFFFFFFULL);
            if (code >= MenuStepSucceeded) {
                ReleaseMenuStep(g_direct_char_create_child);
                g_direct_char_create_child = nullptr;
                if (widget) {
                    Game<void (PS4_SYSV_ABI*)(void*, int)>(ShowCommandListFn)(widget, 1);
                }
                FinishCoopCharCreate(code);
            }
            return MenuStepRunning;
        }
        // Drive an active F2 / background direct-launch Continue step with Bloodborne's real step_ctx!
        if (g_direct_continue_child) {
            auto* vt = *reinterpret_cast<void* const* const*>(g_direct_continue_child);
            using TickFn = u64 (PS4_SYSV_ABI*)(void*, void*);
            const u64 res = reinterpret_cast<TickFn>(vt[3])(g_direct_continue_child, step_ctx);
            const u32 code = static_cast<u32>(res & 0xFFFFFFFFULL);
            if (code >= MenuStepSucceeded) {
                ReleaseMenuStep(g_direct_continue_child);
                g_direct_continue_child = nullptr;
                if (code == MenuStepSucceeded && widget) {
                    // Verified at eboot.bin 0x1c1d8ef..0x1c1d912: setting widget+0x1c0 = 2 makes
                    // TitleMenuStep::Tick run its native 0x1c1d940 teardown and return 2 ->
                    // TitleState2_A (0x195cb70) -> State 6 (TitleLoadState).
                    *reinterpret_cast<u64*>(static_cast<u8*>(widget) + 0x1c0) = MenuStepSucceeded;
                    g_title_menu_step.store(nullptr, std::memory_order_release);
                    std::printf("Game menu: direct F2/background Continue completed (code=2) -> entering TitleLoadState\n");
                    std::fflush(stdout);
                    return title_menu_step_tick_original(step, step_ctx);
                }
                std::printf("Game menu: direct F2/background Continue aborted (code=%u)\n", code);
                std::fflush(stdout);
            }
            return MenuStepRunning;
        }
        // Start pending F2 standalone ChrMakeTop or F2/background direct launch once Grimoire closes.
        if (widget && !g_native_mp_title_active.load(std::memory_order_acquire) &&
            bbcoop_team_screen() == 0 && !BbGrimoireLobby::IsAnimatingOut()) {
            if (g_pending_title_create_char.exchange(false, std::memory_order_acq_rel)) {
                if (g_continue_functor.title_ctx) {
                    Game<void (PS4_SYSV_ABI*)(void*, int)>(ShowCommandListFn)(widget, 0);
                    g_title_char_create_active.store(true, std::memory_order_release);
                    using NewGameBuildFn = void*(PS4_SYSV_ABI*)(void*, void*, void*);
                    void* child = nullptr;
                    Game<NewGameBuildFn>(NewGameStepBuildFn)(&child, g_continue_functor.title_ctx,
                                                             static_cast<u8*>(widget) + 0x48);
                    if (child) {
                        g_direct_char_create_child = child;
                        std::printf("Game menu: F2 Title Multiplayer -> native ChrMakeTop (skip intro movie)\n");
                        std::fflush(stdout);
                        return MenuStepRunning;
                    }
                    g_title_char_create_active.store(false, std::memory_order_release);
                    Game<void (PS4_SYSV_ABI*)(void*, int)>(ShowCommandListFn)(widget, 1);
                }
                bbcoop_team_menu(2);
                return MenuStepRunning;
            }
            const int launch_slot = g_pending_title_launch_slot.exchange(-1, std::memory_order_acq_rel);
            if (launch_slot >= 0 && launch_slot < 10 && g_continue_functor.vtable &&
                g_continue_functor.title_ctx && BbGameMenu::SetSelectedSaveSlot(launch_slot)) {
                using ContinueBuildFn = void*(PS4_SYSV_ABI*)(void*, void*, void*);
                void* child = nullptr;
                Game<ContinueBuildFn>(ContinueStepBuildFn)(&child, &g_continue_functor, widget);
                if (child) {
                    g_direct_continue_child = child;
                    std::printf("Game menu: direct F2/background Title launch -> native Continue slot %d\n",
                                launch_slot);
                    std::fflush(stdout);
                    return MenuStepRunning;
                }
            }
        }
        const u64 r = title_menu_step_tick_original(step, step_ctx);
        if ((r & 0xFFFFFFFFULL) >= MenuStepSucceeded) {
            g_title_menu_step.store(nullptr, std::memory_order_release);
        }
        return r;
    }
    return title_menu_step_tick_original(step, step_ctx);
}

/// `jmp hook` at the function (via a near thunk); its moved prologue + `jmp` back is the original.
bool Detour(unsigned char* image, u64 va, const u8* prologue, std::size_t length, void* hook,
            void** original, u8*& cursor) {
    u8* site = image + va;
    if (std::memcmp(site, prologue, length) != 0) {
        std::printf("Game menu: unexpected code at %#llx, not hooked\n", (unsigned long long)va);
        return false;
    }
    u8* trampoline = cursor;
    std::memcpy(trampoline, prologue, length);
    trampoline[length] = 0xe9;
    const std::int64_t back = std::int64_t(site + length) - std::int64_t(trampoline + length + 5);
    const std::int32_t back32 = std::int32_t(back);
    std::memcpy(trampoline + length + 1, &back32, 4);
    u8* thunk = trampoline + 32;
    thunk[0] = 0x48;
    thunk[1] = 0xb8; // movabs rax, hook
    std::memcpy(thunk + 2, &hook, 8);
    thunk[10] = 0xff;
    thunk[11] = 0xe0; // jmp rax
    const std::int64_t to = std::int64_t(thunk) - std::int64_t(site + 5);
    if (back != back32 || to != std::int32_t(to)) {
        std::printf("Game menu: stubs out of jump range, not hooked\n");
        return false;
    }
    const std::int32_t to32 = std::int32_t(to);
    const u64 page = u64(sysconf(_SC_PAGESIZE));
    const u64 patch_start = reinterpret_cast<u64>(site) & ~(page - 1);
    mprotect(reinterpret_cast<void*>(patch_start),
             reinterpret_cast<u64>(site) + length - patch_start,
             PROT_READ | PROT_WRITE | PROT_EXEC);
    site[0] = 0xe9;
    std::memcpy(site + 1, &to32, 4);
    for (std::size_t i = 5; i < length; ++i) {
        site[i] = 0xcc;
    }
    *original = trampoline;
    cursor += 64;
    return true;
}

/// A mapping within +-2 GiB of the image, for rel32 jumps both ways.
u8* MapNear(unsigned char* image, u64 image_size, std::size_t size) {
    const u64 base = reinterpret_cast<u64>(image);
    const u64 above_base = (base + image_size + 0xFFFFull) & ~0xFFFFull;
    for (u64 k = 1; k <= 64; ++k) {
        for (const u64 hint : {base - k * (24ull << 20), above_base + k * (24ull << 20)}) {
            void* p = mmap(reinterpret_cast<void*>(hint & ~0xFFFFull), size, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (p != MAP_FAILED) {
                return static_cast<u8*>(p);
            }
        }
    }
    return nullptr;
}

} // namespace

void PatchImage(unsigned char* image, std::uint64_t size) {
    if (const char* env = std::getenv("BB_GAME_MENU"); env && env[0] == '0') {
        return;
    }
    image_base = reinterpret_cast<u64>(image);
    const std::size_t page = std::size_t(sysconf(_SC_PAGESIZE));
    u8* stubs = MapNear(image, size, page);
    if (!stubs) {
        std::printf("Game menu: no memory near the image, the port's pages are off\n");
        return;
    }
    DefineTexts();
    for (const Page& p : pages) {
        for (const Row& r : p.rows) {
            byte_field[r.field] = r.kind == Kind::Toggle || r.kind == Kind::Slider;
        }
    }
    static const BbSettings::Values defaults;
    Fill(defaults, default_values);
    for (int e = 0; e < BbSettings::EffectCount; ++e) {
        default_values[FirstEffect + e] = BbSettings::Effects[e].default_on;
    }
    for (int slot = 0; slot < ControlsSlotCount; ++slot) {
        default_values[FirstSlot + slot] = DefaultResetSentinel; // triggers default reset when "Defaults" is clicked
    }
    for (int slot = 0; slot < DisplaySlotCount; ++slot) {
        default_values[FirstDisplaySlot + slot] = DefaultResetSentinel; // triggers default reset on Display page
    }
    for (int slot = 0; slot < EffectsSlotCount; ++slot) {
        default_values[FirstEffectsSlot + slot] = DefaultResetSentinel; // triggers default reset on Effects page
    }
    for (int f = 0; f < FieldCount; ++f) {
        default_bytes[f] = u8(default_values[f]);
    }
    u8* cursor = stubs;
    // The lookup first: the menu hook only acts once it has seen the Screen/Sound text.
    const bool ok =
        Detour(image, MsgLookup, MsgLookupPrologue, sizeof(MsgLookupPrologue),
               reinterpret_cast<void*>(&LookupHook), reinterpret_cast<void**>(&lookup_original), cursor) &&
        Detour(image, AddPageItem, AddPageItemPrologue, sizeof(AddPageItemPrologue),
               reinterpret_cast<void*>(&AddHook), reinterpret_cast<void**>(&add_original), cursor) &&
        Detour(image, AddTitleMenuItem, AddPageItemPrologue, sizeof(AddPageItemPrologue),
               reinterpret_cast<void*>(&AddTitleItemHook),
               reinterpret_cast<void**>(&add_title_item_original), cursor) &&
        Detour(image, ControlsContent, AddPageItemPrologue, sizeof(AddPageItemPrologue),
               reinterpret_cast<void*>(&ControlsContentHook),
               reinterpret_cast<void**>(&controls_content_original), cursor) &&
        Detour(image, EnvironmentContent, AddPageItemPrologue, sizeof(AddPageItemPrologue),
               reinterpret_cast<void*>(&EnvironmentContentHook),
               reinterpret_cast<void**>(&environment_content_original), cursor) &&
        Detour(image, OptionsPageNavigate, AddPageItemPrologue, sizeof(AddPageItemPrologue),
               reinterpret_cast<void*>(&OptionsPageNavigateHook),
               reinterpret_cast<void**>(&options_page_navigate_original), cursor) &&
        Detour(image, OptionsPageResetDefaults, AddPageItemPrologue, sizeof(AddPageItemPrologue),
               reinterpret_cast<void*>(&OptionsPageResetDefaultsHook),
               reinterpret_cast<void**>(&options_page_reset_defaults_original), cursor) &&
        Detour(image, RowInput, RowInputPrologue, sizeof(RowInputPrologue),
               reinterpret_cast<void*>(&RowInputHook), reinterpret_cast<void**>(&row_input_original), cursor) &&
        Detour(image, BindCommandList, AddPageItemPrologue, sizeof(AddPageItemPrologue),
               reinterpret_cast<void*>(&BindCommandListHook),
               reinterpret_cast<void**>(&bind_command_list_original), cursor) &&
        Detour(image, TitleMenuStepTick, AddPageItemPrologue, sizeof(AddPageItemPrologue),
               reinterpret_cast<void*>(&TitleMenuStepTickHook),
               reinterpret_cast<void**>(&title_menu_step_tick_original), cursor) &&
        Detour(image, NewGameStartMovieFn, NewGameStartMoviePrologue,
               sizeof(NewGameStartMoviePrologue), reinterpret_cast<void*>(&NewGameStartMovieHook),
               reinterpret_cast<void**>(&new_game_start_movie_original), cursor) &&
        Detour(image, BbMenuEngine::Vma::DeserializeOptionsData, AddPageItemPrologue,
               sizeof(AddPageItemPrologue), reinterpret_cast<void*>(&DeserializeOptionsHook),
               reinterpret_cast<void**>(&deserialize_options_original), cursor) &&
        Detour(image, BbMenuEngine::Vma::CommitPageToOptions, AddPageItemPrologue,
               sizeof(AddPageItemPrologue), reinterpret_cast<void*>(&CommitPageToOptionsHook),
               reinterpret_cast<void**>(&commit_page_to_options_original), cursor);
    if (ok && bbcoop_active()) {
        BbTradeMenu::PatchImage(image, size, cursor);
    }
    mprotect(stubs, page, PROT_READ | PROT_EXEC);
    std::printf("Game menu: %s (Title Exit Game + unified Controls + %zu pages in System)\n",
                ok ? "the port's pages are in" : "hooks failed, off", pages.size());
}

bool CapturesInput() {
    const long long now = NowSteadyMs();
    if (capturing_action.load(std::memory_order_relaxed) >= 0) {
        if (now - last_capture_step_ms.load(std::memory_order_relaxed) > 400) {
            capturing_action.store(-1, std::memory_order_relaxed);
            return false;
        }
        return true;
    }
    return false;
}

bool InCaptureCooldown() {
    return NowSteadyMs() < capture_cooldown_ms.load(std::memory_order_relaxed);
}

void NotifyWheelCapture(int dir) {
    if (capturing_action.load(std::memory_order_relaxed) >= 0 && dir != 0) {
        captured_wheel.store(dir > 0 ? 1 : -1, std::memory_order_relaxed);
    }
}

bool DirectWheelScrollActive() {
    return NowSteadyMs() - last_direct_wheel_ms.load(std::memory_order_relaxed) < 150;
}

bool CommitDebouncedDisplaySettings(BbSettings::Values& s, bool force) {
    if (!display_heavy_dirty.load(std::memory_order_acquire)) {
        return false;
    }
    if (!force && NowSteadyMs() - display_heavy_dirty_ms.load(std::memory_order_relaxed) < 100) {
        return false;
    }
    display_heavy_dirty.store(false, std::memory_order_release);
    const int aspect = std::clamp(disp_aspect, 0, BbSettings::AspectCount - 1);
    const auto chosen_out = BbSettings::PackSize(MenuOutput(aspect, disp_output_idx));
    if (chosen_out != s.output_res.load()) {
        s.output_res_auto = false;
        s.output_res = chosen_out;
    }
    s.aspect = aspect;

    int target_upscaler = BbSettings::UpscalerOff;
    int target_dlss_preset = s.dlss_preset.load();
    const int target_preset = std::clamp(disp_upscale_preset, int(BbSettings::NativeAA), int(BbSettings::UltraPerformance));
    const bool target_fxaa = (disp_aa_mode == AaFxaa);

    if (disp_upscaler_choice == DispUpOff) {
        target_upscaler = BbSettings::UpscalerOff;
        if (disp_aa_mode == AaDlaa) {
            target_dlss_preset = 11;
        } else if (disp_aa_mode == AaDlaaCnn) {
            target_dlss_preset = 6;
        }
    } else {
        switch (disp_upscaler_choice) {
        case DispUpDlss4:
            target_upscaler = BbSettings::UpscalerDlss;
            target_dlss_preset = 11;
            break;
        case DispUpDlss45M:
            target_upscaler = BbSettings::UpscalerDlss;
            target_dlss_preset = 13;
            break;
        case DispUpDlss45L:
            target_upscaler = BbSettings::UpscalerDlss;
            target_dlss_preset = 12;
            break;
        case DispUpDlss3:
            target_upscaler = BbSettings::UpscalerDlss;
            target_dlss_preset = 6;
            break;
        case DispUpFsr4:
            target_upscaler = BbSettings::UpscalerFsr4;
            break;
        case DispUpFsr411:
            target_upscaler = BbSettings::UpscalerFsr411;
            break;
        case DispUpFsr31:
        default:
            target_upscaler = BbSettings::UpscalerFsr3;
            break;
        }
    }

    s.aa_mode = disp_aa_mode;
    s.aa_mode_chosen = true;
    s.upscaler = UpscalerAvailable(target_upscaler) ? target_upscaler : int(BbSettings::UpscalerFsr3);
    s.dlss_preset = target_dlss_preset;
    s.preset = target_preset;
    s.effects[GameAaEffectIdx] = target_fxaa;
    values[FirstEffect + GameAaEffectIdx] = target_fxaa ? 1 : 0;
    applied[FirstEffect + GameAaEffectIdx] = target_fxaa ? 1 : 0;
    bytes[FirstEffect + GameAaEffectIdx] = u8(target_fxaa ? 1 : 0);
    BbGuestHooks::ApplyGameEffects();
    return true;
}

void FlushPendingSaves() {
    auto& s = BbSettings::Get();
    if (values_valid && CommitDebouncedDisplaySettings(s, true)) {
        BbSettings::Save();
    } else {
        BbSettings::Save();
    }
    if (auto* opt = ActiveSystemOptions()) {
        QueueNativeOptionsDiskSync(*opt);
    }
    FlushNativeOptionsDiskSync(true);
    runtime_file_drain_sync();
}

void Poll() {
    const long long now_ms = NowSteadyMs();
    if (g_exit_to_desktop_confirmed.load(std::memory_order_acquire) && image_base != 0) {
        const auto* slm =
            *reinterpret_cast<const u8* const*>(image_base + BbMenuEngine::Vma::FrpgSaveLoadManPtr);
        const auto* gdm = *reinterpret_cast<const u8* const*>(image_base + GameDataManGlobal);
        const auto* menu_man = *reinterpret_cast<const u8* const*>(image_base + MenuManGlobal);
        const bool slm_ok = reinterpret_cast<std::uintptr_t>(slm) >= 0x10000ULL;
        const bool gdm_ok = reinterpret_cast<std::uintptr_t>(gdm) >= 0x10000ULL;
        const bool mm_ok = reinterpret_cast<std::uintptr_t>(menu_man) >= 0x10000ULL;

        const bool save_busy =
            slm_ok &&
            (slm[BbMenuEngine::FrpgSaveLoadManLayout::kRequestSaveSlot] != 0u ||
             slm[BbMenuEngine::FrpgSaveLoadManLayout::kRequestSaveSystemData] != 0u ||
             *reinterpret_cast<const u32*>(slm + BbMenuEngine::FrpgSaveLoadManLayout::kSaveState) != 0u);
        if (save_busy) {
            g_exit_to_desktop_saw_save_busy.store(true, std::memory_order_relaxed);
            g_exit_to_desktop_idle_since_ms.store(0, std::memory_order_relaxed);
        } else {
            const bool in_world = gdm_ok && (*reinterpret_cast<const u64*>(gdm + 0x08) >= 0x10000ULL);
            const std::int32_t active_slot =
                slm_ok ? *reinterpret_cast<const std::int32_t*>(
                             slm + BbMenuEngine::FrpgSaveLoadManLayout::kActiveSaveSlot)
                       : -1;
            const bool quit_flag =
                mm_ok && (*reinterpret_cast<const u32*>(menu_man + 0x25c) != 0u);
            const long long elapsed =
                now_ms - g_exit_to_desktop_arm_ms.load(std::memory_order_relaxed);
            const bool left_world = !in_world || active_slot < 0 || !quit_flag;
            const bool saw_busy = g_exit_to_desktop_saw_save_busy.load(std::memory_order_relaxed);
            if (left_world || (saw_busy && elapsed >= 1200) || elapsed >= 8000) {
                long long idle_since =
                    g_exit_to_desktop_idle_since_ms.load(std::memory_order_relaxed);
                if (idle_since == 0) {
                    g_exit_to_desktop_idle_since_ms.store(now_ms, std::memory_order_relaxed);
                } else if (now_ms - idle_since >= 200) {
                    PerformCleanExitToDesktop("Exit to Desktop (autosave complete)");
                }
            }
        }
    }
    if (!native_options_bootstrapped.load(std::memory_order_acquire) && image_base != 0) {
        u8* const slm = *reinterpret_cast<u8* const*>(image_base + BbMenuEngine::Vma::FrpgSaveLoadManPtr);
        if (slm && slm[BbMenuEngine::FrpgSaveLoadManLayout::kSaveEnabled] != 0) {
            if (auto* opt = ActiveSystemOptions()) {
                ReconcileNativeOptionsOnLoad(opt);
            }
        }
    }

    if (BbSettings::ConsumeExternalIniDirty()) [[unlikely]] {
        if (BbSettings::ReloadExternalIfModified()) {
            BbGuestHooks::ApplyGameEffects();
            if (auto* opt = ActiveSystemOptions()) {
                ApplySettingsToLiveNativeOptions(opt);
            }
        }
    }

    if (native_options_dirty.load(std::memory_order_acquire) &&
        now_ms - native_options_dirty_ms.load(std::memory_order_relaxed) >= 150) {
        FlushNativeOptionsDiskSync(false);
    }

    if (!values_valid) {
        return;
    }
    auto& s = BbSettings::Get();
    bool saved = CommitDebouncedDisplaySettings(s, false);

    // Apply Effects page toggles immediately.
    int now_values[FieldCount];
    std::memcpy(now_values, values, sizeof(now_values));
    for (int f = 0; f < FieldCount; ++f) {
        if (byte_field[f]) {
            now_values[f] = bytes[f];
        }
    }
    if (now_values[AudioModeField] != applied[AudioModeField]) {
        const int next_mode = std::clamp(now_values[AudioModeField], 0, BbSettings::AudioModeCount - 1);
        s.audio_mode.store(next_mode, std::memory_order_relaxed);
        applied[AudioModeField] = next_mode;
        saved = true;
    }
    bool effects_changed = false;
    for (int e = 0; e < BbSettings::EffectCount; ++e) {
        if (now_values[FirstEffect + e] != applied[FirstEffect + e]) {
            s.effects[e] = now_values[FirstEffect + e] != 0;
            applied[FirstEffect + e] = now_values[FirstEffect + e];
            if (e == GameAaEffectIdx && disp_upscaler_choice == DispUpOff &&
                (disp_aa_mode == AaOff || disp_aa_mode == AaFxaa)) {
                disp_aa_mode = s.effects[e].load() ? AaFxaa : AaOff;
            }
            effects_changed = true;
        }
    }
    if (effects_changed) {
        BbGuestHooks::ApplyGameEffects();
        saved = true;
    }
    if (saved) {
        BbSettings::Save();
    }
}

bool SignInNotice(SignInWords& words, bool game_language) {
    if (!bbcoop_active()) {
        return false;
    }
    char server[96] = {};
    char reason[128] = {};
    const int problem = bbcoop_sign_in_problem(server, sizeof(server), reason, sizeof(reason));
    if (problem == BBCOOP_SIGN_IN_OK || problem == BBCOOP_SIGN_IN_CONNECTING) {
        return false;
    }
    const BbSettings::MenuLanguage game = BbSettings::GameLanguage();
    const auto T = [&](const char* english, const char* russian) {
        return game_language ? BbSettings::Translate(game, english, russian)
                             : BbSettings::MenuText(english, russian);
    };
    const char* what = nullptr;
    const char* check = nullptr;
    switch (problem) {
    case BBCOOP_SIGN_IN_REFUSED:
        words.what = reason;
        words.check = T("Update the game and the server to the same release, then start the game again.",
                        "Обновите игру и сервер до одной версии и запустите игру снова.");
        return true;
    case BBCOOP_SIGN_IN_NO_ANSWER:
        what = T("Can't reach the co-op server at %s", "Нет связи с кооп-сервером %s");
        check = T("The server may not be started, a firewall may be blocking it, or the address is wrong. "
                  "Fix it, then start the game again.",
                  "Возможно, сервер не запущен, его блокирует брандмауэр или адрес неверен. "
                  "Исправьте это и запустите игру снова.");
        break;
    case BBCOOP_SIGN_IN_WRONG_LOGIN:
        what = T("The co-op server at %s did not accept your login or password",
                 "Кооп-сервер %s не принял ваш логин или пароль");
        check = T("Check them in the launcher's co-op settings, then start the game again.",
                  "Проверьте их в настройках кооператива в лаунчере и запустите игру снова.");
        if (reason[0]) {
            words.what = reason;
            words.check = check;
            return true;
        }
        break;
    default:
        what = T("Could not sign in to the co-op server at %s", "Не удалось войти на кооп-сервер %s");
        check = T("Start the game again. If it stays, update the game and the server to the same release.",
                  "Запустите игру снова. Если не поможет, обновите игру и сервер до одной версии.");
        break;
    }
    char line[256];
    std::snprintf(line, sizeof(line), what, server);
    words.what = line;
    words.check = check;
    return true;
}

std::uint64_t ImageBase() {
    return image_base;
}

std::uint32_t AddGameText(const char* english, const char* russian) {
    return AddText(english, russian);
}

std::uint32_t SetDynamicText(int slot, const char* utf8) {
    slot = std::clamp(slot, 0, CoopDynamicSlots - 1);
    coop_dynamic_texts[slot] = Utf16(utf8 ? utf8 : "");
    return CoopDynamicBase + u32(slot);
}

void DestroyGameText(unsigned char* text) {
    DestroyText(text);
}

void DestroyGameFunction(unsigned char* function) {
    DestroyFunction(function);
}

int LiveSeVolume() {
    if (const BbMenuEngine::CSOptionsData* opt = ActiveSystemOptions()) {
        return std::clamp(int(opt->se_volume), 0, 10);
    }
    return std::clamp(BbSettings::Get().se_volume.load(std::memory_order_relaxed), 0, 10);
}

bool IsOfflineMode() {
    if (image_base == 0) {
        return false;
    }
    const auto* flag = reinterpret_cast<const volatile u8*>(
        image_base + BbMenuEngine::Vma::TitleOfflineModeFlag);
    return *flag == 1;
}

static std::string Utf16LeToUtf8(const std::uint16_t* src, std::size_t max_chars) {
    std::string out;
    out.reserve(max_chars * 2);
    for (std::size_t i = 0; i < max_chars; ++i) {
        const std::uint32_t cp = src[i];
        if (cp == 0) break;
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xc0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        } else {
            out.push_back(static_cast<char>(0xe0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3f)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3f)));
        }
    }
    return out;
}

bool ReadSaveSlots(std::vector<SaveSlotInfo>& out_slots, int& out_last_slot) {
    out_slots.clear();
    out_last_slot = -1;
    if (image_base == 0) {
        return false;
    }
    const auto* gdm = *reinterpret_cast<const u8* const*>(image_base + GameDataManGlobal);
    if (reinterpret_cast<std::uintptr_t>(gdm) < 0x10000) {
        return false;
    }
    const auto* profile = *reinterpret_cast<const u8* const*>(gdm + 0x50);
    const auto* save_list = *reinterpret_cast<const u8* const*>(gdm + 0x58);
    if (reinterpret_cast<std::uintptr_t>(save_list) < 0x10000) {
        return false;
    }
    int last_slot = -1;
    if (reinterpret_cast<std::uintptr_t>(profile) >= 0x10000) {
        last_slot = *reinterpret_cast<const std::int32_t*>(profile + 0x7d0);
    }
    for (int slot = 0; slot < 10; ++slot) {
        if (save_list[0x10 + slot] == 0) {
            continue;
        }
        // Verified exact RAM struct layout at eboot.bin 0x168c0fe..0x168c225 & 0x1b48223:
        //   entry = save_list + 0x20 + slot * 0x220
        //   +0x00: char16_t name[17], +0x24: u32 level, +0x28: u32 playtime_sec
        const u8* entry = save_list + 0x20 + std::size_t(slot) * 0x220;
        SaveSlotInfo info;
        info.slot = slot;
        info.name = Utf16LeToUtf8(reinterpret_cast<const std::uint16_t*>(entry), 16);
        if (info.name.empty()) {
            info.name = "Hunter " + std::to_string(slot + 1);
        }
        info.level = *reinterpret_cast<const std::uint32_t*>(entry + 0x24);
        info.playtime_sec = *reinterpret_cast<const std::uint32_t*>(entry + 0x28);
        out_slots.push_back(std::move(info));
        if (slot == last_slot) {
            out_last_slot = slot;
        }
    }
    if (out_last_slot < 0 && !out_slots.empty()) {
        out_last_slot = out_slots.front().slot;
    }
    return !out_slots.empty();
}

bool SetSelectedSaveSlot(int slot) {
    if (image_base == 0 || slot < 0 || slot >= 10) {
        return false;
    }
    const auto* gdm = *reinterpret_cast<const u8* const*>(image_base + GameDataManGlobal);
    if (reinterpret_cast<std::uintptr_t>(gdm) < 0x10000) {
        return false;
    }
    auto* profile = *reinterpret_cast<u8* const*>(gdm + 0x50);
    const auto* save_list = *reinterpret_cast<const u8* const*>(gdm + 0x58);
    if (reinterpret_cast<std::uintptr_t>(profile) < 0x10000 ||
        reinterpret_cast<std::uintptr_t>(save_list) < 0x10000) {
        return false;
    }
    if (save_list[0x10 + slot] == 0) {
        return false;
    }
    *reinterpret_cast<std::int32_t*>(profile + 0x7d0) = slot;
    return true;
}

bool IsDirectTitleLaunchReady() {
    if (!g_continue_functor.vtable || !g_continue_functor.title_ctx) {
        return false;
    }
    if (g_native_mp_title_active.load(std::memory_order_acquire)) {
        return true;
    }
    return g_title_menu_step.load(std::memory_order_acquire) != nullptr &&
           (NowSteadyMs() - g_title_menu_step_alive_ms.load(std::memory_order_acquire)) < 600;
}

bool RequestDirectTitleLaunch(int slot) {
    if (slot < 0 || slot >= 10 || !IsDirectTitleLaunchReady()) {
        return false;
    }
    g_pending_title_launch_slot.store(slot, std::memory_order_release);
    return true;
}

bool CanCreateTitleCharacter() {
    if (!IsDirectTitleLaunchReady() || g_title_char_create_active.load(std::memory_order_acquire)) {
        return false;
    }
    std::vector<SaveSlotInfo> slots;
    int last_slot = -1;
    ReadSaveSlots(slots, last_slot);
    return slots.size() < 10;
}

bool RequestTitleCreateCharacter() {
    if (!CanCreateTitleCharacter()) {
        return false;
    }
    g_pending_title_create_char.store(true, std::memory_order_release);
    return true;
}

bool IsTitleCharCreateActive() {
    return g_title_char_create_active.load(std::memory_order_acquire) ||
           g_pending_title_create_char.load(std::memory_order_acquire);
}

} // namespace BbGameMenu

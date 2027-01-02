// SPDX-License-Identifier: GPL-2.0-or-later
#include "bbport_settings.h"
#include "bbport_frame_rate.h"
#include "bbport_menu_i18n.h"
#include "bbport_system_info.h"
#include "common/thread.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Waddress"
#endif
#include "../../dantelion_gx/include/gx_direct_vulkan.h"
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif
#include <cmath>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
extern "C" void runtime_pad_reload_bindings(void);
#else
extern "C" __attribute__((weak)) void runtime_pad_reload_bindings(void);
#endif

namespace BbSettings {

namespace {

constexpr KeyActionDef kKeyDefs[KeyActionCount] = {
    {"key.r1", "Attack (R1)", "Обычный удар (R1)",
     "Right-hand weapon light attack (R1)",
     "Быстрый удар оружием в правой руке (R1)",
     "Mouse Left"},
    {"key.r2", "Strong Attack (R2)", "Сильный удар (R2)",
     "Right-hand heavy / charged attack (R2). Hold from behind for backstab",
     "Сильная / заряженная атака (R2). Удерживайте со спины для оглушения",
     "Left Shift+Mouse Left, Mouse 4"},
    {"key.l2", "Firearm / Parry (L2)", "Выстрел / Парирование (L2)",
     "Left-hand firearm shot or two-handed L2 attack (parry enemy attacks)",
     "Выстрел из пистолета в левой руке или особая атака L2 (парирование)",
     "Mouse Right"},
    {"key.l1", "Transform Weapon (L1)", "Трансформация (L1)",
     "Trick weapon transformation (L1). After dodge or R1: transform attack",
     "Трансформация оружия-обманки (L1). После удара/уворота — атака с трансф.",
     "E, Mouse 5"},
    {"key.dodge", "Dodge / Backstep", "Уклонение / Отскок",
     "Quickstep / Roll (with WASD) or Backstep (standing still)",
     "Отскок / Перекат (с WASD) или шаг назад (стоя на месте)",
     "Space"},
    {"key.sprint", "Sprint (Hold)", "Бег (удерж.)",
     "Hold to Sprint; press Dodge while sprinting to Jump (when Jump is unbound)",
     "Удерживайте для бега; нажмите Уклонение на бегу для прыжка (если Прыжок не назначен)",
     "Left Shift"},
    {"key.walk", "Slow Walk (Stealth)", "Медленный шаг (стелс)",
     "Hold to walk slowly (40% stick) for silent stealth backstabs",
     "Удерживайте для тихого медленного шага (40% стика) со спины",
     "Left Alt"},
    {"key.jump", "Jump", "Прыжок",
     "Optional separate Jump key (when bound, Sprint+Dodge cleanly rolls instead of jumping)",
     "Отдельная клавиша прыжка (если назначена, Спринт+Уклонение делает чистый перекат)",
     ""},
    {"key.triangle", "Heal / Blood Vial", "Лечение (Пузырёк)",
     "Use Blood Vial to restore HP (Triangle)",
     "Использовать Пузырёк крови для лечения (Треугольник)",
     "V"},
    {"key.square", "Use Quick Item", "Применить предмет",
     "Use selected quick item: Molotov, Bolt Paper, Hunter Tool (Square)",
     "Применить выбранный предмет: коктейль Молотова, бумага, инструмент",
     "R"},
    {"key.cross", "Interact / Confirm", "Действие / ОК",
     "Talk, open doors, pick up items, light lamps, confirm in menus (Cross)",
     "Говорить, открывать двери, подбирать предметы, зажигать фонари (Крест)",
     "F, Enter"},
    {"key.r3", "Lock-On Target (R3)", "Захват цели (R3)",
     "Lock camera onto enemy or reset camera forward (R3)",
     "Захват цели камерой или центрирование камеры (R3)",
     "Q"},
    {"key.down", "Switch Quick Item (Down)", "Смена предмета (Вниз)",
     "Cycle through equipped quick items / Hunter Tools (D-Pad Down)",
     "Переключение выбранного быстрого предмета / инструмента (Вниз)",
     "4, Wheel Down"},
    {"key.up", "Blood Bullets (Up)", "Кровавые пули (Вверх)",
     "Create +5 emergency Quicksilver Bullets using HP (D-Pad Up)",
     "Создать +5 экстренных ртутных пуль за счёт здоровья (Вверх)",
     "3"},
    {"key.right", "Switch Right Weapon", "Смена правого оружия",
     "Cycle between right-hand trick weapons (D-Pad Right)",
     "Переключение оружия в правой руке (Крестовина вправо)",
     "2"},
    {"key.left", "Switch Left Weapon", "Смена левого оружия",
     "Cycle between left-hand firearms / torches (D-Pad Left)",
     "Переключение пистолета / факела в левой руке (Крестовина влево)",
     "1"},
    {"key.touchpad", "Gestures (Left Pad)", "Жесты (Левый тачпад)",
     "Open Gestures menu (Left side of Touchpad)",
     "Открыть меню жестов (Левая сторона тачпада)",
     "G"},
    {"key.touchpad_right", "Personal Effects (Right)", "Личные вещи (Правый)",
     "Open Personal Effects quick belt (Right side of Touchpad)",
     "Быстрое меню личных вещей (Правая сторона тачпада)",
     "Backspace"},
    {"key.quick_1", "Quick Item Slot 1", "Быстрый предмет 1",
     "Direct hotkey for Quick Item slot 1 (e.g. 1). See Controls -> Quick Item Hotkeys for Select vs Use",
     "Прямая клавиша для 1-го слота быстрых предметов (напр. 1). Режим выбора/применения — в Управлении",
     ""},
    {"key.quick_2", "Quick Item Slot 2", "Быстрый предмет 2",
     "Direct hotkey for Quick Item slot 2 (e.g. 2). See Controls -> Quick Item Hotkeys for Select vs Use",
     "Прямая клавиша для 2-го слота быстрых предметов (напр. 2). Режим выбора/применения — в Управлении",
     ""},
    {"key.quick_3", "Quick Item Slot 3", "Быстрый предмет 3",
     "Direct hotkey for Quick Item slot 3 (e.g. 3). See Controls -> Quick Item Hotkeys for Select vs Use",
     "Прямая клавиша для 3-го слота быстрых предметов (напр. 3). Режим выбора/применения — в Управлении",
     ""},
    {"key.quick_4", "Quick Item Slot 4", "Быстрый предмет 4",
     "Direct hotkey for Quick Item slot 4 (e.g. 4). See Controls -> Quick Item Hotkeys for Select vs Use",
     "Прямая клавиша для 4-го слота быстрых предметов (напр. 4). Режим выбора/применения — в Управлении",
     ""},
    {"key.quick_5", "Quick Item Slot 5", "Быстрый предмет 5",
     "Direct hotkey for Quick Item slot 5 (e.g. 5). See Controls -> Quick Item Hotkeys for Select vs Use",
     "Прямая клавиша для 5-го слота быстрых предметов (напр. 5). Режим выбора/применения — в Управлении",
     ""},
    {"key.quick_6", "Quick Item Slot 6", "Быстрый предмет 6",
     "Direct hotkey for Quick Item slot 6 (e.g. 6). See Controls -> Quick Item Hotkeys for Select vs Use",
     "Прямая клавиша для 6-го слота быстрых предметов (напр. 6). Режим выбора/применения — в Управлении",
     ""},
    {"key.personal_1", "Personal Effect 1", "Личная вещь 1",
     "Use Personal Effects slot 1 (Right Touchpad / Backspace belt) directly without opening the menu",
     "Применить слот 1 панели Личных вещей (Правый тачпад / Backspace) сразу, без открытия меню",
     ""},
    {"key.personal_2", "Personal Effect 2", "Личная вещь 2",
     "Use Personal Effects slot 2 (Right Touchpad / Backspace belt) directly without opening the menu",
     "Применить слот 2 панели Личных вещей (Правый тачпад / Backspace) сразу, без открытия меню",
     ""},
    {"key.personal_3", "Personal Effect 3", "Личная вещь 3",
     "Use Personal Effects slot 3 (Right Touchpad / Backspace belt) directly without opening the menu",
     "Применить слот 3 панели Личных вещей (Правый тачпад / Backspace) сразу, без открытия меню",
     ""},
    {"key.personal_4", "Personal Effect 4", "Личная вещь 4",
     "Use Personal Effects slot 4 (Right Touchpad / Backspace belt) directly without opening the menu",
     "Применить слот 4 панели Личных вещей (Правый тачпад / Backspace) сразу, без открытия меню",
     ""},
    {"key.personal_5", "Personal Effect 5", "Личная вещь 5",
     "Use Personal Effects slot 5 (Right Touchpad / Backspace belt) directly without opening the menu",
     "Применить слот 5 панели Личных вещей (Правый тачпад / Backspace) сразу, без открытия меню",
     ""},
    {"key.personal_6", "Personal Effect 6", "Личная вещь 6",
     "Use Personal Effects slot 6 (Right Touchpad / Backspace belt) directly without opening the menu",
     "Применить слот 6 панели Личных вещей (Правый тачпад / Backspace) сразу, без открытия меню",
     ""},
    {"key.l3", "Sort / Dialogue (L3)", "Сортировка / Диалог (L3)",
     "Left Stick Click (L3): sort inventory and extra menu/dialogue actions (jump is Sprint + Dodge/Roll)",
     "Нажатие левого стика (L3): сортировка инвентаря и доп. действия в меню (прыжок — Спринт + Уворот)",
     "Left Ctrl"},
    {"key.options", "System Menu (Options)", "Меню системы (Options)",
     "Open main equipment, inventory, and system menu (Options)",
     "Открыть главное меню экипировки, инвентаря и системы (Options)",
     "Escape"},
    {"key.move_up", "Move Forward", "Движение вперёд",
     "Move character forward (Left Stick Up)",
     "Движение персонажа вперёд (Левый стик вверх)",
     "W"},
    {"key.move_down", "Move Backward", "Движение назад",
     "Move character backward (Left Stick Down)",
     "Движение персонажа назад (Левый стик вниз)",
     "S"},
    {"key.move_left", "Move Left", "Движение влево",
     "Strafe / move character left (Left Stick Left)",
     "Движение персонажа влево (Левый стик влево)",
     "A"},
    {"key.move_right", "Move Right", "Движение вправо",
     "Strafe / move character right (Left Stick Right)",
     "Движение персонажа вправо (Левый стик вправо)",
     "D"},
    {"key.look_up", "Camera Up (Key)", "Камера вверх (Кл.)",
     "Rotate camera up using keyboard (Right Stick Up)",
     "Поворот камеры вверх с клавиатуры (Правый стик вверх)",
     "I"},
    {"key.look_down", "Camera Down (Key)", "Камера вниз (Кл.)",
     "Rotate camera down using keyboard (Right Stick Down)",
     "Поворот камеры вниз с клавиатуры (Правый стик вниз)",
     "K"},
    {"key.look_left", "Camera Left (Key)", "Камера влево (Кл.)",
     "Rotate camera left using keyboard (Right Stick Left)",
     "Поворот камеры влево с клавиатуры (Правый стик влево)",
     "J"},
    {"key.look_right", "Camera Right (Key)", "Камера вправо (Кл.)",
     "Rotate camera right using keyboard (Right Stick Right)",
     "Поворот камеры вправо с клавиатуры (Правый стик вправо)",
     "L"},
    {"hotkey.release_mouse", "Release Mouse Cursor", "Освободить курсор",
     "Release or recapture the mouse cursor (default: F1)",
     "Освободить или вернуть курсор мыши в окно игры (по умолч.: F1)",
     "F1"},
    {"hotkey.coop_menu", "Multiplayer / Co-op Menu", "Меню мультиплеера",
     "Open or close the Yharnam Together co-op menu (default: F2)",
     "Открыть или закрыть меню кооператива (по умолч.: F2)",
     "F2"},
    {"hotkey.fps_limit_30", "30 FPS Toggle (Cutscenes)", "Лимит 30 FPS (катсцены)",
     "Toggle 30 FPS cap for cutscene-safe playback (default: F3)",
     "Переключить лимит 30 FPS для проблемных катсцен (по умолч.: F3)",
     "F3"},
    {"hotkey.camera_follow", "Camera Follow Mode", "Режим слежения камеры",
     "Cycle camera follow mode: Original (PS4) / Balanced / Locked (1:1) (default: F4)",
     "Переключить следование камеры: Оригинал (PS4) / Баланс / Жёсткий (1:1) (по умолч.: F4)",
     "F4"},
    {"hotkey.free_camera", "Free Camera", "Свободная камера",
     "Toggle Free Camera when enabled in Effects / Co-op (default: F7)",
     "Переключить свободную камеру, если она включена (по умолч.: F7)",
     "F7"},
    {"hotkey.debug", "Debug Overlay", "Дебаг-оверлей",
     "Show or hide compact performance overlay (default: F8)",
     "Показать или скрыть компактный оверлей FPS и нагрузки (по умолч.: F8)",
     "F8"},
    {"hotkey.additional_debug", "Detailed Debug Overlay", "Подробный дебаг",
     "Open or switch to detailed CPU & GPU breakdown (default: F9)",
     "Открыть или переключить подробный дебаг CPU и GPU (по умолч.: F9)",
     "F9"},
    {"hotkey.god_menu", "God Menu", "God Menu",
     "Open or close the PC port overlay & God Menu (default: Insert)",
     "Открыть или закрыть меню настроек и God Menu (по умолч.: Insert)",
     "Insert"},
};

std::mutex key_mutex;
std::array<std::string, KeyActionCount> key_bindings = [] {
    std::array<std::string, KeyActionCount> arr{};
    for (int i = 0; i < KeyActionCount; ++i) {
        arr[i] = kKeyDefs[i].default_val;
    }
    return arr;
}();

constexpr PadActionDef kPadDefs[PadActionCount] = {
    {"pad.r1", "Attack (R1)", "Обычный удар (R1)",
     "Right-hand weapon light attack (R1 / RB)",
     "Быстрый удар оружием в правой руке (R1 / RB)",
     "rightshoulder"},
    {"pad.r2", "Strong Attack (R2)", "Сильный удар (R2)",
     "Right-hand heavy / charged attack (R2 / RT)",
     "Сильная / заряженная атака (R2 / RT)",
     "righttrigger"},
    {"pad.l2", "Firearm / Parry (L2)", "Выстрел / Парирование (L2)",
     "Left-hand firearm shot or two-handed L2 parry (L2 / LT)",
     "Выстрел из пистолета или особая атака / парирование (L2 / LT)",
     "lefttrigger"},
    {"pad.l1", "Transform Weapon (L1)", "Трансформация (L1)",
     "Trick weapon transformation (L1 / LB)",
     "Трансформация оружия-обманки (L1 / LB)",
     "leftshoulder"},
    {"pad.circle", "Dodge / Sprint / Back", "Уклонение / Бег / Назад",
     "Tap to Dodge/Roll, hold to Sprint, Back in menus (Circle / B)",
     "Нажатие — уклонение, удержание — бег, Назад в меню (Круг / B)",
     "b"},
    {"pad.triangle", "Heal / Blood Vial", "Лечение (Пузырёк)",
     "Use Blood Vial to restore HP (Triangle / Y)",
     "Использовать Пузырёк крови для лечения (Треугольник / Y)",
     "y"},
    {"pad.square", "Use Quick Item", "Применить предмет",
     "Use selected quick item or Hunter Tool (Square / X)",
     "Применить выбранный быстрый предмет или инструмент (Квадрат / X)",
     "x"},
    {"pad.cross", "Interact / Confirm", "Действие / ОК",
     "Interact, pick up items, light lamps, confirm in menus (Cross / A)",
     "Действие, подбор предметов, зажечь фонарь, подтвердить (Крест / A)",
     "a"},
    {"pad.r3", "Lock-On Target (R3)", "Захват цели (R3)",
     "Lock camera onto enemy or reset camera forward (R3 / RS)",
     "Захват цели камерой или центрирование камеры (R3 / RS)",
     "rightstick"},
    {"pad.down", "Switch Quick Item (Down)", "Смена предмета (Вниз)",
     "Cycle equipped quick items / Hunter Tools (D-Pad Down)",
     "Переключение быстрого предмета / инструмента (Крестовина вниз)",
     "dpdown"},
    {"pad.up", "Blood Bullets (Up)", "Кровавые пули (Вверх)",
     "Create +5 emergency Quicksilver Bullets using HP (D-Pad Up)",
     "Создать +5 экстренных ртутных пуль за счёт здоровья (Крест. вверх)",
     "dpup"},
    {"pad.right", "Switch Right Weapon", "Смена правого оружия",
     "Cycle right-hand trick weapons (D-Pad Right)",
     "Переключение оружия в правой руке (Крестовина вправо)",
     "dpright"},
    {"pad.left", "Switch Left Weapon", "Смена левого оружия",
     "Cycle left-hand firearms / torches (D-Pad Left)",
     "Переключение пистолета / факела в левой руке (Крестовина влево)",
     "dpleft"},
    {"pad.touchpad", "Gestures (Left Pad)", "Жесты (Левый тачпад)",
     "Open Gestures menu (Left Touchpad / View)",
     "Открыть меню жестов (Левая сторона тачпада / View)",
     "back, touchpad"},
    {"pad.touchpad_right", "Personal Effects (Right)", "Личные вещи (Правый)",
     "Optional button for Right Touchpad quick belt (PS4/PS5 touchpad works natively)",
     "Доп. кнопка для меню личных вещей (правый тачпад PS4/PS5 работает нативно)",
     ""},
    {"pad.l3", "Sort / Dialogue (L3)", "Сортировка / Диалог (L3)",
     "Left Stick Click (L3 / LS): sort inventory and extra menu/dialogue actions (jump is Sprint + Circle)",
     "Нажатие левого стика (L3 / LS): сортировка инвентаря и доп. действия в меню (прыжок — Спринт + Круг)",
     "leftstick"},
    {"pad.jump", "Jump", "Прыжок",
     "Optional separate Jump button (e.g. L3 / Left Stick): jumps during gameplay without triggering on Sort or dialogue",
     "Отдельная кнопка прыжка (напр. L3): прыгает в игре, не мешая сортировке инвентаря и диалогам",
     ""},
    {"pad.options", "System Menu (Options)", "Меню системы (Options)",
     "Open main equipment, inventory, and system menu (Options / Menu)",
     "Открыть главное меню экипировки, инвентаря и системы (Options / Menu)",
     "start"},
};

std::mutex pad_mutex;
std::array<std::string, PadActionCount> pad_bindings = [] {
    std::array<std::string, PadActionCount> arr{};
    for (int i = 0; i < PadActionCount; ++i) {
        arr[i] = kPadDefs[i].default_val;
    }
    return arr;
}();

std::mutex net_pw_mutex;
std::string network_password_str;
std::mutex fly_hotkey_mutex;
std::string fly_hotkey_str;
std::atomic<long long> last_known_ini_mtime_ns{0};
std::atomic<bool> external_ini_dirty{false};
std::mutex external_watcher_mutex;
std::condition_variable external_watcher_cv;
bool external_watcher_stop = false;
std::thread external_watcher_thread;

constexpr const char* kGameLanguages[GameLanguageCount] = {
    "jajp", "engb", "frfr", "itit", "dede", "eses", "esar", "ptbr", "enus", "nlnl", "plpl",
    "ruru", "dadk", "nono", "fifi", "svse", "trtr", "ptpt", "zhtw", "kokr", "zhcn",
};

long long CurrentIniMtimeNs(const char* path) {
    std::error_code ec;
    const auto ft = std::filesystem::last_write_time(path, ec);
    if (ec) return 0;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(ft.time_since_epoch()).count();
}

const char* Path() {
    const char* env = std::getenv("BB_CONFIG");
    return env && env[0] ? env : "bbport.ini";
}

float Clamp(float v, float lo, float hi) {
    return std::clamp(v, lo, hi);
}

void Set(Values& v, const std::string& key, const std::string& value) {
    const float f = float(std::atof(value.c_str()));
    const int i = std::atoi(value.c_str());
    if (key == "menu_language") {
        if (value == "en") v.menu_language = MenuLanguage::English;
        else if (value == "ru") v.menu_language = MenuLanguage::Russian;
        else std::printf("Settings: unknown menu_language '%s' (expected en or ru)\n", value.c_str());
        v.menu_language_chosen = value == "en" || value == "ru";
    } else if (key == "god_menu_theme") {
        if (value == "native" || value == "grimoire" || value == "1") {
            v.god_menu_theme = GodMenuThemeNative;
        } else if (value == "classic" || value == "imgui" || value == "0") {
            v.god_menu_theme = GodMenuThemeClassic;
        } else {
            std::printf("Settings: unknown god_menu_theme '%s' (expected classic or native)\n",
                        value.c_str());
        }
    } else if (key == "spawner_view_mode") {
        if (value == "list" || value == "1") {
            v.spawner_view_mode = SpawnerViewList;
        } else if (value == "grid" || value == "matrix" || value == "0") {
            v.spawner_view_mode = SpawnerViewGrid;
        } else {
            std::printf("Settings: unknown spawner_view_mode '%s' (expected grid or list)\n",
                        value.c_str());
        }
    } else if (key == "cheats.fly_hotkey") {
        SetFlyHotkey(value);
    } else if (key == "cheats.saved_toggles") {
        v.saved_cheat_toggles_mask.store(ParseSavedCheatToggles(value), std::memory_order_relaxed);
    } else if (key == "upscaler") {
        for (int u = 0; u < UpscalerCount; ++u) {
            if (value == UpscalerName(u)) {
                v.upscaler = u;
            }
        }
    } else if (key == "aa_mode") {
        for (int a = 0; a < AaCount; ++a) {
            if (value == AaModeName(a)) {
                v.aa_mode = a;
                v.aa_mode_chosen = true;
            }
        }
    } else if (key == "preset") {
        v.preset = std::clamp(i, 0, PresetCount - 1);
    } else if (key == "sharpen") {
        v.sharpen = i != 0;
    } else if (key == "sharpness") {
        v.sharpness = Clamp(f, 0.0f, 2.0f);
    } else if (key == "jitter") {
        v.jitter = i != 0;
    } else if (key == "reactive") {
        v.reactive = i != 0;
    } else if (key == "object_motion") {
        v.object_motion = i != 0;
    } else if (key == "object_motion_chosen") {
        v.object_motion_chosen = i != 0;
    } else if (key == "reactive_scale") {
        v.reactive_scale = Clamp(f, 0.0f, 16.0f);
    } else if (key == "reactive_threshold") {
        v.reactive_threshold = Clamp(f, 0.0f, 1.0f);
    } else if (key == "reactive_max") {
        v.reactive_max = Clamp(f, 0.0f, 1.0f);
    } else if (key == "debug_view") {
        v.debug_view = std::clamp(i, 0, DebugViewCount - 1);
    } else if (key == "show_fps") {
        v.show_fps = i != 0;
    } else if (key == "show_additional_debug") {
        v.show_additional_debug = i != 0;
    } else if (key == "auto_hud_log_15s") {
        v.dbg_auto_hud_log_15s.store(i != 0, std::memory_order_relaxed);
    } else if (key == "menu_pos") {
        float x = -1.0f, y = -1.0f;
        if (std::sscanf(value.c_str(), "%f,%f", &x, &y) == 2 && x >= -0.45f && x <= 1.0f && y >= -0.45f &&
            y <= 1.0f) {
            v.menu_x = x;
            v.menu_y = y;
        }
    } else if (key == "menu_size") {
        float w = -1.0f, h = -1.0f;
        if (std::sscanf(value.c_str(), "%f,%f", &w, &h) == 2 && w >= 0.10f && w <= 1.0f && h >= 0.10f &&
            h <= 1.0f) {
            v.menu_w = w;
            v.menu_h = h;
        }
    } else if (key == "menu_scroll") {
        v.menu_scroll_y = Clamp(f, 0.0f, 50000.0f);
    } else if (key == "menu_sec_controls") {
        v.menu_sec_controls = i != 0;
    } else if (key == "menu_sec_developer") {
        v.menu_sec_developer = i != 0;
    } else if (key == "menu_sec_toypad") {
        v.menu_sec_toypad = i != 0;
    } else if (key == "cloth_exp_mode") {
        if (value == "0" || value == "off" || value == "false") {
            v.cloth_exp_mode = 0;
        } else if (value == "1" || value == "havok") {
            v.cloth_exp_mode = 1;
        } else if (value == "1.1" || value == "2" || value == "fp64") {
            v.cloth_exp_mode = 2;
        } else if (value == "1.2" || value == "3" || value == "xpbd") {
            v.cloth_exp_mode = 3;
        } else {
            v.cloth_exp_mode = std::clamp(i, 0, 3);
        }
        v.cloth_exp_chosen = true;
    } else if (key == "cloth_exp_range") {
        int r0 = 0, r1 = 39;
        if (std::sscanf(value.c_str(), "%d,%d", &r0, &r1) == 2) {
            r0 = std::clamp(r0, 0, 255);
            r1 = std::clamp(r1, r0, 255);
            v.cloth_exp_min = r0;
            v.cloth_exp_max = r1;
            v.cloth_exp_chosen = true;
        }
    } else if (key == "xpbd_tuning") {
        float c = 1.0f, a = 1.0f, d = 1.0f;
        if (std::sscanf(value.c_str(), "%f,%f,%f", &c, &a, &d) == 3) {
            // Migrate legacy pre-overhaul default triple (2.50, 0.25, 1.50) to calibrated 1.00x parity.
            if (std::abs(c - 2.50f) < 0.01f && std::abs(a - 0.25f) < 0.01f &&
                std::abs(d - 1.50f) < 0.01f) {
                c = 1.00f;
                a = 1.00f;
                d = 1.00f;
            }
            v.xpbd_compliance = Clamp(c, 0.10f, 4.0f);
            v.xpbd_aero = Clamp(a, 0.0f, 3.0f);
            v.xpbd_damping = Clamp(d, 0.15f, 3.0f);
            v.xpbd_tuning_chosen = true;
        }
    } else if (key == "native_postfx") {
        v.native_postfx = i != 0;
        v.native_postfx_tuning_chosen = true;
    } else if (key == "native_postfx_tuning") {
        float bi = 1.00f, bt = 1.00f, mb = 1.00f, df = 1.00f, dd = 1.00f, ci = 1.00f, cf = 0.55f;
        const int parsed =
            std::sscanf(value.c_str(), "%f,%f,%f,%f,%f,%f,%f", &bi, &bt, &mb, &df, &dd, &ci, &cf);
        if (parsed >= 4) {
            // Migrate legacy pre-tonemap v1.2.5 default pair (0.250, 2.50) to exact 1.00x parity.
            if (std::abs(bi - 0.25f) < 0.005f && std::abs(bt - 2.50f) < 0.02f) {
                bi = 1.00f;
                bt = 1.00f;
            }
            v.native_bloom_intensity = Clamp(bi, 0.0f, 2.50f);
            if (bi <= 1e-4f) {
                v.effects[7] = false;
            }
            v.native_bloom_threshold = Clamp(bt, 0.25f, 4.00f);
            v.native_mb_obj_boost = Clamp(mb, 0.25f, 4.00f);
            v.native_dof_strength = Clamp(df, 0.00f, 3.00f);
            v.native_dof_distance = (parsed >= 5) ? Clamp(dd, 0.25f, 3.00f) : 1.00f;
            if (parsed >= 6) {
                const float clamped_ci = Clamp(ci, 0.00f, 2.00f);
                if (clamped_ci <= 1e-4f) {
                    v.effects[0] = false;
                    v.native_ca_intensity = 1.00f;
                } else {
                    v.native_ca_intensity = clamped_ci;
                }
            }
            if (parsed >= 7) {
                v.native_ca_falloff = Clamp(cf, 0.00f, 1.00f);
            }
            v.native_postfx_tuning_chosen = true;
        }
    } else if (key == "native_dof_mode") {
        v.native_dof_mode = std::clamp(i, 0, 1);
        v.native_postfx_tuning_chosen = true;
    } else if (key == "native_ca_mode") {
        v.native_ca_mode = std::clamp(i, 0, 1);
        v.native_postfx_tuning_chosen = true;
    } else if (key == "native_mb_debug_vis") {
        v.native_mb_debug_vis = i != 0;
        v.native_postfx_tuning_chosen = true;
    } else if (key == "fsr4_auto_exposure") {
        v.fsr4_auto_exposure = i != 0;
    } else if (key == "fsr4_invert_jitter") {
        v.fsr4_invert_jitter = i != 0;
    } else if (key == "model_lod") {
        v.model_lod = std::clamp(i, -2, 2);
    } else if (key == "distant_characters_smooth") {
        v.distant_characters_smooth = (value != "0" && value != "false" && value != "off" &&
                                       value != "default");
    } else if (key == "frame_generation") {
        if (value == "0" || value == "off" || value == "false") {
            v.frame_generation = FrameGenOff;
        } else if (value == "1" || value == "on" || value == "true" || value == "fsr3" ||
                   value == "fsr3_2x") {
            v.frame_generation = FrameGenFsr3;
        } else if (value == "fsr3_3x" || value == "fsr33x") {
            v.frame_generation = FrameGenFsr3_3x;
        } else if (value == "fsr3_4x" || value == "fsr34x") {
            v.frame_generation = FrameGenFsr3_4x;
        } else if (value == "2" || value == "dlss" || value == "dlss_2x" || value == "dlss2x") {
            v.frame_generation = FrameGenDlss2x;
        } else if (value == "3" || value == "dlss_3x" || value == "dlss3x") {
            v.frame_generation = FrameGenDlss3x;
        } else if (value == "4" || value == "dlss_4x" || value == "dlss4x") {
            v.frame_generation = FrameGenDlss4x;
        } else {
            v.frame_generation = FrameGenOff;
        }
    } else if (key == "live_resolution") {
        v.live_resolution = value == "auto" ? -1 : std::clamp(i, 0, 1);
    } else if (key == "output_res") {
        int w = 0, h = 0;
        if (value == "auto") {
            v.output_res_auto = true;
        } else if (std::sscanf(value.c_str(), "%dx%d", &w, &h) == 2 && w >= 320 && h >= 200 && w <= 16384 &&
                   h <= 16384) {
            v.output_res = PackSize({w, h});
            v.output_res_auto = false;
        }
    } else if (key == "aspect_ratio") {
        v.aspect = AspectAuto;
        for (int a = 0; a < AspectCount; ++a) {
            if (value == AspectKey(a)) v.aspect = a;
        }
    } else if (key == "window_mode") {
        if (value == "fullscreen" || value == "0") {
            v.window_mode = WindowModeFullscreen;
            v.window_mode_chosen = true;
        } else if (value == "borderless" || value == "borderless_windowed" || value == "1") {
            v.window_mode = WindowModeBorderless;
            v.window_mode_chosen = true;
        } else if (value == "windowed" || value == "2") {
            v.window_mode = WindowModeWindowed;
            v.window_mode_chosen = true;
        }
    } else if (key == "fullscreen") {
        if (!v.window_mode_chosen.load()) {
            if (value == "borderless" || value == "borderless_windowed" || value == "2") {
                v.window_mode = WindowModeBorderless;
            } else if (value == "0" || value == "false" || value == "off" || value == "windowed") {
                v.window_mode = WindowModeWindowed;
            } else if (value == "1" || value == "true" || value == "on" || value == "fullscreen") {
                v.window_mode = WindowModeFullscreen;
            }
        }
    } else if (key == "mouse_look") {
        v.mouse_look = i != 0;
    } else if (key == "mouse_invert_y") {
        v.mouse_invert_y = i != 0;
    } else if (key == "mouse_sensitivity") {
        v.mouse_sensitivity = Clamp(f, 0.05f, 20.0f);
    } else if (key == "camera_follow_mode") {
        if (value == "original" || value == "ps4" || value == "0") {
            v.camera_follow_mode = CameraFollowOriginal;
        } else if (value == "balanced" || value == "lop" || value == "1") {
            v.camera_follow_mode = CameraFollowBalanced;
        } else if (value == "locked" || value == "rigid" || value == "2") {
            v.camera_follow_mode = CameraFollowLocked;
        }
    } else if (key == "kb_turn_mode" || key == "kb_turn_smoothness") {
        if (value == "snappy" || value == "fast" || value == "0") {
            v.kb_turn_mode = KbTurnSnappy;
        } else if (value == "balanced" || value == "default" || value == "1") {
            v.kb_turn_mode = KbTurnBalanced;
        } else if (value == "smooth" || value == "cinematic" || value == "2") {
            v.kb_turn_mode = KbTurnSmooth;
        }
    } else if (key == "instant_sprint") {
        v.instant_sprint = i != 0;
    } else if (key == "camera_fov" || key == "fov") {
        if (std::isfinite(f) && f >= 1.0f) {
            v.camera_fov = std::clamp(int(std::lround(f)), Values::CameraFovMin, Values::CameraFovMax);
        }
    } else if (key == "camera_distance" || key == "camera_distance_scale") {
        if (std::isfinite(f) && f > 0.0f) {
            const int pct = (f <= 4.0f) ? int(std::lround(f * 100.0f)) : int(std::lround(f));
            v.camera_distance =
                std::clamp(pct, Values::CameraDistanceMin, Values::CameraDistanceMax);
        }
    } else if (key == "loading_tips_timer") {
        v.loading_tips_timer = i != 0;
    } else if (key == "item_hotkey_use") {
        v.item_hotkey_use = i != 0;
    } else if (key == "lamp_bonfire_mode" || key == "rest_at_lamps") {
        v.lamp_bonfire_mode = i != 0;
    } else if (key == "urn_incense_fix" || key == "incense_urns_fix") {
        v.urn_incense_fix = i != 0;
    } else if (key == "moon_phase_override" || key == "moon_phase" || key == "timezone_override") {
        v.moon_phase_override = ParseMoonPhaseOverride(value);
    } else if (key == "dream_fire_override" || key == "dream_fire" || key == "hunters_dream_fire") {
        v.dream_fire_override = ParseDreamFireOverride(value);
    } else if (key == "dlss_preset") {
        v.dlss_preset = (i == 0 || i == 5 || i == 6 || (i >= 10 && i <= 13)) ? i : 11;
    } else if (key == "dlss_ray_reconstruction" || key == "dlss_rr") {
        v.dlss_ray_reconstruction = (i != 0);
    } else if (key == "dlss_rr_preset") {
        v.dlss_rr_preset = (i == 4 || i == 5 || i == 6) ? i : 0;
    } else if (key == "upscaler_mip_bias" || key == "dlss_mip_offset" || key == "dlss_mip_bias") {
        std::string lower = value;
        for (char& ch : lower) {
            if (ch >= 'A' && ch <= 'Z') ch = char(ch - 'A' + 'a');
        }
        if (lower.empty() || lower == "auto") {
            v.upscaler_mip_bias = Values::UpscalerMipBiasAuto;
        } else {
            v.upscaler_mip_bias = QuantizeUpscalerMipBias(f);
        }
    } else if (key == "texture_quality") {
        v.texture_quality_chosen = true;
        if (value == "very_low" || value == "verylow") {
            v.texture_quality = 3;
        } else if (value == "low") {
            v.texture_quality = 2;
        } else if (value == "medium" || value == "med") {
            v.texture_quality = 1;
        } else if (value == "default" || value == "high" || value == "ultra") {
            v.texture_quality = 0;
        } else {
            v.texture_quality = std::clamp(i, 0, 3);
        }
    } else if (key == "shadow_quality") {
        v.shadow_quality_chosen = true;
        if (value == "off") {
            v.shadow_quality = 0;
        } else if (value == "low") {
            v.shadow_quality = 1;
        } else if (value == "default" || value == "medium" || value == "med") {
            v.shadow_quality = 2;
        } else if (value == "high") {
            v.shadow_quality = 3;
        } else if (value == "ultra") {
            v.shadow_quality = 4;
        } else {
            v.shadow_quality = std::clamp(i, 0, 4);
        }
    } else if (key == "anisotropic") {
        v.anisotropic = (i >= 16) ? 16 : (i >= 8) ? 8 : (i >= 4) ? 4 : 0;
    } else if (key == "audio_mode") {
        std::string lower = value;
        for (char& ch : lower) {
            if (ch >= 'A' && ch <= 'Z') ch = char(ch - 'A' + 'a');
        }
        if (lower == "hrtf" || lower == "headphones" || lower == "binaural" || lower == "3d" ||
            lower == "1") {
            v.audio_mode = AudioHrtf;
        } else if (lower == "surround" || lower == "7.1" || lower == "spatial" || lower == "2") {
            v.audio_mode = AudioSurround;
        } else {
            v.audio_mode = AudioStereo;
        }
    } else if (key == "fps_limit") {
        if (value == "auto" || value == "-1") {
            v.fps_limit_auto = true;
            const int hz = MonitorRefreshHz();
            v.fps_limit = (hz >= 30) ? hz : 0;
        } else {
            v.fps_limit_auto = false;
            v.fps_limit = (i <= 0) ? 0 : std::clamp(i, 15, 5000);
        }
    } else if (key == "background_fps_limit") {
        if (value == "off" || value == "0" || i <= 0) {
            v.background_fps_limit = 0;
        } else {
            v.background_fps_limit = std::clamp(i, 15, 5000);
        }
    } else if (key == "present_mode" || key == "vsync") {
        std::string lower = value;
        for (char& ch : lower) {
            if (ch >= 'A' && ch <= 'Z') {
                ch = static_cast<char>(ch - 'A' + 'a');
            }
        }
        if (lower == "fifo" || lower == "on" || lower == "1") {
            v.vsync_mode = VsyncOn;
            v.vsync_mode_chosen = true;
        } else if (lower == "immediate" || lower == "off" || lower == "2") {
            v.vsync_mode = VsyncOff;
            v.vsync_mode_chosen = true;
        } else if (lower == "mailbox" || lower == "fast" || lower == "auto" || lower == "0") {
            v.vsync_mode = VsyncFast;
            v.vsync_mode_chosen = true;
        }
    } else if (key == "low_latency") {
        if (value == "off" || value == "0" || value == "false") {
            v.low_latency = LowLatencyOff;
        } else if (value == "boost" || value == "on+boost" || value == "on_boost" || value == "2") {
            v.low_latency = LowLatencyBoost;
        } else if (value == "on" || value == "1" || value == "true") {
            v.low_latency = LowLatencyOn;
        }
    } else if (key == "ui_upscale") {
        v.ui_upscale = (value != "0" && value != "false" && value != "off");
    } else if (key == "ui_interp") {
        v.ui_interp = (value != "0" && value != "false" && value != "off");
    } else if (key == "ssao_quality") {
        v.ssao_quality = (value != "0" && value != "false" && value != "off");
    } else if (key == "ao_algo") {
        if (value == "rtao" || value == "rt" || value == "3") {
            v.ao_algo = 3;
        } else if (value == "xegtao" || value == "xegtao_full" || value == "2") {
            v.ao_algo = 2;
        } else {
            // Default & legacy test values (vbao/half/hbao/temporal) map cleanly to VBAO.
            v.ao_algo = 1;
        }
    } else if (key == "dynamic_shadows_enhanced") {
        if (value == "0" || value == "false" || value == "off" || value == "default") {
            v.dynamic_shadows_enhanced = 0;
        } else if (value == "3" || value == "balanced") {
            v.dynamic_shadows_enhanced = 3;
        } else {
            // Backwards-compatible: legacy "1"/"true"/"on" and explicit "2"/"full" -> Enhanced (Full) (2).
            v.dynamic_shadows_enhanced = 2;
        }
    } else if (key == "contact_shadows") {
        v.contact_shadows = (value != "0" && value != "false" && value != "off");
    } else if (key == "ssr_quality") {
        v.ssr_quality = (value != "0" && value != "false" && value != "off");
    } else if (key == "true_black_hdr") {
        v.true_black_hdr = (value != "0" && value != "false" && value != "off");
    } else if (key == "hdr_output") {
        v.hdr_output = (value != "0" && value != "false" && value != "off");
    } else if (key == "hdr_native") {
        v.hdr_native = (value != "0" && value != "false" && value != "off");
    } else if (key == "hdr_peak_nits") {
        if (f > 0.0f) {
            v.hdr_peak_nits = std::clamp(f, 300.0f, 4000.0f);
            v.hdr_peak_chosen = true;
        }
    } else if (key == "hdr_paper_white") {
        if (f > 0.0f) {
            v.hdr_paper_white = std::clamp(f, 80.0f, 500.0f);
            v.hdr_paper_white_chosen = true;
        }
    } else if (key == "hdr_ui_nits") {
        if (f > 0.0f) {
            v.hdr_ui_nits = std::clamp(f, 80.0f, 500.0f);
            v.hdr_ui_nits_chosen = true;
        }
    } else if (key == "hdr_highlight_boost") {
        v.hdr_highlight_boost = std::clamp(f, 0.0f, 1.5f);
    } else if (key == "hdr_color_preserve") {
        v.hdr_color_preserve = std::clamp(f, 0.0f, 1.0f);
    } else if (key == "hdr_debug") {
        v.hdr_debug = (value != "0" && value != "false" && value != "off");
    } else if (key == "pcss_shadows") {
        v.pcss_shadows = (value != "0" && value != "false" && value != "off");
    } else if (key == "ssgi_enabled") {
        v.ssgi_enabled = (value != "0" && value != "false" && value != "off");
    } else if (key == "ssgi_intensity") {
        v.ssgi_intensity = std::clamp(f, 0.0f, 2.0f);
    } else if (key == "volumetric_fog") {
        if (value == "0" || value == "off" || value == "false") {
            v.volumetric_fog = 0;
        } else if (value == "2" || value == "atmospheric" || value == "high") {
            v.volumetric_fog = 2;
        } else if (value == "1" || value == "subtle" || value == "on" || value == "true" ||
                   value == "low") {
            v.volumetric_fog = 1;
        } else {
            v.volumetric_fog = BbSettings::ClampVolumetricFogMode(i);
        }
    } else if (key == "volumetric_fog_intensity") {
        v.volumetric_fog_intensity = std::clamp(f, 0.00f, 3.00f);
    } else if (key == "rt_preset") {
        v.rt_preset_explicit = true;
        if (value == "0" || value == "off" || value == "false") {
            v.rt_preset = BbSettings::Values::RtPresetOff;
        } else if (value == "1" || value == "hybrid_low" || value == "low") {
            v.rt_preset = BbSettings::Values::RtPresetHybridLow;
        } else if (value == "2" || value == "hybrid_medium" || value == "medium" || value == "med") {
            v.rt_preset = BbSettings::Values::RtPresetHybridMedium;
        } else if (value == "3" || value == "hybrid_high" || value == "high") {
            v.rt_preset = BbSettings::Values::RtPresetHybridHigh;
        } else if (value == "4" || value == "path_low" || value == "pt_low") {
            v.rt_preset = BbSettings::Values::RtPresetPathLow;
        } else if (value == "5" || value == "path_medium" || value == "path_med" ||
                   value == "pt_medium" || value == "pt_med") {
            v.rt_preset = BbSettings::Values::RtPresetPathMedium;
        } else if (value == "6" || value == "path_high" || value == "pt_high") {
            v.rt_preset = BbSettings::Values::RtPresetPathHigh;
        } else if (value == "7" || value == "custom") {
            v.rt_preset = BbSettings::Values::RtPresetCustom;
        } else {
            v.rt_preset = BbSettings::ClampRtPreset(i);
        }
    } else if (key == "rt_shadows") {
        if (value == "0" || value == "off" || value == "false") {
            v.rt_shadows = 0;
        } else if (value == "1" || value == "low") {
            v.rt_shadows = 1;
        } else if (value == "2" || value == "medium" || value == "med" || value == "on" ||
                   value == "true") {
            v.rt_shadows = 2;
        } else if (value == "3" || value == "high" || value == "full") {
            v.rt_shadows = 3;
        } else {
            v.rt_shadows = BbSettings::ClampRtShadowsMode(i);
        }
    } else if (key == "rt_reflections") {
        if (value == "0" || value == "off" || value == "false") {
            v.rt_reflections = 0;
        } else if (value == "1" || value == "low") {
            v.rt_reflections = 1;
        } else if (value == "2" || value == "medium" || value == "med" || value == "hybrid" ||
                   value == "on" || value == "true") {
            v.rt_reflections = 2;
        } else if (value == "3" || value == "high" || value == "full") {
            v.rt_reflections = 3;
        } else {
            v.rt_reflections = BbSettings::ClampRtReflectionsMode(i);
        }
    } else if (key == "rt_gi") {
        if (value == "0" || value == "off" || value == "false") {
            v.rt_gi = 0;
        } else if (value == "1" || value == "low") {
            v.rt_gi = 1;
        } else if (value == "2" || value == "medium" || value == "med" || value == "on" ||
                   value == "true") {
            v.rt_gi = 2;
        } else if (value == "3" || value == "high" || value == "full") {
            v.rt_gi = 3;
        } else {
            v.rt_gi = BbSettings::ClampRtGiMode(i);
        }
    } else if (key == "rt_gi_intensity") {
        v.rt_gi_intensity = std::clamp(f, 0.20f, 2.00f);
    } else if (key == "native_postfx") {
        v.native_postfx = (value != "0" && value != "false" && value != "off");
    } else if (key == "fire_heat_haze") {
        v.fire_heat_haze = (value != "0" && value != "false" && value != "off");
    } else if (key == "realistic_fire_flicker") {
        v.realistic_fire_flicker = (value != "0" && value != "false" && value != "off");
    } else if (key == "player_light_intensity") {
        v.player_light_intensity = std::clamp(f, 0.0f, 4.0f);
    } else if (key == "coop_light_intensity") {
        v.coop_light_intensity = std::clamp(f, 0.0f, 4.0f);
    } else if (key == "hand_lantern_intensity") {
        v.hand_lantern_intensity = std::clamp(f, 0.0f, 4.0f);
    } else if (key == "torch_light_intensity") {
        v.torch_light_intensity = std::clamp(f, 0.0f, 4.0f);
    } else if (key == "fire_heat_haze_strength") {
        // Legacy 2D NativePostFX heat-haze strength key (retired in favor of built-in 3D GXFfxdistortion).
    } else if (key == "enhanced_fire") {
        // Removed legacy key (archived).
    } else if (key == "motion_blur_camera" || key == "motion_blur_object") {
        auto parse_mb = [](std::string_view val) -> int {
            if (val == "off" || val == "0" || val == "false") return 0;
            if (val == "low" || val == "1") return 1;
            if (val == "high" || val == "3") return 3;
            return 2; // default
        };
        const int lvl = parse_mb(value);
        if (key == "motion_blur_camera") {
            v.motion_blur_camera = lvl;
        } else {
            v.motion_blur_object = lvl;
        }
        v.motion_blur_split_chosen = true;
        v.effects[2] = (v.motion_blur_camera.load() > 0 || v.motion_blur_object.load() > 0);
    } else if (key == "motion_blur_strength") {
        // Removed legacy key (superseded by independent motion_blur_camera & motion_blur_object, both default).
    } else if (key == "bgm_volume") {
        v.bgm_volume = std::clamp(i, 0, 10);
        v.native_chosen_mask.fetch_or(Values::NativeBgmVolume, std::memory_order_relaxed);
    } else if (key == "se_volume") {
        v.se_volume = std::clamp(i, 0, 10);
        v.native_chosen_mask.fetch_or(Values::NativeSeVolume, std::memory_order_relaxed);
    } else if (key == "voice_volume") {
        v.voice_volume = std::clamp(i, 0, 10);
        v.native_chosen_mask.fetch_or(Values::NativeVoiceVolume, std::memory_order_relaxed);
    } else if (key == "display_hud") {
        v.display_hud = (value != "0" && value != "false" && value != "off");
        v.native_chosen_mask.fetch_or(Values::NativeDisplayHud, std::memory_order_relaxed);
    } else if (key == "blood_expression") {
        // Legacy misnamed key from earlier builds (previously mirrored CSOptionsData +0x08);
        // ignore so first launch adopts the true userdata0010 subtitles / hud_display flags.
    } else if (key == "subtitles") {
        v.subtitles = (value != "0" && value != "false" && value != "off");
        v.native_chosen_mask.fetch_or(Values::NativeSubtitles, std::memory_order_relaxed);
    } else if (key == "game_brightness") {
        v.game_brightness = std::clamp(i, 0, 10);
        v.native_chosen_mask.fetch_or(Values::NativeGameBrightness, std::memory_order_relaxed);
    } else if (key == "camera_speed") {
        v.camera_speed = std::clamp(i, 0, 10);
        v.native_chosen_mask.fetch_or(Values::NativeCameraSpeed, std::memory_order_relaxed);
    } else if (key == "pad_vibration") {
        v.pad_vibration = std::clamp(i, 0, 10);
        v.native_chosen_mask.fetch_or(Values::NativePadVibration, std::memory_order_relaxed);
    } else if (key == "camera_invert_x") {
        v.camera_invert_x = (value == "1" || value == "true" || value == "on" || value == "inverted");
        v.native_chosen_mask.fetch_or(Values::NativeCameraInvertX, std::memory_order_relaxed);
    } else if (key == "camera_invert_y") {
        v.camera_invert_y = (value == "1" || value == "true" || value == "on" || value == "inverted");
        v.native_chosen_mask.fetch_or(Values::NativeCameraInvertY, std::memory_order_relaxed);
    } else if (key == "auto_target") {
        v.auto_target = (value != "0" && value != "false" && value != "off");
        v.native_chosen_mask.fetch_or(Values::NativeAutoTarget, std::memory_order_relaxed);
    } else if (key == "camera_auto_adjust") {
        v.camera_auto_adjust = (value != "0" && value != "false" && value != "off");
        v.native_chosen_mask.fetch_or(Values::NativeCameraAutoAdjust, std::memory_order_relaxed);
    } else if (key == "network_region") {
        v.network_region = (value == "1" || value == "worldwide" || value == "global") ? 1 : 0;
        v.native_chosen_mask.fetch_or(Values::NativeNetworkRegion, std::memory_order_relaxed);
    } else if (key == "player_name_display") {
        v.player_name_display = (value == "0" || value == "character") ? 0 : 1;
        v.native_chosen_mask.fetch_or(Values::NativePlayerNameDisplay, std::memory_order_relaxed);
    } else if (key == "network_password") {
        SetNetworkPassword(value);
        v.native_chosen_mask.fetch_or(Values::NativeNetworkPassword, std::memory_order_relaxed);
    } else if (key == "game_text_language") {
        v.game_text_language = ParseGameLanguageCode(value, GameLanguageCount);
        v.native_chosen_mask.fetch_or(Values::NativeGameTextLanguage, std::memory_order_relaxed);
    } else if (key == "control_type" || key == "button_prompts") {
        if (value == "keyboard" || value == "kbm" || value == "1") {
            v.control_type = ControlKeyboardMouse;
        } else if (value == "gamepad_ps" || value == "playstation" || value == "ps" || value == "gamepad" ||
                   value == "2") {
            v.control_type = ControlGamepadPS;
        } else if (value == "gamepad_xbox" || value == "xbox" || value == "3") {
            v.control_type = ControlGamepadXbox;
        } else {
            v.control_type = ControlAuto;
        }
    } else if (key == "menu_mouse_cursor") {
        if (value == "on" || value == "true" || value == "1") {
            v.menu_mouse_cursor = MenuCursorOn;
        } else if (value == "off" || value == "false" || value == "0" || value == "2") {
            v.menu_mouse_cursor = MenuCursorOff;
        } else {
            v.menu_mouse_cursor = MenuCursorAuto;
        }
    } else if (key == "game_voice_language") {
        v.game_voice_language = ParseGameLanguageCode(value, GameVoiceLanguageCount);
        v.native_chosen_mask.fetch_or(Values::NativeGameVoiceLanguage, std::memory_order_relaxed);
    } else if (key == "launcher_lang") {
        int mapped = -1;
        if (value == "en") mapped = BbMenuI18n::kLangEnUs;
        else if (value == "ru") mapped = BbMenuI18n::kLangRuRu;
        else if (value == "de") mapped = BbMenuI18n::kLangDeDe;
        else if (value == "fr") mapped = BbMenuI18n::kLangFrFr;
        else if (value == "es") mapped = BbMenuI18n::kLangEsEs;
        else if (value == "it") mapped = BbMenuI18n::kLangItIt;
        else if (value == "pt-BR" || value == "pt-br") mapped = BbMenuI18n::kLangPtBr;
        else if (value == "pt-PT" || value == "pt-pt") mapped = BbMenuI18n::kLangPtPt;
        else if (value == "pl") mapped = BbMenuI18n::kLangPlPl;
        else if (value == "tr") mapped = BbMenuI18n::kLangTrTr;
        else if (value == "ja") mapped = BbMenuI18n::kLangJaJp;
        else if (value == "ko") mapped = BbMenuI18n::kLangKoKr;
        else if (value == "zh-CN" || value == "zh-cn") mapped = BbMenuI18n::kLangZhCn;
        else if (value == "zh-TW" || value == "zh-tw") mapped = BbMenuI18n::kLangZhTw;
        v.launcher_game_lang.store(mapped, std::memory_order_relaxed);
    } else if (key == "compass") {
        v.compass = value != "0" && value != "false" && value != "off";
    } else if (key == "compass_position") {
        if (value == "bottom" || value == "1") v.compass_position = CompassBottom;
        else if (value == "reticle" || value == "2") v.compass_position = CompassReticle;
        else v.compass_position = CompassTop;
    } else if (key == "bloodstains") {
        v.bloodstains = value != "0" && value != "false" && value != "off";
    } else if (key == "team_pings") {
        v.team_pings = value != "0" && value != "false" && value != "off";
    } else if (key == "ping_key") {
        int found = -1;
        for (int i = 0; i < PingKeyCount; ++i) {
            if (value == PingKeyNames[i]) {
                found = i;
                break;
            }
        }
        v.ping_key = found >= 0 ? found : std::clamp(std::atoi(value.c_str()), 0, PingKeyCount - 1);
    } else if (key == "free_camera") {
        v.free_camera = value == "1" || value == "true" || value == "on";
    } else if (key == "map_fog") {
        v.map_fog = value != "0" && value != "false" && value != "off";
    } else if (key == "map_3d") {
        if (value == "live" || value == "lit" || value == "2") v.map_3d = Map3dLive;
        else if (value == "prerendered" || value == "solid" || value == "1" || value == "on") v.map_3d = Map3dPrerendered;
        else v.map_3d = Map3dOff;
    } else if (key == "ui_sfx") {
        v.ui_sfx = value != "0" && value != "false" && value != "off";
    } else {
        for (int p = 0; p < PadActionCount; ++p) {
            if (key == kPadDefs[p].ini_key) {
                std::string trimmed = value;
                const auto first = trimmed.find_first_not_of(" \t");
                if (first != std::string::npos) {
                    trimmed = trimmed.substr(first, trimmed.find_last_not_of(" \t") - first + 1);
                } else {
                    trimmed.clear();
                }
                if (trimmed == "None" || trimmed == "none" || trimmed == "Unbound" || trimmed == "Delete") {
                    trimmed.clear();
                }
                {
                    std::scoped_lock lock{pad_mutex};
                    pad_bindings[p] = trimmed;
                }
                return;
            }
        }
        for (int k = 0; k < KeyActionCount; ++k) {
            if (key == kKeyDefs[k].ini_key ||
                (k == KeyDebug && key == "key.debug") ||
                (k == KeyAdditionalDebug && key == "key.additional_debug") ||
                (k == KeyGodMenu && key == "key.god_menu")) {
                std::string trimmed = value;
                const auto first = trimmed.find_first_not_of(" \t");
                if (first != std::string::npos) {
                    trimmed = trimmed.substr(first, trimmed.find_last_not_of(" \t") - first + 1);
                } else {
                    trimmed.clear();
                }
                if (trimmed == "E, Mouse X2" || trimmed == "E") trimmed = "E, Mouse 5";
                else if (trimmed == "Left Shift+Mouse Left, Mouse X1" || trimmed == "Left Shift+Mouse Left")
                    trimmed = "Left Shift+Mouse Left, Mouse 4";
                else if (trimmed == "Tab, R") trimmed = "R, Tab";
                else if (trimmed == "F, Return" || (k == KeyInteractCross && trimmed == "F")) trimmed = "F, Enter";
                else if (trimmed == "3, Up, Wheel Up" || trimmed == "Wheel Up, 3, Up") trimmed = "Wheel Up, 3";
                else if (trimmed == "4, Down, Wheel Down" || trimmed == "Wheel Down, 4, Down") trimmed = "Wheel Down, 4";
                else if (trimmed == "1, Left") trimmed = "1";
                else if (trimmed == "2, Right") trimmed = "2";
                if (trimmed == "None" || trimmed == "none" || trimmed == "Unbound" || trimmed == "Delete") {
                    trimmed.clear();
                }
                {
                    std::scoped_lock lock{key_mutex};
                    key_bindings[k] = trimmed;
                }
                return;
            }
        }
        for (int e = 0; e < EffectCount; ++e) {
            if (key == Effects[e].key) {
                v.effects[e] = i != 0;
                if (e == 2 && !v.motion_blur_split_chosen.load()) {
                    if (i == 0) {
                        v.motion_blur_camera = 0;
                        v.motion_blur_object = 0;
                    }
                }
            }
        }
    }
}

} // namespace

const KeyActionDef& GetKeyActionDef(int action) {
    return kKeyDefs[std::clamp(action, 0, KeyActionCount - 1)];
}

std::string GetKeyBinding(int action) {
    std::scoped_lock lock{key_mutex};
    return key_bindings[std::clamp(action, 0, KeyActionCount - 1)];
}

void SetKeyBinding(int action, const std::string& value) {
    const int idx = std::clamp(action, 0, KeyActionCount - 1);
    std::scoped_lock lock{key_mutex};
    if (value == "None" || value == "none" || value == "Unbound" || value == "Delete") {
        key_bindings[idx].clear();
    } else {
        key_bindings[idx] = value;
    }
}

std::string FormatKeyBindingForLang(const std::string& raw, int lang_idx) {
    auto trim = [](std::string s) {
        const auto a = s.find_first_not_of(" \t");
        if (a == std::string::npos) return std::string{};
        return s.substr(a, s.find_last_not_of(" \t") - a + 1);
    };
    auto pretty_token = [lang_idx](const std::string& tok) -> std::string {
        if (tok == "Return") return "Enter";
        if (tok == "Mouse X1") return BbMenuI18n::Translate("Mouse 4", nullptr, lang_idx);
        if (tok == "Mouse X2") return BbMenuI18n::Translate("Mouse 5", nullptr, lang_idx);
        return BbMenuI18n::Translate(tok.c_str(), nullptr, lang_idx);
    };
    std::string out;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        const std::size_t comma = raw.find(',', pos);
        std::string alt = trim(raw.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
        pos = comma == std::string::npos ? raw.size() : comma + 1;
        if (alt.empty() || alt == "None" || alt == "none" || alt == "Unbound") continue;
        std::string chord_out;
        std::size_t p2 = 0;
        while (p2 < alt.size()) {
            const std::size_t plus = alt.find('+', p2);
            // Handle "Keypad +" where '+' is the last character
            std::string tok;
            if (plus != std::string::npos && plus + 1 < alt.size()) {
                tok = trim(alt.substr(p2, plus - p2));
                p2 = plus + 1;
            } else {
                tok = trim(alt.substr(p2));
                p2 = alt.size();
            }
            if (tok.empty()) continue;
            if (!chord_out.empty()) chord_out += " + ";
            chord_out += pretty_token(tok);
        }
        if (chord_out.empty()) continue;
        if (!out.empty()) out += " / ";
        out += chord_out;
    }
    if (out.empty()) {
        return BbMenuI18n::Translate("None", nullptr, lang_idx);
    }
    return out;
}

std::string FormatKeyBinding(const std::string& raw, bool russian) {
    return FormatKeyBindingForLang(raw, russian ? BbMenuI18n::kLangRuRu : BbMenuI18n::kLangEnUs);
}

void ResetKeyBindingsToDefault() {
    {
        std::scoped_lock lock{key_mutex};
        for (int i = 0; i < KeyActionCount; ++i) {
            key_bindings[i] = kKeyDefs[i].default_val;
        }
    }
    auto& v = Get();
    v.mouse_look = true;
    v.mouse_invert_y = false;
    v.mouse_sensitivity = 1.0f;
}

const PadActionDef& GetPadActionDef(int action) {
    return kPadDefs[std::clamp(action, 0, PadActionCount - 1)];
}

std::string GetPadBinding(int action) {
    std::scoped_lock lock{pad_mutex};
    return pad_bindings[std::clamp(action, 0, PadActionCount - 1)];
}

void SetPadBinding(int action, const std::string& value) {
    const int idx = std::clamp(action, 0, PadActionCount - 1);
    std::scoped_lock lock{pad_mutex};
    if (value == "None" || value == "none" || value == "Unbound" || value == "Delete") {
        pad_bindings[idx].clear();
    } else {
        pad_bindings[idx] = value;
    }
}

std::string FormatPadBindingForLang(const std::string& raw, bool playstation_style, int lang_idx) {
    auto trim = [](std::string s) {
        const auto a = s.find_first_not_of(" \t");
        if (a == std::string::npos) return std::string{};
        return s.substr(a, s.find_last_not_of(" \t") - a + 1);
    };
    auto lower = [](std::string s) {
        for (char& c : s) {
            if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
        }
        return s;
    };
    auto pretty_pad = [&](const std::string& tok) -> std::string {
        const std::string t = lower(tok);
        if (t == "a" || t == "south")
            return playstation_style ? BbMenuI18n::Translate("Cross", "Крест", lang_idx) : "A";
        if (t == "b" || t == "east")
            return playstation_style ? BbMenuI18n::Translate("Circle", "Круг", lang_idx) : "B";
        if (t == "x" || t == "west")
            return playstation_style ? BbMenuI18n::Translate("Square", "Квадрат", lang_idx) : "X";
        if (t == "y" || t == "north")
            return playstation_style ? BbMenuI18n::Translate("Triangle", "Треугольник", lang_idx) : "Y";
        if (t == "leftshoulder") return playstation_style ? "L1" : "LB";
        if (t == "rightshoulder") return playstation_style ? "R1" : "RB";
        if (t == "lefttrigger") return playstation_style ? "L2" : "LT";
        if (t == "righttrigger") return playstation_style ? "R2" : "RT";
        if (t == "leftstick") return playstation_style ? "L3" : "LS";
        if (t == "rightstick") return playstation_style ? "R3" : "RS";
        if (t == "start") return playstation_style ? "Options" : "Menu";
        if (t == "back") return playstation_style ? "Share / Back" : "View";
        if (t == "touchpad") return BbMenuI18n::Translate("Touchpad", "Тачпад", lang_idx);
        if (t == "dpup") return BbMenuI18n::Translate("D-Pad Up", "Крест. вверх", lang_idx);
        if (t == "dpdown") return BbMenuI18n::Translate("D-Pad Down", "Крест. вниз", lang_idx);
        if (t == "dpleft") return BbMenuI18n::Translate("D-Pad Left", "Крест. влево", lang_idx);
        if (t == "dpright") return BbMenuI18n::Translate("D-Pad Right", "Крест. вправо", lang_idx);
        if (t == "misc1") return playstation_style ? "Mic / Share" : "Share";
        if (t == "paddle1" || t == "rightpaddle1") return "Paddle 1";
        if (t == "paddle2" || t == "leftpaddle1") return "Paddle 2";
        if (t == "paddle3" || t == "rightpaddle2") return "Paddle 3";
        if (t == "paddle4" || t == "leftpaddle2") return "Paddle 4";
        return tok;
    };
    std::string out;
    std::size_t pos = 0;
    while (pos < raw.size()) {
        const std::size_t comma = raw.find(',', pos);
        std::string item = trim(raw.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
        pos = comma == std::string::npos ? raw.size() : comma + 1;
        if (item.empty() || item == "None" || item == "none" || item == "Unbound") continue;
        if (!out.empty()) out += " / ";
        out += pretty_pad(item);
    }
    if (out.empty()) {
        return BbMenuI18n::Translate("None", "Нет", lang_idx);
    }
    return out;
}

std::string FormatPadBinding(const std::string& raw, bool playstation_style, bool russian) {
    return FormatPadBindingForLang(raw, playstation_style,
                                   russian ? BbMenuI18n::kLangRuRu : BbMenuI18n::kLangEnUs);
}

void ResetPadBindingsToDefault() {
    std::scoped_lock lock{pad_mutex};
    for (int i = 0; i < PadActionCount; ++i) {
        pad_bindings[i] = kPadDefs[i].default_val;
    }
}

const char* ControlTypeName(int mode) {
    static constexpr const char* names[ControlTypeCount] = {"auto", "keyboard", "gamepad_ps", "gamepad_xbox"};
    return names[std::clamp(mode, 0, ControlTypeCount - 1)];
}

const char* ButtonPromptsName(int mode) {
    static constexpr const char* names[ControlTypeCount] = {"auto", "keyboard", "playstation", "xbox"};
    return names[std::clamp(mode, 0, ControlTypeCount - 1)];
}

const char* MenuMouseCursorName(int mode) {
    static constexpr const char* names[MenuCursorCount] = {"auto", "on", "off"};
    return names[std::clamp(mode, 0, MenuCursorCount - 1)];
}

std::string GetNetworkPassword() {
    std::scoped_lock lock{net_pw_mutex};
    return network_password_str;
}

void SetNetworkPassword(const std::string& password) {
    std::string trimmed = password;
    const auto first = trimmed.find_first_not_of(" \t\r\n");
    if (first != std::string::npos) {
        trimmed = trimmed.substr(first, trimmed.find_last_not_of(" \t\r\n") - first + 1);
    } else {
        trimmed.clear();
    }
    // Truncate cleanly at <= 8 UTF-8 code points so it fits CSOptionsData::password[9].
    std::size_t bytes = 0;
    int chars = 0;
    while (bytes < trimmed.size() && chars < 8) {
        const unsigned char c = static_cast<unsigned char>(trimmed[bytes]);
        const std::size_t step = (c < 0x80) ? 1 : ((c & 0xe0) == 0xc0) ? 2 : ((c & 0xf0) == 0xe0) ? 3 : 4;
        if (bytes + step > trimmed.size()) break;
        bytes += step;
        ++chars;
    }
    trimmed.resize(bytes);
    std::scoped_lock lock{net_pw_mutex};
    network_password_str = std::move(trimmed);
}

std::string GetFlyHotkey() {
    std::scoped_lock lock{fly_hotkey_mutex};
    return fly_hotkey_str;
}

void SetFlyHotkey(const std::string& value) {
    std::string trimmed = value;
    const auto first = trimmed.find_first_not_of(" \t\r\n");
    if (first != std::string::npos) {
        trimmed = trimmed.substr(first, trimmed.find_last_not_of(" \t\r\n") - first + 1);
    } else {
        trimmed.clear();
    }
    if (trimmed == "None" || trimmed == "none" || trimmed == "Off" || trimmed == "off" ||
        trimmed == "Unbound" || trimmed == "Delete") {
        trimmed.clear();
    }
    std::scoped_lock lock{fly_hotkey_mutex};
    fly_hotkey_str = std::move(trimmed);
}

uint32_t ParseSavedCheatToggles(std::string_view value) noexcept {
    constexpr std::pair<std::string_view, uint32_t> kMap[] = {
        {"god_mode", CheatToggleBit::GodMode},
        {"no_damage", CheatToggleBit::NoDamage},
        {"no_hit", CheatToggleBit::NoHit},
        {"inf_stamina", CheatToggleBit::InfStamina},
        {"inf_consumables", CheatToggleBit::InfConsumables},
        {"one_shot_kill", CheatToggleBit::OneShotKill},
        {"freeze_echoes", CheatToggleBit::FreezeEchoes},
        {"stealth", CheatToggleBit::Stealth},
        {"freeze_ai", CheatToggleBit::FreezeAi},
        {"no_enemy_attack", CheatToggleBit::NoEnemyAttack},
        {"unlock_all_lamps", CheatToggleBit::UnlockAllLamps},
    };
    uint32_t mask = 0u;
    std::size_t pos = 0u;
    while (pos < value.size()) {
        std::size_t comma = value.find(',', pos);
        if (comma == std::string_view::npos) {
            comma = value.size();
        }
        std::string_view tok = value.substr(pos, comma - pos);
        pos = comma + 1u;
        while (!tok.empty() && (tok.front() == ' ' || tok.front() == '\t' || tok.front() == '\r' ||
                                tok.front() == '\n')) {
            tok.remove_prefix(1u);
        }
        while (!tok.empty() && (tok.back() == ' ' || tok.back() == '\t' || tok.back() == '\r' ||
                                tok.back() == '\n')) {
            tok.remove_suffix(1u);
        }
        if (tok.empty() || tok == "None" || tok == "none" || tok == "Off" || tok == "off" ||
            tok == "0") {
            continue;
        }
        for (const auto& [name, bit] : kMap) {
            if (tok == name) {
                mask |= bit;
                break;
            }
        }
    }
    return mask & CheatToggleBit::AllSafeMask;
}

std::string FormatSavedCheatToggles(uint32_t mask) {
    constexpr std::pair<const char*, uint32_t> kMap[] = {
        {"god_mode", CheatToggleBit::GodMode},
        {"no_damage", CheatToggleBit::NoDamage},
        {"no_hit", CheatToggleBit::NoHit},
        {"inf_stamina", CheatToggleBit::InfStamina},
        {"inf_consumables", CheatToggleBit::InfConsumables},
        {"one_shot_kill", CheatToggleBit::OneShotKill},
        {"freeze_echoes", CheatToggleBit::FreezeEchoes},
        {"stealth", CheatToggleBit::Stealth},
        {"freeze_ai", CheatToggleBit::FreezeAi},
        {"no_enemy_attack", CheatToggleBit::NoEnemyAttack},
        {"unlock_all_lamps", CheatToggleBit::UnlockAllLamps},
    };
    mask &= CheatToggleBit::AllSafeMask;
    if (mask == 0u) {
        return "None";
    }
    std::string out;
    for (const auto& [name, bit] : kMap) {
        if ((mask & bit) != 0u) {
            if (!out.empty()) {
                out.push_back(',');
            }
            out += name;
        }
    }
    return out.empty() ? std::string("None") : out;
}

const char* GameLanguageCode(int index) {
    if (index < 0 || index >= GameLanguageCount) {
        return "auto";
    }
    return kGameLanguages[index];
}

int ParseGameLanguageCode(const std::string& code, int max_count) {
    if (code.empty() || code == "auto" || code == "-1") {
        return -1;
    }
    const int limit = std::clamp(max_count, 0, GameLanguageCount);
    for (int idx = 0; idx < limit; ++idx) {
        if (code == kGameLanguages[idx]) {
            return idx;
        }
    }
    char* end = nullptr;
    const long numeric = std::strtol(code.c_str(), &end, 10);
    if (end && *end == '\0' && numeric >= 0 && numeric < limit) {
        return int(numeric);
    }
    return -1;
}

int GameLanguageToOrbis(int index) noexcept {
    // Inverse of eboot.bin 0x4736630 (SceSystemServiceParamLang 0..20 -> GAME_LANGUAGES 0..20).
    static constexpr int kToOrbis[GameLanguageCount] = {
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
    if (index < 0 || index >= GameLanguageCount) {
        return 1; // English (US) default
    }
    return kToOrbis[index];
}

int OrbisToGameLanguage(int orbis_lang) noexcept {
    // Exact copy of eboot.bin 0x4736630 (SceSystemServiceParamLang 0..20 -> GAME_LANGUAGES 0..20).
    static constexpr int kFromOrbis[21] = {
        0,  // 0: Japanese
        8,  // 1: English (US)
        2,  // 2: French
        5,  // 3: Spanish (ES)
        4,  // 4: German
        3,  // 5: Italian
        9,  // 6: Dutch
        17, // 7: Portuguese (PT)
        11, // 8: Russian
        19, // 9: Korean
        18, // 10: Traditional Chinese
        20, // 11: Simplified Chinese
        14, // 12: Finnish
        15, // 13: Swedish
        12, // 14: Danish
        13, // 15: Norwegian
        10, // 16: Polish
        7,  // 17: Portuguese (BR)
        1,  // 18: English (UK)
        16, // 19: Turkish
        6,  // 20: Spanish (LA)
    };
    if (orbis_lang < 0 || orbis_lang >= 21) {
        return 8; // English (US)
    }
    return kFromOrbis[orbis_lang];
}

namespace {
struct Group {
    const char* key;
    double ratio;
    std::array<OutputSize, 12> sizes;
    int count;
};
constexpr Group Groups[AspectCount] = {
    {"auto", 0.0, {}, 0},
    {"4:3", 4.0 / 3.0,
     {{{640, 480}, {800, 600}, {1024, 768}, {1280, 960}, {1440, 1080}, {1600, 1200}, {1920, 1440}, {2048, 1536},
       {2880, 2160}}}, 9},
    {"16:10", 16.0 / 10.0,
     {{{640, 400}, {960, 600}, {1280, 800}, {1440, 900}, {1680, 1050}, {1920, 1200}, {2560, 1600}, {2880, 1800},
       {3840, 2400}}}, 9},
    {"16:9", 16.0 / 9.0,
     {{{640, 360}, {854, 480}, {960, 540}, {1280, 720}, {1366, 768}, {1600, 900}, {1920, 1080}, {2560, 1440},
       {3200, 1800}, {3840, 2160}, {5120, 2880}}}, 11},
    // 2560x1080 and 5120x2160 are 64:27, 3440x1440 43:18, 3840x1600 12:5: each output's own
    // ratio is the camera's.
    {"21:9", 64.0 / 27.0,
     {{{860, 360}, {1280, 540}, {1720, 720}, {2560, 1080}, {3440, 1440}, {3840, 1600}, {5120, 2160}}}, 7},
    {"32:9", 32.0 / 9.0, {{{1280, 360}, {1920, 540}, {2560, 720}, {3840, 1080}, {5120, 1440}, {7680, 2160}}}, 6},
};
std::atomic<std::uint32_t> monitor{0}; // PackSize, 0 until known
std::atomic<int> monitor_refresh_hz{0};
} // namespace

int OutputList::IndexOf(OutputSize size) const {
    for (int i = 0; i < count; ++i) {
        if (sizes[i] == size) return i;
    }
    return -1;
}

const char* AspectKey(int aspect) {
    return Groups[std::clamp(aspect, 0, AspectCount - 1)].key;
}

const char* PresentModeKey(int vsync_mode) {
    switch (vsync_mode) {
    case VsyncOn:
        return "Fifo";
    case VsyncOff:
        return "Immediate";
    default:
        return "Mailbox";
    }
}

const char* LowLatencyModeKey(int mode) {
    switch (mode) {
    case LowLatencyOff:
        return "off";
    case LowLatencyBoost:
        return "boost";
    default:
        return "on";
    }
}

OutputSize Monitor() {
    return UnpackSize(monitor.load(std::memory_order_relaxed));
}

int MonitorRefreshHz() {
    return monitor_refresh_hz.load(std::memory_order_relaxed);
}

int ResolvedAspect(int aspect) {
    if (aspect > AspectAuto && aspect < AspectCount) return aspect;
    const OutputSize m = Monitor();
    if (m.width <= 0 || m.height <= 0) return Aspect16x9;
    const double ratio = double(m.width) / m.height;
    int best = Aspect16x9;
    for (int a = AspectAuto + 1; a < AspectCount; ++a) {
        if (std::abs(std::log(ratio / Groups[a].ratio)) < std::abs(std::log(ratio / Groups[best].ratio))) {
            best = a;
        }
    }
    return best;
}

OutputList Outputs(int aspect) {
    const Group& g = Groups[ResolvedAspect(aspect)];
    OutputList list;
    for (int i = 0; i < g.count; ++i) list.sizes[list.count++] = g.sizes[i];
    // Auto: the monitor's own size too (another ratio than its group's sizes, 1366x768, ...).
    const OutputSize m = Monitor();
    if (aspect == AspectAuto && m.width >= 640 && m.height >= 360 && m.width <= 7680 &&
        m.height <= 4320 && list.IndexOf(m) < 0) {
        int at = 0;
        while (at < list.count && (list.sizes[at].height < m.height ||
                                   (list.sizes[at].height == m.height && list.sizes[at].width < m.width))) {
            ++at;
        }
        for (int i = list.count; i > at; --i) list.sizes[i] = list.sizes[i - 1];
        list.sizes[at] = m;
        ++list.count;
    }
    return list;
}

OutputSize NearestOutput(int aspect, OutputSize size) {
    const OutputList list = Outputs(aspect);
    if (list.IndexOf(size) >= 0) return size;
    OutputSize best = list.sizes[0];
    for (const OutputSize& s : list) {
        if (std::abs(s.height - size.height) < std::abs(best.height - size.height)) best = s;
    }
    return best;
}

OutputSize CurrentOutput() {
    const auto& v = Get();
    return NearestOutput(v.aspect.load(std::memory_order_relaxed),
                         UnpackSize(v.output_res.load(std::memory_order_relaxed)));
}

std::string SizeText(OutputSize size) {
    return std::to_string(size.width) + "x" + std::to_string(size.height);
}

void SetMonitor(int width, int height, int refresh_hz) {
    auto& v = Get();
    if (refresh_hz >= 30 && refresh_hz <= 1000 &&
        refresh_hz != monitor_refresh_hz.load(std::memory_order_relaxed)) {
        monitor_refresh_hz.store(refresh_hz, std::memory_order_relaxed);
        if (v.fps_limit_auto.load(std::memory_order_relaxed) &&
            v.fps_limit.load(std::memory_order_relaxed) != refresh_hz) {
            v.fps_limit = refresh_hz;
            BbFrameRate::SetLimit(refresh_hz);
            std::printf("FPS Limit: %d Hz (auto from monitor)\n", refresh_hz);
        }
    }
    const OutputSize m{width, height};
    if (width <= 0 || height <= 0 || m == Monitor()) return;
    monitor.store(PackSize(m), std::memory_order_relaxed);
    if (v.output_res_auto.load(std::memory_order_relaxed)) {
        const OutputSize target =
            (FixedRenderSession() && v.startup_output.width > 0 && v.startup_output.height > 0)
                ? v.startup_output
                : m;
        if (v.output_res.load() != PackSize(target)) {
            std::printf("Output: %dx%d for the monitor (output_res=auto)\n", target.width,
                        target.height);
            v.output_res = PackSize(target);
        }
        return;
    }
    // Auto aspect ratio follows the monitor's aspect group.
    const OutputSize fitted = CurrentOutput();
    if (v.aspect == AspectAuto && PackSize(fitted) != v.output_res.load()) {
        std::printf("Output: %s for the monitor (%dx%d, aspect ratio auto)\n", SizeText(fitted).c_str(),
                    width, height);
        v.output_res = PackSize(fitted);
        Save();
    }
}

Values& Get() {
    static Values values;
    return values;
}

const char* MenuText(const char* english, const char*) {
    return english;
}

MenuLanguage GameLanguage() {
    if (BbMenuI18n::LoadedLangGeneration() > 0) {
        return BbMenuI18n::ActiveGameLang() == BbMenuI18n::kLangRuRu
                   ? MenuLanguage::Russian
                   : MenuLanguage::English;
    }
    if (const char* env = std::getenv("BB_LANGUAGE")) {
        if (std::atoi(env) == 8) return MenuLanguage::Russian;
    }
    const int idx = Get().game_text_language.load();
    if (idx >= 0) {
        const char* code = GameLanguageCode(idx);
        if (code && std::strncmp(code, "ru", 2) == 0) return MenuLanguage::Russian;
    }
    return Get().menu_language.load();
}

void Load() {
    auto& v = Get();
    for (int e = 0; e < EffectCount; ++e) {
        v.effects[e] = Effects[e].default_on;
    }
    v.menu_language = MenuLanguage::English;
    v.object_motion = true;
    v.object_motion_chosen = false;
    v.rt_preset = Values::RtPresetOff;
    v.rt_preset_explicit = false;
    SetFlyHotkey("");
    if (FILE* file = std::fopen(Path(), "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), file)) {
            std::string text{line};
            text.erase(text.find_last_not_of(" \t\r\n") + 1);
            const auto eq = text.find('=');
            if (text.empty() || text[0] == '#' || eq == std::string::npos) {
                continue;
            }
            Set(v, text.substr(0, eq), text.substr(eq + 1));
        }
        std::fclose(file);
        last_known_ini_mtime_ns.store(CurrentIniMtimeNs(Path()), std::memory_order_relaxed);
        std::printf("Settings: %s\n", BbSysInfo::RedactHomePath(Path()).c_str());
    }
    // Environment overrides (scripts, A/B tests).
    if (const char* env = std::getenv("BB_UPSCALER")) {
        v.upscaler = UpscalerOff;
        for (int u = 0; u < UpscalerCount; ++u) {
            if (std::strcmp(env, UpscalerName(u)) == 0) v.upscaler = u;
        }
    }
    const std::pair<const char*, const char*> env_keys[] = {
        {"BB_FSR_SHARPNESS", "sharpness"},        {"BB_JITTER", "jitter"},
        {"BB_REACTIVE", "reactive"},              {"BB_REACTIVE_SCALE", "reactive_scale"},
        {"BB_REACTIVE_THRESHOLD", "reactive_threshold"}, {"BB_REACTIVE_MAX", "reactive_max"},
        {"BB_UPSCALE_PRESET", "preset"},            {"BB_OBJECT_MOTION", "object_motion"},
        {"BB_FRAME_GEN", "frame_generation"},       {"BB_UI_UPSCALE", "ui_upscale"},
        {"BB_UI_INTERP", "ui_interp"},
        {"BB_DISTANT_CHARACTERS", "distant_characters_smooth"},
        {"BB_SSAO_QUALITY", "ssao_quality"},        {"BB_AO_ALGO", "ao_algo"},
        {"BB_CONTACT_SHADOWS", "contact_shadows"},
        {"BB_DYNAMIC_SHADOWS_ENHANCED", "dynamic_shadows_enhanced"},
        {"BB_SSR_QUALITY", "ssr_quality"},          {"BB_TRUE_BLACK_HDR", "true_black_hdr"},
        {"BB_HDR_OUTPUT", "hdr_output"},            {"BB_HDR_NATIVE", "hdr_native"},
        {"BB_HDR_PEAK_NITS", "hdr_peak_nits"},      {"BB_HDR_PAPER_WHITE", "hdr_paper_white"},
        {"BB_HDR_UI_NITS", "hdr_ui_nits"},
        {"BB_HDR_HIGHLIGHT_BOOST", "hdr_highlight_boost"},
        {"BB_HDR_COLOR_PRESERVE", "hdr_color_preserve"},
        {"BB_HDR_DEBUG", "hdr_debug"},
        {"BB_PCSS_SHADOWS", "pcss_shadows"},
        {"BB_SSGI", "ssgi_enabled"},                {"BB_VOLUMETRIC_FOG", "volumetric_fog"},
        {"BB_RT_PRESET", "rt_preset"},
        {"BB_RT_SHADOWS", "rt_shadows"},
        {"BB_RT_REFLECTIONS", "rt_reflections"},
        {"BB_RT_GI", "rt_gi"},
        {"BB_RT_GI_INTENSITY", "rt_gi_intensity"},
        {"BB_NATIVE_POSTFX", "native_postfx"},
        {"BB_FIRE_HEAT_HAZE", "fire_heat_haze"},
        {"BB_REALISTIC_FIRE_FLICKER", "realistic_fire_flicker"},
        {"BB_PLAYER_LIGHT_INTENSITY", "player_light_intensity"},
        {"BB_COOP_LIGHT_INTENSITY", "coop_light_intensity"},
        {"BB_HAND_LANTERN_INTENSITY", "hand_lantern_intensity"},
        {"BB_TORCH_LIGHT_INTENSITY", "torch_light_intensity"},
        {"BB_MOTION_BLUR_CAMERA", "motion_blur_camera"},
        {"BB_MOTION_BLUR_OBJECT", "motion_blur_object"}, {"BB_CAMERA_FOLLOW", "camera_follow_mode"},
        {"BB_KB_TURN_MODE", "kb_turn_mode"},             {"BB_INSTANT_SPRINT", "instant_sprint"},
        {"BB_CAMERA_FOV", "camera_fov"},                 {"BB_CAMERA_DISTANCE", "camera_distance"},
        {"BB_LAMP_BONFIRE", "lamp_bonfire_mode"},
        {"BB_URN_INCENSE_FIX", "urn_incense_fix"},
        {"BB_MOON_PHASE", "moon_phase_override"},
        {"BB_DREAM_FIRE", "dream_fire_override"},
        {"BB_TEXTURE_QUALITY", "texture_quality"},       {"BB_SHADOW_QUALITY", "shadow_quality"},
        {"BB_LOW_LATENCY", "low_latency"},
        {"BB_UPSCALER_MIP_BIAS", "upscaler_mip_bias"},
        {"BB_DLSS_MIP_OFFSET", "upscaler_mip_bias"},
        {"BB_DLSS_RR", "dlss_ray_reconstruction"},
        {"BB_DLSS_RR_PRESET", "dlss_rr_preset"},
        {"BB_AUDIO_MODE", "audio_mode"},
    };
    // Native Vulkan 1.3 PostFX is the default base renderer across all profiles (1:1 visual parity
    // with Yebis2, faster & cleaner on GPU). Legacy Yebis2 remains available via BB_NATIVE_POSTFX=0
    // or the hidden Developer A/B Debug section in the overlay.
    v.native_postfx = true;
    for (const auto& [env, key] : env_keys) {
        if (const char* value = std::getenv(env)) {
            Set(v, key, value);
        }
    }
    if (!v.rt_preset_explicit.load(std::memory_order_relaxed)) {
        const bool any_rt_legacy =
            (v.rt_shadows.load(std::memory_order_relaxed) > 0) ||
            (v.rt_reflections.load(std::memory_order_relaxed) > 0) ||
            (v.rt_gi.load(std::memory_order_relaxed) > 0) ||
            (v.effects[3].load(std::memory_order_relaxed) &&
             v.ssao_quality.load(std::memory_order_relaxed) &&
             v.ao_algo.load(std::memory_order_relaxed) == 3);
        if (any_rt_legacy) {
            v.rt_preset.store(Values::RtPresetCustom, std::memory_order_relaxed);
        }
    }
    {
        const auto env_nonempty = [](const char* k) {
            const char* e = std::getenv(k);
            return e && e[0] != '\0';
        };
        if (!env_nonempty("BB_RT_PRESET")) {
            const bool rt_env_override =
                (env_nonempty("BB_RT_SHADOWS") &&
                 v.rt_shadows.load(std::memory_order_relaxed) > 0) ||
                (env_nonempty("BB_RT_REFLECTIONS") &&
                 v.rt_reflections.load(std::memory_order_relaxed) > 0) ||
                (env_nonempty("BB_RT_GI") && v.rt_gi.load(std::memory_order_relaxed) > 0) ||
                (env_nonempty("BB_AO_ALGO") && v.ao_algo.load(std::memory_order_relaxed) == 3);
            if (rt_env_override &&
                v.rt_preset.load(std::memory_order_relaxed) == Values::RtPresetOff) {
                v.rt_preset.store(Values::RtPresetCustom, std::memory_order_relaxed);
            }
        }
    }
    const char* om_env = std::getenv("BB_OBJECT_MOTION");
    const bool has_om_env = (om_env && om_env[0] != '\0');
    if (!has_om_env && !v.object_motion_chosen.load(std::memory_order_relaxed)) {
        // One-time migration from pre-v1.3.8 bbport.ini where Save() wrote legacy default
        // `object_motion=0` for users who never explicitly disabled Character Motion Vectors.
        v.object_motion = true;
    }
    if (const char* env = std::getenv("BB_ANISO")) {
        Set(v, "anisotropic", env);
    }
    if (const char* env = std::getenv("BB_FPS_LIMIT")) {
        if (std::strcmp(env, "auto") == 0) {
            Set(v, "fps_limit", "auto");
        } else if (std::atoi(env) > 0) {
            Set(v, "fps_limit", env);
        }
    }
    if (const char* env = std::getenv("BB_BG_FPS_LIMIT")) {
        if (env[0] != '\0') {
            Set(v, "background_fps_limit", env);
        }
    }
    if (!v.vsync_mode_chosen.load()) {
        if (const char* env = std::getenv("BB_PRESENT_MODE")) {
            if (env[0] != '\0') {
                Set(v, "present_mode", env);
            }
        }
    }
    if (const char* env = std::getenv("BB_WINDOW_MODE")) {
        if (env[0] != '\0') {
            Set(v, "window_mode", env);
        }
    } else if (const char* env = std::getenv("BB_FULLSCREEN")) {
        if (std::strcmp(env, "0") == 0 || std::strcmp(env, "false") == 0 || std::strcmp(env, "windowed") == 0) {
            v.window_mode = WindowModeWindowed;
        } else if (std::strcmp(env, "borderless") == 0 || std::strcmp(env, "borderless_windowed") == 0 ||
                   std::strcmp(env, "2") == 0) {
            v.window_mode = WindowModeBorderless;
        } else if (std::strcmp(env, "fullscreen") == 0 && !v.window_mode_chosen.load()) {
            v.window_mode = WindowModeFullscreen;
        }
    }
    if (!v.aa_mode_chosen.load()) {
        if (v.upscaler.load() == UpscalerTaa) {
            v.aa_mode = AaTaa;
            v.upscaler = UpscalerOff;
        } else if (v.upscaler.load() == UpscalerOff) {
            v.aa_mode = AaFxaa;
            v.effects[4] = true;
        } else {
            v.aa_mode = AaOff;
        }
    } else {
        if (v.upscaler.load() == UpscalerTaa) {
            v.upscaler = UpscalerOff;
        }
        v.effects[4] = (v.aa_mode.load() == AaFxaa);
    }
    BbFrameRate::SetLimit(v.fps_limit.load());
    BbFrameRate::SetBackgroundLimit(v.background_fps_limit.load());
    v.startup_preset = v.preset;
    v.startup_upscaler = v.upscaler;
    for (int e = 0; e < EffectCount; ++e) {
        v.startup_effects[e] = v.effects[e];
    }
    v.startup_model_lod = v.model_lod;
    if (FixedRenderSession()) {
        int w = 0, h = 0;
        const char* output = std::getenv("BB_OUTPUT_RES");
        if (output && std::sscanf(output, "%dx%d", &w, &h) == 2) v.startup_output = {w, h};
    }
    if (v.output_res_auto.load()) {
        int mw = 0, mh = 0;
        const char* mon = std::getenv("BB_OUTPUT_RES");
        if (!mon || !mon[0]) mon = std::getenv("BB_MONITOR_SIZE");
        if (mon && std::sscanf(mon, "%dx%d", &mw, &mh) == 2 && mw >= 320 && mh >= 200 &&
            mw <= 16384 && mh <= 16384) {
            v.output_res = PackSize({mw, mh});
        }
    }
    v.startup_live_resolution = v.live_resolution;
}

void ConfigureUpscalerSupport(bool fsr4, bool fsr411) {
    auto& v = Get();
    v.fsr4_supported = fsr4;
    v.fsr411_supported = fsr4 && fsr411;
    const int requested = v.upscaler;
    if (requested == UpscalerFsr411 && !v.fsr411_supported) {
        if (v.fsr4_supported) {
            v.fsr4_problem = "FSR 4.1.1 assets/GPU unavailable; using bundled FSR 4";
            std::printf("Upscaler: FSR 4.1.1 assets/GPU unavailable; using bundled FSR 4 before the first frame\n");
            v.upscaler = UpscalerFsr4;
        } else {
            v.fsr4_problem = "GPU does not support the selected FSR 4 shaders; using FSR 3.1";
            std::printf("Upscaler: %s unsupported on this GPU; falling back to FSR 3.1 before the first frame\n",
                        UpscalerName(requested));
            v.upscaler = UpscalerFsr3;
        }
    } else if (requested == UpscalerFsr4 && !v.fsr4_supported) {
        v.fsr4_problem =
            "GPU lacks hardware INT8 dot4 acceleration for FSR 4; using FSR 3.1";
        std::printf("Upscaler: %s unsupported on this GPU (no hardware INT8 dot4); falling back to "
                    "FSR 3.1 before the first frame\n",
                    UpscalerName(requested));
        v.upscaler = UpscalerFsr3;
    }
}

void ConfigureDlssSupport(bool available, const char* problem) {
    static std::mutex dlss_cfg_mutex;
    std::scoped_lock lk{dlss_cfg_mutex};
    auto& v = Get();
    v.dlss_supported = available;
    static std::string kept;
    kept = problem ? problem : "";
    v.dlss_problem = available || kept.empty() ? nullptr : kept.c_str();
    if (v.upscaler == UpscalerDlss && !available) {
        std::printf("Upscaler: DLSS unavailable (%s); falling back to FSR 3.1\n",
                    kept.empty() ? "the DLSS bridge or NVIDIA's DLSS library is missing" : kept.c_str());
        v.upscaler = UpscalerFsr3;
    }
    if (!available && (v.aa_mode == AaDlaa || v.aa_mode == AaDlaaCnn)) {
        std::printf("Anti-Aliasing: DLAA unavailable (%s); falling back to SMAA T2x\n",
                    kept.empty() ? "the DLSS bridge or NVIDIA's DLSS library is missing" : kept.c_str());
        v.aa_mode = AaSmaaT2x;
    }
}

void ConfigureDlssgSupport(bool available, int max_multi_frame, const char* problem) {
    static std::mutex dlssg_cfg_mutex;
    std::scoped_lock lk{dlssg_cfg_mutex};
    auto& v = Get();
    v.dlssg_supported = available;
    v.dlssg_max_multi_frame = available ? std::clamp(max_multi_frame, 1, 3) : 0;
    static std::string kept_fg;
    kept_fg = problem ? problem : "";
    v.dlssg_problem = available || kept_fg.empty() ? nullptr : kept_fg.c_str();

    const int cur = v.frame_generation.load(std::memory_order_relaxed);
    if (IsDlssFrameGen(cur)) {
        if (!available) {
            const int fallback =
                v.frame_generation_supported.load(std::memory_order_relaxed) ? FrameGenFsr3
                                                                             : FrameGenOff;
            std::printf("FrameGen: DLSS-G unavailable (%s); falling back to %s\n",
                        kept_fg.empty() ? "unsupported GPU/driver" : kept_fg.c_str(),
                        FrameGenLabel(fallback));
            v.frame_generation = fallback;
        } else {
            const int max_mode =
                std::min(int(FrameGenDlss4x), FrameGenDlss2x + v.dlssg_max_multi_frame.load() - 1);
            if (cur > max_mode) {
                std::printf("FrameGen: %s exceeds GPU max %ux; clamping to %s\n",
                            FrameGenLabel(cur), v.dlssg_max_multi_frame.load() + 1,
                            FrameGenLabel(max_mode));
                v.frame_generation = max_mode;
            }
        }
    }
}

void ConfigureDlssRrSupport(bool available, const char* problem) {
    static std::mutex dlss_rr_cfg_mutex;
    std::scoped_lock lk{dlss_rr_cfg_mutex};
    auto& v = Get();
    v.dlss_rr_supported.store(available, std::memory_order_release);
    static std::string kept_rr;
    kept_rr = problem ? problem : "";
    v.dlss_rr_problem.store(available || kept_rr.empty() ? nullptr : kept_rr.c_str(),
                            std::memory_order_release);
}

int EffectiveFrameGen() {
    const auto& v = Get();
    const int mode = std::clamp(v.frame_generation.load(std::memory_order_relaxed), 0,
                                int(FrameGenCount) - 1);
    if (mode == FrameGenOff) {
        return FrameGenOff;
    }
    if (IsDlssFrameGen(mode)) {
        if (!v.dlssg_supported.load(std::memory_order_relaxed)) {
            return v.frame_generation_supported.load(std::memory_order_relaxed) ? FrameGenFsr3
                                                                                : FrameGenOff;
        }
        const int max_multi = std::clamp(v.dlssg_max_multi_frame.load(std::memory_order_relaxed), 1, 3);
        const int max_mode = std::min(int(FrameGenDlss4x), FrameGenDlss2x + max_multi - 1);
        return std::min(mode, max_mode);
    }
    return v.frame_generation_supported.load(std::memory_order_relaxed) ? mode : FrameGenOff;
}

int FrameGenMultiplier(int mode) {
    switch (mode) {
    case FrameGenFsr3:
    case FrameGenDlss2x:
        return 2;
    case FrameGenFsr3_3x:
    case FrameGenDlss3x:
        return 3;
    case FrameGenFsr3_4x:
    case FrameGenDlss4x:
        return 4;
    default:
        return 1;
    }
}

bool IsDlssFrameGen(int mode) {
    return mode >= FrameGenDlss2x && mode <= FrameGenDlss4x;
}

const char* FrameGenName(int mode) {
    static constexpr const char* names[FrameGenCount] = {"off",     "fsr3",    "fsr3_3x", "fsr3_4x",
                                                         "dlss_2x", "dlss_3x", "dlss_4x"};
    return names[std::clamp(mode, 0, FrameGenCount - 1)];
}

const char* FrameGenLabelForLang(int mode, int lang_idx) {
    switch (std::clamp(mode, 0, FrameGenCount - 1)) {
    case FrameGenFsr3:
        return "FSR 3.1 (2x)";
    case FrameGenFsr3_3x:
        return "FSR 3.1 (3x)";
    case FrameGenFsr3_4x:
        return "FSR 3.1 (4x)";
    case FrameGenDlss2x:
        return "DLSS (2x)";
    case FrameGenDlss3x:
        return "DLSS (3x)";
    case FrameGenDlss4x:
        return "DLSS (4x)";
    default:
        return BbMenuI18n::Translate("Off", "Выкл", lang_idx);
    }
}

const char* FrameGenLabel(int mode, bool russian) {
    return FrameGenLabelForLang(mode, russian ? BbMenuI18n::kLangRuRu : BbMenuI18n::kLangEnUs);
}

void ConfigureLowLatencySupport(int backend) {
    auto& v = Get();
    v.low_latency_backend.store(backend, std::memory_order_release);
    if (backend == LowLatencyBackendAmdAntiLag &&
        v.low_latency.load(std::memory_order_relaxed) == LowLatencyBoost) {
        v.low_latency.store(LowLatencyOn, std::memory_order_relaxed);
    }
}

void ConfigureVramDefaults(std::uint64_t vram_bytes) {
    constexpr std::uint64_t LowVramThreshold = (4ULL << 30) + (512ULL << 20);
    if (vram_bytes == 0 || vram_bytes > LowVramThreshold) {
        return;
    }
    auto& v = Get();
    bool adjusted_tex = false;
    bool adjusted_shadow = false;
    if (!v.texture_quality_chosen.load(std::memory_order_relaxed) &&
        v.texture_quality.load(std::memory_order_relaxed) == 0) {
        v.texture_quality = 1;
        adjusted_tex = true;
    }
    if (!v.shadow_quality_chosen.load(std::memory_order_relaxed) &&
        v.shadow_quality.load(std::memory_order_relaxed) == 2) {
        v.shadow_quality = 1;
        adjusted_shadow = true;
    }
    if (adjusted_tex || adjusted_shadow) {
        std::printf("GPU: <= 4.5 GiB VRAM detected (%llu MiB); auto-setting Texture=%s, Shadow=%s\n",
                    (unsigned long long)(vram_bytes >> 20), adjusted_tex ? "Medium" : "Default",
                    adjusted_shadow ? "Low" : "Default");
    }
}

bool FixedRenderSession() {
    const char* size = std::getenv("BB_RENDER_RES");
    return size && size[0];
}

int EffectiveUpscaler() {
    const auto& v = Get();
    const int up = v.upscaler.load(std::memory_order_relaxed);
    if (up != UpscalerOff && up != UpscalerTaa) {
        return up;
    }
    const int aa = v.aa_mode.load(std::memory_order_relaxed);
    if (aa == AaTaa) {
        return UpscalerTaa;
    }
    if (aa == AaDlaa || aa == AaDlaaCnn) {
        return v.dlss_supported.load(std::memory_order_relaxed) ? UpscalerDlss : UpscalerOff;
    }
    return UpscalerOff;
}

bool TemporalMotionNeeded() noexcept {
    const auto& v = Get();
    return EffectiveUpscaler() != UpscalerOff ||
           v.aa_mode.load(std::memory_order_relaxed) == AaSmaaT2x ||
           EffectiveFrameGen() != FrameGenOff ||
           EffectiveRtPathTracerMode() > 0 ||
           EffectiveRtRestirDiMode() > 0 ||
           EffectiveRtShadowsMode() > 0 ||
           EffectiveRtReflectionsMode() > 0 ||
           EffectiveRtGiMode() > 0 ||
           (EffectiveAoMode() >= 2 && EffectiveAoAlgorithm() == 3);
}

void SetNativePostFxPipelineAvailable(bool available) noexcept {
    Get().native_postfx_pipeline_available.store(available, std::memory_order_relaxed);
}

bool NativePostFxActive() noexcept {
    const auto& v = Get();
    return v.native_postfx.load(std::memory_order_relaxed) &&
           v.native_postfx_pipeline_available.load(std::memory_order_relaxed) &&
           gx_direct_vk::EnabledV5Sub(gx_direct_vk::kV5Sub_NativePostFx);
}

bool GuestGameAaWanted() noexcept {
    const auto& v = Get();
    if (!v.effects[4].load(std::memory_order_relaxed)) {
        return false;
    }
    if (EffectiveUpscaler() != UpscalerOff) {
        return false;
    }
    if (v.aa_mode.load(std::memory_order_relaxed) != AaFxaa) {
        return false;
    }
    if (NativePostFxActive()) {
        return false;
    }
    return true;
}

int RenderPreset() {
    const auto& v = Get();
    const int up = v.upscaler.load(std::memory_order_relaxed);
    if (up == UpscalerOff || up == UpscalerTaa) {
        return NativeAA;
    }
    return v.preset.load(std::memory_order_relaxed);
}

bool ResolutionNeedsRestart() {
    const auto& v = Get();
    return FixedRenderSession() && CurrentOutput() != v.startup_output;
}

void Save() {
    const auto& v = Get();
    // The keys the menu writes, in this order; the rest of the file stays as it is: the
    // launcher's controls (key.* / pad.*) and its other keys, comments.
    std::vector<std::pair<std::string, std::string>> keys;
    const auto put = [&](const char* key, std::string value) { keys.emplace_back(key, std::move(value)); };
    const auto fixed = [](float value, int digits) {
        char text[32];
        std::snprintf(text, sizeof(text), "%.*f", digits, value);
        return std::string(text);
    };
    const auto flag = [](bool value) { return std::string(value ? "1" : "0"); };
    if (v.menu_language_chosen) {
        put("menu_language", v.menu_language == MenuLanguage::Russian ? "ru" : "en");
    }
    put("god_menu_theme", GodMenuThemeKey(v.god_menu_theme.load()));
    put("spawner_view_mode", SpawnerViewModeKey(v.spawner_view_mode.load()));
    {
        const std::string fhk = GetFlyHotkey();
        put("cheats.fly_hotkey", fhk.empty() ? std::string("None") : fhk);
    }
    put("cheats.saved_toggles",
        FormatSavedCheatToggles(v.saved_cheat_toggles_mask.load(std::memory_order_relaxed)));
    put("aa_mode", AaModeName(v.aa_mode));
    put("upscaler", UpscalerName(v.upscaler == UpscalerTaa ? UpscalerOff : v.upscaler.load()));
    put("preset", std::to_string(v.preset.load()));
    put("sharpen", flag(v.sharpen));
    put("sharpness", fixed(v.sharpness, 2));
    put("jitter", flag(v.jitter));
    put("reactive", flag(v.reactive));
    put("object_motion", flag(v.object_motion));
    if (v.object_motion_chosen.load(std::memory_order_relaxed)) {
        put("object_motion_chosen", "1");
    }
    put("reactive_scale", fixed(v.reactive_scale, 2));
    put("reactive_threshold", fixed(v.reactive_threshold, 2));
    put("reactive_max", fixed(v.reactive_max, 2));
    put("debug_view", std::to_string(v.debug_view.load()));
    put("show_fps", flag(v.show_fps));
    put("show_additional_debug", flag(v.show_additional_debug));
    put("auto_hud_log_15s", flag(v.dbg_auto_hud_log_15s.load(std::memory_order_relaxed)));
    put("fsr4_auto_exposure", flag(v.fsr4_auto_exposure));
    put("fsr4_invert_jitter", flag(v.fsr4_invert_jitter));
    // Read by patches.py at start.
    for (int e = 0; e < EffectCount; ++e) {
        put(Effects[e].key, flag(v.effects[e]));
    }
    put("model_lod", std::to_string(v.model_lod.load()));
    put("distant_characters_smooth", flag(v.distant_characters_smooth.load()));
    put("aspect_ratio", AspectKey(v.aspect));
    put("output_res", v.output_res_auto.load() ? std::string("auto") : SizeText(CurrentOutput()));
    put("window_mode", WindowModeName(v.window_mode.load()));
    put("fullscreen", v.window_mode.load() == WindowModeWindowed ? "0" : "1");
    // Read by run.sh at start.
    put("live_resolution", v.live_resolution < 0 ? "auto" : flag(v.live_resolution != 0));
    put("frame_generation", FrameGenName(v.frame_generation.load()));
    if (v.menu_x >= -0.45f && v.menu_y >= -0.45f) {
        put("menu_pos", fixed(v.menu_x, 4) + "," + fixed(v.menu_y, 4));
    }
    if (v.menu_w > 0.0f && v.menu_h > 0.0f) {
        put("menu_size", fixed(v.menu_w, 4) + "," + fixed(v.menu_h, 4));
    }
    if (v.menu_scroll_y.load() > 0.5f) {
        put("menu_scroll", fixed(v.menu_scroll_y.load(), 1));
    } else {
        put("menu_scroll", "0.0");
    }
    put("menu_sec_controls", flag(v.menu_sec_controls.load()));
    put("menu_sec_developer", flag(v.menu_sec_developer.load()));
    put("menu_sec_toypad", flag(v.menu_sec_toypad.load()));
    if (v.cloth_exp_chosen.load() || v.cloth_exp_mode.load() != 3) {
        const char* cm_str = "off";
        switch (std::clamp(v.cloth_exp_mode.load(), 0, 3)) {
        case 1: cm_str = "1"; break;
        case 2: cm_str = "1.1"; break;
        case 3: cm_str = "1.2"; break;
        default: cm_str = "off"; break;
        }
        put("cloth_exp_mode", cm_str);
        put("cloth_exp_range",
            std::to_string(v.cloth_exp_min.load()) + "," + std::to_string(v.cloth_exp_max.load()));
    }
    if (v.xpbd_tuning_chosen.load()) {
        put("xpbd_tuning", fixed(v.xpbd_compliance.load(), 3) + "," +
                               fixed(v.xpbd_aero.load(), 3) + "," +
                               fixed(v.xpbd_damping.load(), 3));
    }
    if (v.native_postfx_tuning_chosen.load() || !v.native_postfx.load() ||
        v.native_mb_debug_vis.load() || v.native_dof_mode.load() != 0 ||
        v.native_ca_mode.load() != 0) {
        put("native_postfx", flag(v.native_postfx.load()));
        put("native_postfx_tuning",
            fixed(v.native_bloom_intensity.load(), 3) + "," +
                fixed(v.native_bloom_threshold.load(), 2) + "," +
                fixed(v.native_mb_obj_boost.load(), 2) + "," +
                fixed(v.native_dof_strength.load(), 2) + "," +
                fixed(v.native_dof_distance.load(), 2) + "," +
                fixed(v.native_ca_intensity.load(), 2) + "," +
                fixed(v.native_ca_falloff.load(), 2));
        put("native_dof_mode", std::to_string(std::clamp(v.native_dof_mode.load(), 0, 1)));
        put("native_ca_mode", std::to_string(std::clamp(v.native_ca_mode.load(), 0, 1)));
        put("native_mb_debug_vis", flag(v.native_mb_debug_vis.load()));
    }
    put("control_type", ControlTypeName(v.control_type.load()));
    put("button_prompts", ButtonPromptsName(v.control_type.load()));
    put("menu_mouse_cursor", MenuMouseCursorName(v.menu_mouse_cursor.load()));
    put("compass", flag(v.compass.load()));
    put("compass_position", CompassPositionNames[std::clamp(v.compass_position.load(), 0, CompassPositionCount - 1)]);
    put("bloodstains", flag(v.bloodstains.load()));
    put("team_pings", flag(v.team_pings.load()));
    put("ping_key", PingKeyNames[std::clamp(v.ping_key.load(), 0, PingKeyCount - 1)]);
    put("free_camera", flag(v.free_camera.load()));
    put("map_fog", flag(v.map_fog.load()));
    put("map_3d", v.map_3d.load() == Map3dLive ? "live" : (v.map_3d.load() == Map3dPrerendered ? "prerendered" : "off"));
    put("ui_sfx", flag(v.ui_sfx.load()));
    put("mouse_look", flag(v.mouse_look));
    put("mouse_invert_y", flag(v.mouse_invert_y));
    put("mouse_sensitivity", fixed(v.mouse_sensitivity, 2));
    put("camera_follow_mode", CameraFollowModeName(v.camera_follow_mode.load()));
    put("kb_turn_mode", KbTurnModeName(v.kb_turn_mode.load()));
    put("instant_sprint", flag(v.instant_sprint));
    put("camera_fov", std::to_string(std::clamp(v.camera_fov.load(), Values::CameraFovMin, Values::CameraFovMax)));
    put("camera_distance",
        std::to_string(std::clamp(v.camera_distance.load(), Values::CameraDistanceMin, Values::CameraDistanceMax)));
    put("loading_tips_timer", flag(v.loading_tips_timer));
    put("item_hotkey_use", flag(v.item_hotkey_use));
    put("lamp_bonfire_mode", flag(v.lamp_bonfire_mode));
    put("urn_incense_fix", flag(v.urn_incense_fix));
    put("moon_phase_override", MoonPhaseOverrideIniValue(v.moon_phase_override.load()));
    put("dream_fire_override", DreamFireOverrideIniValue(v.dream_fire_override.load()));
    put("dlss_preset", std::to_string(v.dlss_preset.load()));
    put("dlss_ray_reconstruction", flag(v.dlss_ray_reconstruction.load()));
    put("dlss_rr_preset", std::to_string(v.dlss_rr_preset.load()));
    {
        const float mb = v.upscaler_mip_bias.load();
        put("upscaler_mip_bias",
            IsUpscalerMipBiasAuto(mb) ? std::string("auto")
                                      : fixed(QuantizeUpscalerMipBias(mb), 2));
    }
    put("texture_quality", std::to_string(std::clamp(v.texture_quality.load(), 0, 3)));
    put("shadow_quality", std::to_string(std::clamp(v.shadow_quality.load(), 0, 4)));
    put("anisotropic", std::to_string(v.anisotropic.load()));
    put("audio_mode", AudioModeName(v.audio_mode.load()));
    put("fps_limit", v.fps_limit_auto.load() ? std::string("auto") : std::to_string(v.fps_limit.load()));
    put("background_fps_limit", std::to_string(v.background_fps_limit.load()));
    put("present_mode", PresentModeKey(v.vsync_mode.load()));
    put("low_latency", LowLatencyModeKey(v.low_latency.load()));
    put("ui_upscale", flag(v.ui_upscale.load()));
    put("ui_interp", flag(v.ui_interp.load()));
    put("ssao_quality", flag(v.ssao_quality.load()));
    put("ao_algo", (v.ao_algo.load() == 3) ? "rtao" : ((v.ao_algo.load() == 2) ? "xegtao" : "vbao"));
    {
        const int dse = v.dynamic_shadows_enhanced.load();
        put("dynamic_shadows_enhanced", (dse == 3) ? "3" : ((dse >= 1) ? "2" : "0"));
    }
    put("contact_shadows", flag(v.contact_shadows.load()));
    put("ssr_quality", flag(v.ssr_quality.load()));
    put("true_black_hdr", flag(v.true_black_hdr.load()));
    put("hdr_output", flag(v.hdr_output.load()));
    put("hdr_native", flag(v.hdr_native.load()));
    if (v.hdr_peak_chosen.load(std::memory_order_relaxed)) {
        put("hdr_peak_nits", std::to_string(int(std::lround(v.hdr_peak_nits.load()))));
    }
    if (v.hdr_paper_white_chosen.load(std::memory_order_relaxed)) {
        put("hdr_paper_white", std::to_string(int(std::lround(v.hdr_paper_white.load()))));
    }
    if (v.hdr_ui_nits_chosen.load(std::memory_order_relaxed)) {
        put("hdr_ui_nits", std::to_string(int(std::lround(v.hdr_ui_nits.load()))));
    }
    {
        char hb_buf[16];
        std::snprintf(hb_buf, sizeof(hb_buf), "%.2f",
                      double(std::clamp(v.hdr_highlight_boost.load(), 0.0f, 1.5f)));
        put("hdr_highlight_boost", hb_buf);
    }
    {
        char cp_buf[16];
        std::snprintf(cp_buf, sizeof(cp_buf), "%.2f",
                      double(std::clamp(v.hdr_color_preserve.load(), 0.0f, 1.0f)));
        put("hdr_color_preserve", cp_buf);
    }
    put("pcss_shadows", flag(v.pcss_shadows.load()));
    put("ssgi_enabled", flag(v.ssgi_enabled.load()));
    {
        char ssgi_buf[16];
        std::snprintf(ssgi_buf, sizeof(ssgi_buf), "%.2f",
                      double(std::clamp(v.ssgi_intensity.load(), 0.0f, 2.0f)));
        put("ssgi_intensity", ssgi_buf);
    }
    put("volumetric_fog",
        std::to_string(BbSettings::ClampVolumetricFogMode(v.volumetric_fog.load())));
    {
        char vf_buf[16];
        std::snprintf(vf_buf, sizeof(vf_buf), "%.2f",
                      double(std::clamp(v.volumetric_fog_intensity.load(), 0.00f, 3.00f)));
        put("volumetric_fog_intensity", vf_buf);
    }
    put("rt_preset", BbSettings::RtPresetName(BbSettings::ClampRtPreset(v.rt_preset.load())));
    put("rt_shadows", BbSettings::RtTierName(BbSettings::ClampRtShadowsMode(v.rt_shadows.load())));
    put("rt_reflections",
        BbSettings::RtTierName(BbSettings::ClampRtReflectionsMode(v.rt_reflections.load())));
    put("rt_gi", BbSettings::RtTierName(BbSettings::ClampRtGiMode(v.rt_gi.load())));
    {
        char gi_buf[16];
        std::snprintf(gi_buf, sizeof(gi_buf), "%.2f",
                      double(std::clamp(v.rt_gi_intensity.load(), 0.20f, 2.00f)));
        put("rt_gi_intensity", gi_buf);
    }
    put("fire_heat_haze", flag(v.fire_heat_haze.load()));
    put("realistic_fire_flicker", flag(v.realistic_fire_flicker.load()));
    auto put_light_scale = [&](const char* k, float val) {
        char buf[16];
        std::snprintf(buf, sizeof(buf), "%.2f", double(std::clamp(val, 0.0f, 4.0f)));
        put(k, buf);
    };
    put_light_scale("player_light_intensity", v.player_light_intensity.load());
    put_light_scale("coop_light_intensity", v.coop_light_intensity.load());
    put_light_scale("hand_lantern_intensity", v.hand_lantern_intensity.load());
    put_light_scale("torch_light_intensity", v.torch_light_intensity.load());
    auto mb_level_name = [](int lvl) -> const char* {
        switch (std::clamp(lvl, 0, 3)) {
        case 0: return "off";
        case 1: return "low";
        case 3: return "high";
        default: return "default";
        }
    };
    const int mbc = std::clamp(v.motion_blur_camera.load(), 0, 3);
    const int mbo = std::clamp(v.motion_blur_object.load(), 0, 3);
    put("motion_blur_camera", mb_level_name(mbc));
    put("motion_blur_object", mb_level_name(mbo));
    const std::uint32_t nmask = v.native_chosen_mask.load(std::memory_order_relaxed);
    if (nmask & Values::NativeBgmVolume) put("bgm_volume", std::to_string(std::clamp(v.bgm_volume.load(), 0, 10)));
    if (nmask & Values::NativeSeVolume) put("se_volume", std::to_string(std::clamp(v.se_volume.load(), 0, 10)));
    if (nmask & Values::NativeVoiceVolume) put("voice_volume", std::to_string(std::clamp(v.voice_volume.load(), 0, 10)));
    if (nmask & Values::NativeDisplayHud) put("display_hud", flag(v.display_hud.load()));
    if (nmask & Values::NativeSubtitles) put("subtitles", flag(v.subtitles.load()));
    if (nmask & Values::NativeGameBrightness) put("game_brightness", std::to_string(std::clamp(v.game_brightness.load(), 0, 10)));
    if (nmask & Values::NativeCameraSpeed) put("camera_speed", std::to_string(std::clamp(v.camera_speed.load(), 0, 10)));
    if (nmask & Values::NativePadVibration) put("pad_vibration", std::to_string(std::clamp(v.pad_vibration.load(), 0, 10)));
    if (nmask & Values::NativeCameraInvertX) put("camera_invert_x", flag(v.camera_invert_x.load()));
    if (nmask & Values::NativeCameraInvertY) put("camera_invert_y", flag(v.camera_invert_y.load()));
    if (nmask & Values::NativeAutoTarget) put("auto_target", flag(v.auto_target.load()));
    if (nmask & Values::NativeCameraAutoAdjust) put("camera_auto_adjust", flag(v.camera_auto_adjust.load()));
    if (nmask & Values::NativeNetworkRegion) {
        put("network_region", v.network_region.load() == 1 ? "worldwide" : "local");
    }
    if (nmask & Values::NativePlayerNameDisplay) {
        put("player_name_display", v.player_name_display.load() == 0 ? "character" : "online_id");
    }
    if (nmask & Values::NativeNetworkPassword) {
        put("network_password", GetNetworkPassword());
    }
    if (nmask & Values::NativeGameTextLanguage) {
        const int gtl = v.game_text_language.load();
        put("game_text_language", GameLanguageCode(gtl));
        if (gtl >= 0 && gtl < GameLanguageCount) {
            put("language", std::to_string(GameLanguageToOrbis(gtl)));
        }
    }
    if (nmask & Values::NativeGameVoiceLanguage) {
        put("game_voice_language", GameLanguageCode(v.game_voice_language.load()));
    }
    for (int k = 0; k < KeyActionCount; ++k) {
        put(kKeyDefs[k].ini_key, GetKeyBinding(k));
    }
    for (int p = 0; p < PadActionCount; ++p) {
        put(kPadDefs[p].ini_key, GetPadBinding(p));
    }

    std::string out;
    bool had_lines = false;
    std::vector<bool> written(keys.size());
    if (FILE* file = std::fopen(Path(), "r")) {
        char line[512];
        while (std::fgets(line, sizeof(line), file)) {
            had_lines = true;
            std::string text{line};
            text.erase(text.find_last_not_of("\r\n") + 1);
            const auto eq = text.find('=');
            if (!text.empty() && text[0] != '#' && eq != std::string::npos) {
                std::string key = text.substr(0, eq);
                key.erase(key.find_last_not_of(" \t") + 1);
                key.erase(0, key.find_first_not_of(" \t"));
                const auto it = std::find_if(keys.begin(), keys.end(),
                                             [&](const auto& k) { return k.first == key; });
                if (it != keys.end()) {
                    out += it->first + "=" + it->second + "\n";
                    written[size_t(it - keys.begin())] = true;
                    continue;
                }
            }
            out += text + "\n";
        }
        std::fclose(file);
    }
    if (!had_lines) {
        out = "# bbport settings (in-game menu: Insert / L3+R3)\n";
    }
    for (size_t k = 0; k < keys.size(); ++k) {
        if (!written[k]) {
            out += keys[k].first + "=" + keys[k].second + "\n";
        }
    }
    // Replaced whole: a crash while writing leaves the old file.
    const std::string temporary = std::string(Path()) + ".tmp";
    FILE* file = std::fopen(temporary.c_str(), "w");
    bool ok = file && std::fwrite(out.data(), 1, out.size(), file) == out.size();
    ok = file && std::fclose(file) == 0 && ok;
    std::error_code ec;
    if (ok) {
        std::filesystem::rename(temporary, Path(), ec);
    }
    if (!ok || ec) {
        std::printf("Settings: cannot write %s\n", Path());
    } else {
        last_known_ini_mtime_ns.store(CurrentIniMtimeNs(Path()), std::memory_order_relaxed);
        external_ini_dirty.store(false, std::memory_order_relaxed);
        if (runtime_pad_reload_bindings) {
            runtime_pad_reload_bindings();
        }
    }
}

bool ReloadExternalIfModified() {
    const long long mtime = CurrentIniMtimeNs(Path());
    if (mtime == 0 || mtime == last_known_ini_mtime_ns.load(std::memory_order_relaxed)) {
        external_ini_dirty.store(false, std::memory_order_relaxed);
        return false;
    }
    FILE* file = std::fopen(Path(), "r");
    if (!file) {
        return false;
    }
    auto& v = Get();
    char line[512];
    while (std::fgets(line, sizeof(line), file)) {
        std::string text{line};
        text.erase(text.find_last_not_of(" \t\r\n") + 1);
        const auto eq = text.find('=');
        if (text.empty() || text[0] == '#' || eq == std::string::npos) {
            continue;
        }
        std::string key = text.substr(0, eq);
        key.erase(key.find_last_not_of(" \t") + 1);
        key.erase(0, key.find_first_not_of(" \t"));
        std::string val = text.substr(eq + 1);
        val.erase(0, val.find_first_not_of(" \t"));
        Set(v, key, val);
    }
    std::fclose(file);
    last_known_ini_mtime_ns.store(mtime, std::memory_order_relaxed);
    external_ini_dirty.store(false, std::memory_order_relaxed);
    BbFrameRate::SetLimit(v.fps_limit.load());
    BbFrameRate::SetBackgroundLimit(v.background_fps_limit.load());
    if (runtime_pad_reload_bindings) {
        runtime_pad_reload_bindings();
    }
    return true;
}

void StartExternalWatcher() {
    std::scoped_lock lk{external_watcher_mutex};
    if (external_watcher_thread.joinable()) {
        return;
    }
    external_watcher_stop = false;
    const std::string ini_path{Path()};
    external_watcher_thread = std::thread([ini_path] {
        Common::SetCurrentThreadName("bb:IniWatch");
        Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
        std::unique_lock lock{external_watcher_mutex};
        while (!external_watcher_stop) {
            external_watcher_cv.wait_for(lock, std::chrono::milliseconds(2000),
                                         [] { return external_watcher_stop; });
            if (external_watcher_stop) {
                break;
            }
            lock.unlock();
            const long long mtime = CurrentIniMtimeNs(ini_path.c_str());
            if (mtime != 0 && mtime != last_known_ini_mtime_ns.load(std::memory_order_relaxed)) {
                external_ini_dirty.store(true, std::memory_order_release);
            }
            lock.lock();
        }
    });
}

void StopExternalWatcher() {
    std::thread to_join;
    {
        std::scoped_lock lk{external_watcher_mutex};
        external_watcher_stop = true;
        to_join = std::move(external_watcher_thread);
    }
    external_watcher_cv.notify_all();
    if (to_join.joinable()) {
        to_join.join();
    }
}

bool ConsumeExternalIniDirty() noexcept {
    if (!external_ini_dirty.load(std::memory_order_relaxed)) {
        return false;
    }
    return external_ini_dirty.exchange(false, std::memory_order_acq_rel);
}

float PresetScale(int preset) {
    static constexpr float scales[PresetCount] = {1.0f, 1.5f, 1.7f, 2.0f, 3.0f};
    return scales[std::clamp(preset, 0, PresetCount - 1)];
}

const char* PresetName(int preset) {
    static constexpr const char* names[PresetCount] = {"Native AA", "Quality", "Balanced",
                                                       "Performance", "Ultra Performance"};
    return names[std::clamp(preset, 0, PresetCount - 1)];
}

const char* UpscalerName(int upscaler) {
    static constexpr const char* names[UpscalerCount] = {"off", "fsr3", "fsr4", "fsr411", "taa", "dlss"};
    return names[std::clamp(upscaler, 0, UpscalerCount - 1)];
}

const char* AaModeName(int aa) {
    static constexpr const char* names[AaCount] = {"off", "fxaa", "taa", "dlaa", "dlaa3", "smaa", "smaa_t2x"};
    return names[std::clamp(aa, 0, AaCount - 1)];
}

const char* WindowModeName(int mode) {
    static constexpr const char* names[WindowModeCount] = {"fullscreen", "borderless", "windowed"};
    return names[std::clamp(mode, 0, WindowModeCount - 1)];
}

const char* CameraFollowModeName(int mode) {
    static constexpr const char* names[CameraFollowCount] = {"original", "balanced", "locked"};
    return names[std::clamp(mode, 0, CameraFollowCount - 1)];
}

const char* KbTurnModeName(int mode) {
    static constexpr const char* names[KbTurnCount] = {"snappy", "balanced", "smooth"};
    return names[std::clamp(mode, 0, KbTurnCount - 1)];
}

const char* MoonPhaseOverrideIniValue(int mode) noexcept {
    static constexpr const char* names[MoonPhaseOverrideCount] = {
        "default", "morning", "evening", "night", "blood_moon",
    };
    return names[ClampMoonPhaseOverride(mode)];
}

int ParseMoonPhaseOverride(const std::string& raw) noexcept {
    std::string lower;
    lower.reserve(raw.size());
    for (const char ch : raw) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            continue;
        }
        lower.push_back((ch >= 'A' && ch <= 'Z') ? char(ch - 'A' + 'a') : ch);
    }
    if (lower.empty() || lower == "default" || lower == "story" || lower == "off" || lower == "auto") {
        return MoonPhaseStoryDefault;
    }
    if (lower == "morning" || lower == "afternoon" || lower == "day") {
        return MoonPhaseMorning;
    }
    if (lower == "evening" || lower == "sunset" || lower == "dusk") {
        return MoonPhaseEvening;
    }
    if (lower == "night") {
        return MoonPhaseNight;
    }
    if (lower == "blood_moon" || lower == "bloodmoon" || lower == "blood" || lower == "red_moon") {
        return MoonPhaseBloodMoon;
    }
    char* end = nullptr;
    const long parsed = std::strtol(lower.c_str(), &end, 10);
    if (end && end != lower.c_str() && *end == '\0') {
        if (parsed < MoonPhaseStoryDefault) {
            return MoonPhaseStoryDefault;
        }
        if (parsed >= MoonPhaseOverrideCount) {
            return MoonPhaseOverrideCount - 1;
        }
        return static_cast<int>(parsed);
    }
    return MoonPhaseStoryDefault;
}

const char* DreamFireOverrideIniValue(int mode) noexcept {
    static constexpr const char* names[DreamFireOverrideCount] = {
        "default",
        "off",
        "on",
    };
    return names[ClampDreamFireOverride(mode)];
}

int ParseDreamFireOverride(const std::string& raw) noexcept {
    std::string lower;
    lower.reserve(raw.size());
    for (const char ch : raw) {
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            continue;
        }
        lower.push_back((ch >= 'A' && ch <= 'Z') ? char(ch - 'A' + 'a') : ch);
    }
    if (lower.empty() || lower == "default" || lower == "story" || lower == "auto") {
        return DreamFireStoryDefault;
    }
    if (lower == "off" || lower == "calm" || lower == "false" || lower == "no") {
        return DreamFireOff;
    }
    if (lower == "on" || lower == "burning" || lower == "fire" || lower == "true" || lower == "yes") {
        return DreamFireOn;
    }
    char* end = nullptr;
    const long parsed = std::strtol(lower.c_str(), &end, 10);
    if (end && end != lower.c_str() && *end == '\0') {
        return ClampDreamFireOverride(static_cast<int>(parsed));
    }
    return DreamFireStoryDefault;
}

} // namespace BbSettings

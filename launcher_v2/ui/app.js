(() => {
  const I18N = {
    en: {
      nav_home: "Home",
      nav_mods: "Mods & Patches",
      nav_online: "Online",
      nav_online_title: "Online & Co-op",
      nav_system: "System, Cache & Files",
      hero_ready: "Ready to hunt",
      hero_setup: "Welcome to Yharnam",
      btn_play: "Play",
      pick_game: "Game Folder (eboot.bin)",
      open_mods_dir: "Open Mods Folder",
      builtin_patches_title: "Built-in Patches",
      user_mods_title: "User Mods",
      mods_dir_title: "Mods Folder",
      mods_dir_default: "Default (mods/)",
      mods_dir_missing: "Configured folder not found (using default mods/):",
      btn_choose_mods_dir: "Choose Folder",
      btn_reset_mods_dir: "Reset",
      toast_mods_dir_set: "External mods folder selected",
      toast_mods_dir_reset: "Mods folder reset to default (mods/)",
      builtin_chalice_title: "Offline Chalice Glyphs (Built-in Server)",
      builtin_chalice_sub: "215 verified PS4 glyphs + deterministic seed generator on 127.0.0.1 (no internet required)",
      builtin_chalice_disabled: "Disabled while The Hunter's Dream server is active",
      builtin_coop_title: "Yharnam Together (Seamless Co-op)",
      builtin_coop_sub: "Seamless co-op with shared bosses, live HUD, 3D map & local/LAN server hosting",
      builtin_coop_disabled: "Disabled while The Hunter's Dream server is active",
      builtin_lamp_title: "Rest at Lamps (Experimental Bonfire Mode)",
      builtin_lamp_sub: "Seamless rest & area refresh at lit lamps, travel, Level Up, Workshop & Memory Altar (auto-disabled in co-op)",
      builtin_urn_incense_title: "Incense Urns Fix (Lore-Accurate Smoke)",
      builtin_urn_incense_sub: "Replaces floating bare-lid urn candle flames with rising incense smoke & smooth fade-out when broken",
      pool_offline: "Offline",
      pool_local_chalice: "Offline Chalice Glyphs (Built-in Server)",
      pool_yharnam_together: "Yharnam Together (Seamless Co-op)",
      home_pool_chalice: "Offline Chalices",
      home_pool_coop: "Yharnam Together",
      mods_desc: "Mods are staged before launch. Toggles are saved locally in mods.json so external shared mod folders are never renamed or modified.",
      mods_empty: "No mods found in this folder yet. Extract mods into your mods folder or choose an external shared folder above.",
      online_desc: "Play solo, use Offline Chalice Glyphs, host or join Yharnam Together seamless co-op, or connect to The Hunter's Dream.",
      online_pool: "Online Mode",
      online_pool_sub: "Choose offline play, Chalice Glyphs, Yharnam Together co-op, or community server",
      online_upnp_sub: "Automatic UPnP port forwarding for co-op",
      coop_mode_title: "Session Role",
      coop_mode_sub: "Host a built-in server on this PC or join a friend's server IP",
      coop_mode_host: "Host Local / LAN",
      coop_mode_join: "Join Server (IP)",
      coop_server_title: "Local Co-op Server",
      coop_srv_running: "Running · Ports 31313–31315, 20443",
      coop_srv_stopped: "Stopped (auto-starts on Play)",
      coop_srv_missing: "Server binary not found in server/",
      coop_btn_start: "Start Server",
      coop_btn_stop: "Stop Server",
      coop_lan_label: "Share IP:",
      coop_btn_copy: "Copy IP",
      coop_tip_refresh: "Rescan active network adapters (Radmin VPN / Tailscale / ZeroTier / LAN)",
      coop_host_hint: "Server listens on all interfaces (0.0.0.0) simultaneously — pick any detected Radmin VPN / Tailscale / ZeroTier / LAN IP or type your own address for friends to join.",
      coop_ip_title: "Host Server IP",
      coop_ip_sub: "Enter the host's LAN, Radmin VPN, ZeroTier, or Tailscale IP address",
      coop_nick_title: "Hunter Nickname",
      coop_nick_sub: "Shown in the team lobby and co-op HUD (auto-generated if empty)",
      coop_glow_title: "Natural Look (No Phantom Glow)",
      coop_glow_sub: "Keep natural character colors instead of glowing co-op phantom aura",
      coop_hk_lobby: "Team Lobby",
      coop_hk_map: "World Map",
      coop_hk_ping: "Ping",
      coop_hk_freecam: "Free Cam",
      toast_ip_copied: "Share IP copied to clipboard",
      toast_ips_refreshed: "Network adapters refreshed",
      toast_srv_started: "Local co-op server started",
      toast_srv_stopped: "Local co-op server stopped",
      toast_srv_failed: "Failed to start local co-op server",
      shader_cache_title: "Vulkan Shader Cache (5,761)",
      shader_cache_base: "Vulkan Shader Cache",
      shader_cache_recipes_word: "recipes",
      shader_cache_perms_word: "perms",
      btn_prebake: "Pre-Bake",
      btn_cancel_bake: "Cancel",
      btn_clear_cache: "Clear Cache",
      updates_title: "Port Updates (GitHub SHA-256)",
      updates_idle: "Check for new releases without losing saves or mods",
      updates_checking: "Checking GitHub Releases...",
      updates_up_to_date: "Up to date",
      updates_managed_rl: "RecompLauncher keeps this up to date",
      updates_avail: "Update available:",
      updates_done: "Update installed — restart the launcher to apply.",
      upd_tip_checking: "Checking for updates...",
      upd_tip_uptodate: "Up to date",
      upd_tip_click: "Click to update",
      upd_tip_failed: "Update check failed · Retry",
      btn_check_update: "Check Updates",
      btn_update_now: "Update",
      upd_chan_stable: "Stable",
      upd_chan_beta: "Beta (Pre-release)",
      upd_chan_badge_beta: "Beta",
      safe_reset_title: "Safe-Mode Graphics Reset",
      safe_reset_sub: "Reset resolution, upscaler & remaster shaders if the game fails to start (saves stay untouched)",
      btn_safe_reset: "Reset",
      dlc_title: "The Old Hunters DLC",
      dlc_status_checking: "Checking edition and DLC add-on folder...",
      dlc_status_builtin: "Included in Game of the Year Edition",
      dlc_status_installed: "Detected & ready",
      dlc_status_missing: "Not detected - place your dumped DLC folder next to the game or select it",
      btn_pick_dlc: "Select DLC Folder",
      btn_change_dlc: "Change Folder",
      toast_dlc_ok: "The Old Hunters DLC detected and integrated!",
      toast_dlc_invalid: "No valid Bloodborne DLC folder found (needs SPEXPANSIONDLC03 or DLC param.sfo)",
      sfx_title: "Bloodborne Menu SFX",
      sfx_sub: "Decoded locally from your sprj_main_*.fsb with gothic chamber reverb",
      bgm_title: "Launcher Ambient Music",
      bgm_sub: "Decoded locally from your sprj_smain.fsb (Hunter's Dream / Omen)",
      bgm_track_dream: "Hunter's Dream",
      bgm_track_omen: "Omen (Main Theme)",
      lang_title: "Language",
      game_lang_title: "Game Language",
      game_lang_sub: "Choose any of Bloodborne's 21 official text languages and 8 voice dubs regardless of game region",
      game_lang_text_lbl: "Text",
      game_lang_voice_lbl: "Voice",
      game_lang_auto: "Auto (Default)",
      folders_title: "Quick Folders",
      folders_sub: "Open save data, crash logs, or change your game folder",
      btn_saves: "Saves",
      btn_logs: "Logs",
      btn_change_game: "Game Folder",
      wiz_eyebrow: "FIRST-TIME SETUP",
      wiz_title: "Welcome to Yharnam",
      wiz_desc: "Point the launcher to your decrypted Bloodborne v1.09 game folder containing eboot.bin and dvdroot_ps4/. No game files are bundled with this port.",
      wiz_no_folder: "No folder selected yet",
      wiz_choose: "Choose Game Folder",
      wiz_skip: "Skip for now",
      toast_launching: "Launching Bloodborne...",
      toast_cache_cleared: "Shader cache cleared",
      toast_safe_reset: "Graphics settings reset to safe defaults",
      toast_need_game: "Please select your Bloodborne v1.09 folder (eboot.bin) first",
      toast_bake_done: "All shaders pre-compiled!",
      thd_account_title: "The Hunter's Dream Account",
      thd_not_signed_in: "Not signed in — Discord sign-in required to play on thehuntersdream.com",
      thd_signed_in_as: "Signed in as",
      thd_waiting: "Waiting for Discord approval in browser...",
      thd_starting: "Requesting device code from server...",
      thd_btn_signin: "Sign in with Discord",
      thd_btn_signout: "Sign out",
      thd_btn_cancel: "Cancel",
      thd_code_label: "Device Code:",
      thd_btn_copy_code: "Copy Code",
      thd_btn_open_link: "Open Page",
      thd_code_hint: "Approve this code in your browser with Discord — the launcher will sign in automatically.",
      thd_server_title: "Server Address",
      thd_server_sub: "Leave empty for default (https://thehuntersdream.com)",
      thd_btn_check: "Test",
      thd_checking: "Checking server connection...",
      toast_thd_signed_in: "Signed in to The Hunter's Dream",
      toast_thd_signed_out: "Signed out of The Hunter's Dream",
      toast_thd_code_copied: "Device code copied",
      toast_need_thd_signin: "Please sign in with Discord for The Hunter's Dream first",
      debug_env_nav: "Debug Launch Env",
      debug_env_eyebrow: "DEBUG ENV",
      debug_env_title: "Launch Environment Variables",
      debug_env_apply: "Apply on Play",
      debug_env_hint: "Type BB_* overrides (one per line or space-separated, e.g. BB_GPU_SKIN_GBUF=0). Valid variables show a green check; unrecognized typos are highlighted in red and ignored on Play.",
      debug_env_empty: "No launch overrides configured. Type a BB_* variable above to test.",
      debug_env_unrecognized: "Unrecognized variable — ignored on Play",
      debug_env_syntax: "Expected KEY=VALUE — ignored on Play",
      debug_env_dup: "Overrides earlier value",
      debug_env_fix: "Fix:",
      debug_env_clear: "Clear",
      debug_env_done: "Done",
      debug_env_sum_none: "No active launch variables",
      debug_env_sum_disabled: "Paused (won't be applied on Play)",
      debug_env_sum_valid: "active",
      debug_env_sum_invalid: "ignored",
      debug_env_pill_active: "debug env active",
      debug_env_pill_paused: "debug env paused",
      debug_env_pill_ignored: "ignored",
      toast_debug_env_cleared: "Debug launch variables cleared",
    },
    ru: {
      nav_home: "Главная",
      nav_mods: "Моды и патчи",
      nav_online: "Онлайн",
      nav_online_title: "Онлайн и кооператив",
      nav_system: "Система, кэш и файлы",
      hero_ready: "Готов к охоте",
      hero_setup: "Добро пожаловать в Ярнам",
      btn_play: "Начать охоту",
      pick_game: "Папка игры (eboot.bin)",
      open_mods_dir: "Открыть папку модов",
      builtin_patches_title: "Встроенные патчи",
      user_mods_title: "Пользовательские моды",
      mods_dir_title: "Папка модов",
      mods_dir_default: "По умолчанию (mods/)",
      mods_dir_missing: "Указанная папка не найдена (используется mods/):",
      btn_choose_mods_dir: "Выбрать папку",
      btn_reset_mods_dir: "Сбросить",
      toast_mods_dir_set: "Выбрана внешняя папка модов",
      toast_mods_dir_reset: "Папка модов сброшена на стандартную (mods/)",
      builtin_chalice_title: "Офлайн-глифы Чаш (встроенный сервер)",
      builtin_chalice_sub: "215 проверенных PS4-глифов + детерминированный генератор сидов на 127.0.0.1 (без интернета)",
      builtin_chalice_disabled: "Отключено, пока активен сервер The Hunter's Dream",
      builtin_coop_title: "Yharnam Together (Бесшовный кооператив)",
      builtin_coop_sub: "Бесшовный кооператив с общими боссами, HUD, 3D-картой и локальным/LAN-сервером",
      builtin_coop_disabled: "Отключено, пока активен сервер The Hunter's Dream",
      builtin_lamp_title: "Отдых у фонарей (экспериментальный режим костра)",
      builtin_lamp_sub: "Бесшовный отдых и рефреш локации у фонарей, телепорт, прокачка, мастерская и Алтарь памяти (автовыкл. в коопе)",
      builtin_urn_incense_title: "Исправление урн с благовониями (лорный дым)",
      builtin_urn_incense_sub: "Заменяет висящие над крышками урн огоньки свечек на поднимающийся дым благовоний с плавным рассеиванием при разбивании",
      pool_offline: "Офлайн",
      pool_local_chalice: "Офлайн-глифы Чаш (встроенный сервер)",
      pool_yharnam_together: "Yharnam Together (Бесшовный кооператив)",
      home_pool_chalice: "Глифы Чаш",
      home_pool_coop: "Yharnam Together",
      mods_desc: "Моды монтируются до запуска игры. Статус вкл/выкл хранится локально в mods.json — внешние общие папки модов никогда не переименовываются и не изменяются.",
      mods_empty: "В этой папке пока нет модов. Распакуйте моды сюда или выберите внешнюю общую папку выше.",
      online_desc: "Соло-режим, офлайн-глифы Чаш, бесшовный кооператив Yharnam Together (локальный/LAN-сервер) или The Hunter's Dream.",
      online_pool: "Сетевой режим",
      online_pool_sub: "Выберите офлайн, Глифы Чаш, кооператив Yharnam Together или внешний сервер",
      online_upnp_sub: "Автоматический проброс P2P-портов для кооператива",
      coop_mode_title: "Роль в сессии",
      coop_mode_sub: "Запустите встроенный сервер на этом ПК или подключитесь по IP друга",
      coop_mode_host: "Создать сервер (Хост)",
      coop_mode_join: "Подключиться (IP)",
      coop_server_title: "Локальный сервер кооператива",
      coop_srv_running: "Запущен · Порты 31313–31315, 20443",
      coop_srv_stopped: "Остановлен (запустится сам при нажатии «Начать охоту»)",
      coop_srv_missing: "Исполняемый файл сервера не найден в server/",
      coop_btn_start: "Запустить сервер",
      coop_btn_stop: "Остановить сервер",
      coop_lan_label: "IP для друзей:",
      coop_btn_copy: "Скопировать IP",
      coop_tip_refresh: "Обновить список сетевых адаптеров (Radmin VPN / Tailscale / ZeroTier / LAN)",
      coop_host_hint: "Сервер слушает все интерфейсы (0.0.0.0) одновременно — выберите любой найденный IP (Radmin VPN / Tailscale / ZeroTier / LAN) или введите свой вручную.",
      coop_ip_title: "IP-адрес сервера хоста",
      coop_ip_sub: "Введите LAN IP или IP из Radmin VPN / ZeroTier / Tailscale",
      coop_nick_title: "Имя охотника",
      coop_nick_sub: "Отображается в лобби и кооп-HUD (генерируется автоматически, если пусто)",
      coop_glow_title: "Обычный вид (без свечения фантома)",
      coop_glow_sub: "Сохраняет естественные цвета персонажа вместо яркого свечения фантома",
      coop_hk_lobby: "Лобби отряда",
      coop_hk_map: "Карта мира",
      coop_hk_ping: "Метка",
      coop_hk_freecam: "Свободная камера",
      toast_ip_copied: "IP скопирован в буфер обмена",
      toast_ips_refreshed: "Список сетевых интерфейсов обновлён",
      toast_srv_started: "Локальный сервер кооператива запущен",
      toast_srv_stopped: "Локальный сервер кооператива остановлен",
      toast_srv_failed: "Не удалось запустить сервер кооператива",
      shader_cache_title: "Кэш шейдеров Vulkan (5,761)",
      shader_cache_base: "Кэш шейдеров Vulkan",
      shader_cache_recipes_word: "рецептов",
      shader_cache_perms_word: "перм.",
      btn_prebake: "Прекомпиляция",
      btn_cancel_bake: "Отмена",
      btn_clear_cache: "Очистить кэш",
      updates_title: "Обновления порта (GitHub SHA-256)",
      updates_idle: "Проверка свежих релизов (сейвы, моды и bbport.ini сохраняются)",
      updates_checking: "Проверяем релизы на GitHub...",
      updates_up_to_date: "Установлена актуальная версия",
      updates_managed_rl: "Обновления управляются RecompLauncher",
      updates_avail: "Доступно обновление:",
      updates_done: "Обновление установлено — перезапустите лаунчер.",
      upd_tip_checking: "Проверка обновлений...",
      upd_tip_uptodate: "Актуальная версия",
      upd_tip_click: "Нажмите для обновления",
      upd_tip_failed: "Ошибка проверки · Повторить",
      btn_check_update: "Проверить",
      btn_update_now: "Обновить",
      upd_chan_stable: "Стабильная",
      upd_chan_beta: "Бета (Тест)",
      upd_chan_badge_beta: "Бета",
      safe_reset_title: "Безопасный сброс графики",
      safe_reset_sub: "Сбросить разрешение, апскейлер и ремастер-эффекты, если игра не запускается (сейвы не трогает)",
      btn_safe_reset: "Сбросить",
      dlc_title: "DLC The Old Hunters",
      dlc_status_checking: "Проверка издания и папки DLC...",
      dlc_status_builtin: "Встроено в издание Game of the Year",
      dlc_status_installed: "Обнаружено и готово",
      dlc_status_missing: "Не найдено - положите папку дампа DLC рядом с игрой или укажите её",
      btn_pick_dlc: "Выбрать папку DLC",
      btn_change_dlc: "Сменить папку",
      toast_dlc_ok: "DLC The Old Hunters найдено и подключено!",
      toast_dlc_invalid: "В выбранной папке не найден дамп DLC Bloodborne (нужна папка SPEXPANSIONDLC03 или param.sfo от DLC)",
      sfx_title: "Звуки меню Bloodborne",
      sfx_sub: "Декодируются локально из sprj_main_*.fsb с реверберацией каменного зала",
      bgm_title: "Эмбиент-музыка лаунчера",
      bgm_sub: "Декодируется локально из sprj_smain.fsb (Сон Охотника / Omen)",
      bgm_track_dream: "Сон Охотника",
      bgm_track_omen: "Omen (Главная тема)",
      lang_title: "Язык",
      game_lang_title: "Язык игры",
      game_lang_sub: "Любой из 21 официального языка текста и 8 озвучек Bloodborne независимо от региона копии",
      game_lang_text_lbl: "Текст",
      game_lang_voice_lbl: "Озвучка",
      game_lang_auto: "Авто (по умолчанию)",
      folders_title: "Служебные папки",
      folders_sub: "Быстрый доступ к сохранениям, логам крашей и папке игры",
      btn_saves: "Сейвы",
      btn_logs: "Логи",
      btn_change_game: "Папка игры",
      wiz_eyebrow: "ПЕРВЫЙ ЗАПУСК",
      wiz_title: "Добро пожаловать в Ярнам",
      wiz_desc: "Укажите папку с вашим дампом Bloodborne v1.09, где лежат eboot.bin и dvdroot_ps4/. Файлы самой игры в порт не включены.",
      wiz_no_folder: "Папка ещё не выбрана",
      wiz_choose: "Выбрать папку игры",
      wiz_skip: "Пропустить",
      toast_launching: "Запуск Bloodborne...",
      toast_cache_cleared: "Кэш шейдеров очищен",
      toast_safe_reset: "Настройки графики сброшены в безопасный режим",
      toast_need_game: "Сначала укажите папку с дампом Bloodborne v1.09 (eboot.bin)",
      toast_bake_done: "Все шейдеры скомпилированы!",
      thd_account_title: "Аккаунт The Hunter's Dream",
      thd_not_signed_in: "Вход не выполнен — для игры на thehuntersdream.com нужен вход через Discord",
      thd_signed_in_as: "Выполнен вход:",
      thd_waiting: "Ожидание подтверждения в браузере (Discord)...",
      thd_starting: "Запрос кода подтверждения у сервера...",
      thd_btn_signin: "Войти через Discord",
      thd_btn_signout: "Выйти",
      thd_btn_cancel: "Отмена",
      thd_code_label: "Код устройства:",
      thd_btn_copy_code: "Скопировать код",
      thd_btn_open_link: "Открыть страницу",
      thd_code_hint: "Введите этот код на открывшейся странице Discord — лаунчер завершит вход автоматически.",
      thd_server_title: "Адрес сервера",
      thd_server_sub: "Оставьте пустым для сервера по умолчанию (https://thehuntersdream.com)",
      thd_btn_check: "Проверить",
      thd_checking: "Проверка связи с сервером...",
      toast_thd_signed_in: "Вход в The Hunter's Dream выполнен",
      toast_thd_signed_out: "Выход из The Hunter's Dream выполнен",
      toast_thd_code_copied: "Код скопирован в буфер обмена",
      toast_need_thd_signin: "Сначала войдите через Discord для The Hunter's Dream",
      debug_env_nav: "Debug-переменные запуска",
      debug_env_eyebrow: "DEBUG ENV",
      debug_env_title: "Переменные окружения запуска",
      debug_env_apply: "Применять при запуске",
      debug_env_hint: "Впишите команды BB_* (по одной в строке или через пробел, напр. BB_GPU_SKIN_GBUF=0). Распознанные отмечаются зелёной галочкой, опечатки подсвечиваются красным и игнорируются при запуске.",
      debug_env_empty: "Переменные запуска не заданы. Введите команду BB_* выше для проверки.",
      debug_env_unrecognized: "Не распознано — будет проигнорировано при запуске",
      debug_env_syntax: "Ожидается формат КЛЮЧ=ЗНАЧЕНИЕ — будет проигнорировано",
      debug_env_dup: "Переопределяет значение выше",
      debug_env_fix: "Исправить:",
      debug_env_clear: "Очистить",
      debug_env_done: "Готово",
      debug_env_sum_none: "Нет активных переменных запуска",
      debug_env_sum_disabled: "На паузе (не применяются при запуске)",
      debug_env_sum_valid: "активно",
      debug_env_sum_invalid: "проигнорировано",
      debug_env_pill_active: "debug env активно",
      debug_env_pill_paused: "debug env на паузе",
      debug_env_pill_ignored: "ошибки",
      toast_debug_env_cleared: "Debug-переменные очищены",
    }
  };
  if (window.BB_LAUNCHER_EXTRA_LOCALES) {
    Object.assign(I18N, window.BB_LAUNCHER_EXTRA_LOCALES);
  }
  const LANG_BADGES = {
    en: "EN",
    ru: "RU",
    de: "DE",
    fr: "FR",
    es: "ES",
    it: "IT",
    "pt-BR": "BR",
    "pt-PT": "PT",
    pl: "PL",
    tr: "TR",
    ja: "JA",
    ko: "KO",
    "zh-CN": "简中",
    "zh-TW": "繁中",
  };

  function poolLabel(key) {
    if (key === "local_chalice") return tr("pool_local_chalice");
    if (key === "yharnam_together" || key === "seamless") return tr("pool_yharnam_together");
    if (key === "dream") return "The Hunter's Dream";
    return tr("pool_offline");
  }

  let state = {
    lang: "en",
    sfxEnabled: true,
    sfxVolume: 0.30,
    bgmEnabled: true,
    bgmVolume: 0.28,
    bgmTrack: "hunters_dream",
    gameValid: false,
  };
  const sfxBuffers = {};
  let lastHoverAt = 0;
  let wizardSkipped = false;
  let bakePollTimer = null;
  let bakeDoneHideTimer = null;
  let updPollTimer = null;
  let updSettleTimer = null;
  let updCheckStartedAt = 0;
  let lastUpdateInfo = null;
  let railUpdateMode = "checking"; // "checking" | "up-to-date" | "available" | "applying" | "error"

  // Ambient Launcher BGM Player (Hunter's Dream / Omen decoded locally from sprj_smain.fsb)
  // On minimal Linux installs missing GStreamer audio plugins, the C++ host sets
  // window.__BB_AUDIO_DISABLED = true so we never instantiate Audio/AudioContext (which
  // would crash or hang WebKitGTK's WebProcess on missing `autoaudiosink`).
  const audioBackendDisabled = !!window.__BB_AUDIO_DISABLED;
  const bgmAudio = audioBackendDisabled
    ? {
        paused: true,
        preload: "none",
        loop: false,
        volume: 0,
        currentTime: 0,
        src: "",
        play: () => Promise.resolve(),
        pause: () => {},
        addEventListener: () => {},
      }
    : new Audio();
  bgmAudio.preload = "auto";
  bgmAudio.loop = true;
  bgmAudio.volume = 1.0;
  // On Linux WebKitGTK, mutating HTMLAudioElement.volume calls GStreamer pulsesink's
  // pa_context_set_sink_input_volume(), which poisons WirePlumber's per-app saved volume
  // and drags down the Web Audio API SFX stream (-25 dB!). Routing BGM through a Web Audio
  // GainNode keeps HTMLAudioElement.volume pinned at 1.0 forever and runs sample-accurate
  // fades on the audio thread even after the launcher window is hidden.
  const isWebKitGtk = !!(window.webkit && window.webkit.messageHandlers);
  let bgmSourceNode = null;
  let bgmGainNode = null;
  let bgmMediaSourceFailed = false;
  let bgmLoadedTrack = "";
  let bgmLoadedUrl = "";
  let bgmLoopStart = 0;
  let bgmLoopEnd = 0;
  let bgmFadeInterval = null;
  let bgmFadeTimer = null;
  let bgmPendingGesture = false;

  bgmAudio.addEventListener("timeupdate", () => {
    if (bgmLoopEnd > bgmLoopStart + 2.0 && bgmAudio.currentTime >= bgmLoopEnd - 0.12) {
      bgmAudio.currentTime = bgmLoopStart;
    }
  });
  bgmAudio.addEventListener("play", () => updateBgmRailVisual());
  bgmAudio.addEventListener("pause", () => updateBgmRailVisual());

  function getTargetBgmVolume() {
    const v = Number(state.bgmVolume);
    return Math.max(0, Math.min(1, Number.isFinite(v) ? v : 0.28));
  }

  function ensureBgmGainNode() {
    if (audioBackendDisabled || !isWebKitGtk || bgmMediaSourceFailed) return null;
    if (bgmGainNode) return bgmGainNode;
    const ctx = ensureAudioCtx();
    if (!ctx) return null;
    try {
      bgmAudio.volume = 1.0;
      bgmSourceNode = ctx.createMediaElementSource(bgmAudio);
      bgmGainNode = ctx.createGain();
      bgmGainNode.gain.value = 0;
      bgmSourceNode.connect(bgmGainNode);
      bgmGainNode.connect(ctx.destination);
      return bgmGainNode;
    } catch (_) {
      bgmMediaSourceFailed = true;
      return null;
    }
  }

  function cancelBgmFade() {
    if (bgmFadeInterval) { clearInterval(bgmFadeInterval); bgmFadeInterval = null; }
    if (bgmFadeTimer) { clearTimeout(bgmFadeTimer); bgmFadeTimer = null; }
  }

  function setBgmVolumeImmediate(vol) {
    const clamped = Math.max(0, Math.min(1, vol));
    const gn = ensureBgmGainNode();
    if (gn && audioCtx) {
      const now = audioCtx.currentTime;
      gn.gain.cancelScheduledValues(now);
      gn.gain.setValueAtTime(clamped, now);
    } else {
      bgmAudio.volume = clamped;
    }
  }

  function updateBgmRailVisual() {
    const btn = document.getElementById("btn-bgm");
    if (!btn) return;
    btn.classList.toggle("muted", audioBackendDisabled || !state.bgmEnabled);
  }

  function closeAllDropdowns() {
    document.querySelectorAll(".bb-dropdown.open").forEach((el) => {
      el.classList.remove("open");
      const row = el.closest(".bb-setting-row");
      if (row) row.classList.remove("dd-row-open");
    });
    const lp = document.getElementById("lang-popover");
    const lw = document.getElementById("rail-lang-wrap");
    const lb = document.getElementById("btn-lang");
    if (lp) lp.classList.remove("open");
    if (lw) lw.classList.remove("popover-open");
    if (lb) lb.setAttribute("aria-expanded", "false");
  }

  function toggleDropdown(ddEl) {
    const wasOpen = ddEl.classList.contains("open");
    closeAllDropdowns();
    if (!wasOpen) {
      ddEl.classList.add("open");
      const row = ddEl.closest(".bb-setting-row");
      if (row) row.classList.add("dd-row-open");
    }
  }

  function fadeBgmVolume(targetVol, durationMs, onDone = null) {
    cancelBgmFade();
    const clampedTarget = Math.max(0, Math.min(1, targetVol));
    const gn = ensureBgmGainNode();
    if (gn && audioCtx) {
      if (audioCtx.state === "suspended") audioCtx.resume().catch(() => {});
      const now = audioCtx.currentTime;
      const cur = Number.isFinite(gn.gain.value) ? gn.gain.value : 0;
      if (typeof gn.gain.cancelAndHoldAtTime === "function") {
        try { gn.gain.cancelAndHoldAtTime(now); } catch (_) {
          gn.gain.cancelScheduledValues(now);
          gn.gain.setValueAtTime(cur, now);
        }
      } else {
        gn.gain.cancelScheduledValues(now);
        gn.gain.setValueAtTime(cur, now);
      }
      if (durationMs <= 16 || Math.abs(clampedTarget - cur) < 0.002) {
        gn.gain.setValueAtTime(clampedTarget, now);
        if (onDone) onDone();
        return;
      }
      gn.gain.linearRampToValueAtTime(clampedTarget, now + durationMs / 1000.0);
      if (onDone) {
        bgmFadeTimer = setTimeout(() => {
          bgmFadeTimer = null;
          onDone();
        }, durationMs + 20);
      }
      return;
    }

    // Fallback (Windows WebView2): use setInterval instead of requestAnimationFrame
    // so hiding the launcher window on Play never freezes the fade-out.
    const startVol = bgmAudio.volume;
    if (durationMs <= 16 || Math.abs(clampedTarget - startVol) < 0.002) {
      bgmAudio.volume = clampedTarget;
      if (onDone) onDone();
      return;
    }
    const t0 = performance.now();
    bgmFadeInterval = setInterval(() => {
      const k = Math.min(1, (performance.now() - t0) / durationMs);
      bgmAudio.volume = Math.max(0, Math.min(1, startVol + (clampedTarget - startVol) * k));
      if (k >= 1) {
        clearInterval(bgmFadeInterval);
        bgmFadeInterval = null;
        if (onDone) onDone();
      }
    }, 16);
  }

  function tryStartBgmPlayback(fadeMs = 1500) {
    if (audioBackendDisabled || !state.bgmEnabled || !bgmLoadedUrl) return;
    const targetVol = getTargetBgmVolume();
    if (targetVol <= 0.001) {
      cancelBgmFade();
      setBgmVolumeImmediate(0);
      if (!bgmAudio.paused) bgmAudio.pause();
      return;
    }
    ensureBgmGainNode();
    if (bgmAudio.paused) setBgmVolumeImmediate(0);
    const p = bgmAudio.play();
    if (p && typeof p.then === "function") {
      p.then(() => {
        bgmPendingGesture = false;
        fadeBgmVolume(targetVol, fadeMs);
        updateBgmRailVisual();
      }).catch(() => {
        // Autoplay policy fallback: start smoothly on the very first user gesture
        if (!bgmPendingGesture) {
          bgmPendingGesture = true;
          const unlock = () => {
            window.removeEventListener("pointerdown", unlock, true);
            window.removeEventListener("keydown", unlock, true);
            bgmPendingGesture = false;
            tryStartBgmPlayback(1200);
          };
          window.addEventListener("pointerdown", unlock, true);
          window.addEventListener("keydown", unlock, true);
        }
      });
    } else {
      fadeBgmVolume(targetVol, fadeMs);
      updateBgmRailVisual();
    }
  }

  function stopBgmPlayback(fadeMs = 260, onDone = null) {
    bgmPendingGesture = false;
    if (bgmAudio.paused) {
      cancelBgmFade();
      setBgmVolumeImmediate(0);
      updateBgmRailVisual();
      if (onDone) onDone();
      return;
    }
    fadeBgmVolume(0, fadeMs, () => {
      bgmAudio.pause();
      updateBgmRailVisual();
      if (onDone) onDone();
    });
  }

  // Web Audio API + Gothic Stone-Chamber Stereo Reverb (emulating Bloodborne's FMOD SFX Reverb)
  let audioCtx = null;
  let reverbConvolver = null;
  let reverbWetGain = null;
  let reverbDryGain = null;

  function initAudioGraph(ctx) {
    if (reverbConvolver) return;
    const sr = ctx.sampleRate || 48000;
    const decaySec = 1.35;
    const len = Math.floor(sr * decaySec);
    const ir = ctx.createBuffer(2, len, sr);
    const preDelay = Math.floor(sr * 0.014);
    for (let ch = 0; ch < 2; ++ch) {
      const data = ir.getChannelData(ch);
      let lp = 0;
      for (let i = preDelay; i < len; ++i) {
        const t = (i - preDelay) / (len - preDelay);
        const env = Math.pow(1.0 - t, 2.8);
        const white = (Math.random() * 2.0 - 1.0);
        lp = lp * 0.72 + white * 0.28;
        data[i] = lp * env;
      }
      const er = ch === 0 ? [0.019, 0.031, 0.047] : [0.023, 0.037, 0.053];
      er.forEach((sec, idx) => {
        const pos = Math.floor(sr * sec);
        if (pos < len) data[pos] += (0.42 - idx * 0.1) * (idx % 2 === 0 ? 1 : -1);
      });
    }

    reverbConvolver = ctx.createConvolver();
    reverbConvolver.buffer = ir;

    const wetLp = ctx.createBiquadFilter();
    wetLp.type = "lowpass";
    wetLp.frequency.value = 3600;

    reverbWetGain = ctx.createGain();
    reverbWetGain.gain.value = 0.34;
    reverbDryGain = ctx.createGain();
    reverbDryGain.gain.value = 0.88;

    reverbConvolver.connect(wetLp);
    wetLp.connect(reverbWetGain);
    reverbWetGain.connect(ctx.destination);
    reverbDryGain.connect(ctx.destination);
  }

  function ensureAudioCtx() {
    if (audioBackendDisabled) return null;
    if (!audioCtx) {
      const AC = window.AudioContext || window.webkitAudioContext;
      if (AC) {
        audioCtx = new AC();
        initAudioGraph(audioCtx);
      }
    }
    if (audioCtx && audioCtx.state === "suspended") audioCtx.resume().catch(() => {});
    return audioCtx;
  }

  function base64DataUriToArrayBuffer(uri) {
    const comma = uri.indexOf(",");
    const b64 = comma >= 0 ? uri.slice(comma + 1) : uri;
    const bin = atob(b64);
    const bytes = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; ++i) bytes[i] = bin.charCodeAt(i);
    return bytes.buffer;
  }

  function playFallbackTone(kind) {
    try {
      const ctx = ensureAudioCtx();
      if (!ctx) return;
      const osc = ctx.createOscillator();
      const gain = ctx.createGain();
      const now = ctx.currentTime;
      const vol = Math.max(0, Math.min(1, state.sfxVolume)) * 0.08;
      osc.type = "triangle";
      osc.frequency.setValueAtTime(kind === "hover" ? 420 : kind === "gamestart" ? 180 : 300, now);
      osc.frequency.exponentialRampToValueAtTime(kind === "hover" ? 280 : 120, now + (kind === "gamestart" ? 0.35 : 0.06));
      gain.gain.setValueAtTime(vol, now);
      gain.gain.exponentialRampToValueAtTime(0.0001, now + (kind === "gamestart" ? 0.4 : 0.07));
      osc.connect(gain);
      gain.connect(ctx.destination);
      osc.start(now);
      osc.stop(now + (kind === "gamestart" ? 0.42 : 0.08));
    } catch (_) {}
  }

  function playSfx(kind, onDone = null) {
    if (audioBackendDisabled || !state.sfxEnabled || state.sfxVolume <= 0.01) {
      if (onDone) onDone();
      return;
    }
    if (kind === "hover") {
      const now = performance.now();
      if (now - lastHoverAt < 50) return;
      lastHoverAt = now;
    }
    const ctx = ensureAudioCtx();
    const buf = sfxBuffers[kind];
    if (ctx && buf) {
      try {
        const src = ctx.createBufferSource();
        const gain = ctx.createGain();
        src.buffer = buf;
        gain.gain.value = Math.max(0, Math.min(1, Number(state.sfxVolume) || 0.30));
        src.connect(gain);
        if (reverbDryGain && reverbConvolver) {
          gain.connect(reverbDryGain);
          gain.connect(reverbConvolver);
        } else {
          gain.connect(ctx.destination);
        }
        if (onDone) {
          let fired = false;
          const finish = () => { if (!fired) { fired = true; onDone(); } };
          const tailExtraMs = kind === "gamestart" ? 550 : 120;
          src.onended = () => setTimeout(finish, tailExtraMs);
          setTimeout(finish, Math.ceil(buf.duration * 1000) + tailExtraMs + 150);
        }
        src.start(0);
        return;
      } catch (_) {}
    }
    playFallbackTone(kind);
    if (onDone) setTimeout(onDone, kind === "gamestart" ? 450 : 100);
  }

  function tr(key) {
    return (I18N[state.lang] && I18N[state.lang][key]) || I18N.en[key] || key;
  }

  let toastTimer = null;
  function showToast(msg) {
    const el = document.getElementById("toast");
    el.textContent = msg;
    el.classList.add("show");
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => el.classList.remove("show"), 2600);
  }

  let currentTab = "home";
  let modsPollTimer = null;
  let modsRefreshInFlight = false;
  let lastModsSig = "";

  function isModsTabActive() {
    return currentTab === "mods";
  }

  function computeModsSignature(s) {
    if (!s) return "";
    return JSON.stringify({
      d: s.modsDir || "",
      c: !!s.modsDirCustom,
      m: !!s.modsDirMissing,
      cfg: s.modsDirConfigured || "",
      mods: s.mods || [],
    });
  }

  async function refreshModsIfChanged() {
    if (!state || modsRefreshInFlight) return;
    modsRefreshInFlight = true;
    try {
      const res = await window.bbInvoke("listMods", {});
      if (!res || !Array.isArray(res.mods)) return;
      const nextSig = computeModsSignature(res);
      if (nextSig !== lastModsSig) {
        state.modsDir = res.modsDir;
        state.modsDirConfigured = res.modsDirConfigured;
        state.modsDirCustom = res.modsDirCustom;
        state.modsDirMissing = res.modsDirMissing;
        state.mods = res.mods;
        renderModsSection();
      }
    } catch (_) {
    } finally {
      modsRefreshInFlight = false;
    }
  }

  function syncModsAutoPoll() {
    const shouldPoll = isModsTabActive() && document.visibilityState !== "hidden";
    if (shouldPoll && !modsPollTimer) {
      modsPollTimer = setInterval(() => {
        if (isModsTabActive() && document.visibilityState !== "hidden") {
          refreshModsIfChanged();
        }
      }, 1500);
    } else if (!shouldPoll && modsPollTimer) {
      clearInterval(modsPollTimer);
      modsPollTimer = null;
    }
  }

  function switchTab(tabId, silent = false) {
    currentTab = tabId;
    document.querySelectorAll(".page").forEach((p) => p.classList.toggle("active", p.id === "tab-" + tabId));
    document.querySelectorAll(".rail-btn").forEach((b) => b.classList.toggle("active", b.dataset.tab === tabId));
    document.getElementById("hero-backdrop").classList.toggle("dimmed", tabId !== "home");
    closeAllDropdowns();
    if (!silent) playSfx("tab");
    if (tabId === "mods") {
      refreshModsIfChanged();
    }
    syncModsAutoPoll();
  }

  let thdPollTimer = null;
  let thdWasSigningIn = false;

  function renderThdState(thd) {
    if (!thd) return;
    const dot = document.getElementById("thd-auth-dot");
    const status = document.getElementById("thd-auth-status");
    const btn = document.getElementById("btn-thd-auth");
    const codeBox = document.getElementById("thd-code-box");
    const codeVal = document.getElementById("thd-code-val");
    const srvInp = document.getElementById("inp-thd-server");
    const chkBtn = document.getElementById("btn-thd-check");
    const chkStatus = document.getElementById("thd-check-status");

    const signedIn = !!thd.signedIn;
    const signingIn = !!thd.signingIn;
    const userCode = thd.userCode || "";
    const err = thd.error || "";

    if (dot) dot.classList.toggle("running", signedIn);
    if (status) {
      status.classList.remove("warn-note", "thd-ok-note");
      if (signingIn) {
        status.textContent = userCode ? tr("thd_waiting") : tr("thd_starting");
      } else if (signedIn) {
        status.textContent = `${tr("thd_signed_in_as")} ${thd.onlineId || ""}`;
        status.classList.add("thd-ok-note");
      } else if (err) {
        status.textContent = err;
        status.classList.add("warn-note");
      } else {
        status.textContent = tr("thd_not_signed_in");
      }
    }
    if (btn) {
      btn.disabled = false;
      if (signingIn) {
        btn.textContent = tr("thd_btn_cancel");
        btn.classList.add("danger");
        btn.classList.remove("accent");
      } else if (signedIn) {
        btn.textContent = tr("thd_btn_signout");
        btn.classList.add("danger");
        btn.classList.remove("accent");
      } else {
        btn.textContent = tr("thd_btn_signin");
        btn.classList.remove("danger");
        btn.classList.add("accent");
      }
    }
    if (codeBox && codeVal) {
      const showCode = signingIn && !!userCode;
      codeBox.classList.toggle("hidden", !showCode);
      if (showCode) codeVal.textContent = userCode;
    }
    if (srvInp && document.activeElement !== srvInp) {
      srvInp.value = thd.server || "";
    }
    if (chkBtn) chkBtn.disabled = !!thd.checking;
    if (chkStatus) {
      chkStatus.classList.remove("warn-note", "thd-ok-note");
      if (thd.checking) {
        chkStatus.textContent = tr("thd_checking");
      } else if (thd.checkDone) {
        chkStatus.textContent = thd.checkDetail || tr("thd_server_sub");
        chkStatus.classList.add(thd.checkOk ? "thd-ok-note" : "warn-note");
      } else {
        chkStatus.textContent = tr("thd_server_sub");
      }
    }

    if (signingIn || thd.checking) {
      ensureThdPolling();
    } else if (thdPollTimer) {
      clearInterval(thdPollTimer);
      thdPollTimer = null;
    }
  }

  function ensureThdPolling() {
    if (thdPollTimer) return;
    thdPollTimer = setInterval(async () => {
      try {
        const thd = await window.bbInvoke("thdPoll", {});
        state.thd = thd;
        const finishedSignIn = thdWasSigningIn && !thd.signingIn;
        thdWasSigningIn = !!thd.signingIn;
        renderThdState(thd);
        if (finishedSignIn && thd.signedIn) {
          playSfx("select");
          showToast(`${tr("toast_thd_signed_in")}: ${thd.onlineId || ""}`);
          state = await window.bbInvoke("getState", {});
          renderState();
        } else if (finishedSignIn && thd.error) {
          playSfx("cancel");
        }
      } catch (_) {}
    }, 500);
  }

  function applyTranslations() {
    document.querySelectorAll("[data-i18n]").forEach((el) => {
      el.textContent = tr(el.dataset.i18n);
    });
    document.querySelectorAll("[data-i18n-title]").forEach((el) => {
      el.title = tr(el.dataset.i18nTitle);
    });
    document.querySelectorAll("[data-i18n-aria]").forEach((el) => {
      el.setAttribute("aria-label", tr(el.dataset.i18nAria));
    });
    const langBtn = document.getElementById("btn-lang");
    if (langBtn) {
      langBtn.textContent = LANG_BADGES[state.lang] || state.lang.toUpperCase();
    }
    document.querySelectorAll("#lang-popover .lang-opt").forEach((opt) => {
      opt.classList.toggle("active", opt.dataset.lang === state.lang);
    });
    if (lastUpdateInfo) {
      renderUpdate(lastUpdateInfo);
    } else {
      setRailUpdateState(railUpdateMode, tr("upd_tip_checking"));
    }
  }

  function renderState() {
    applyTranslations();
    document.getElementById("ver-badge").textContent = state.version || "v1.2.8";
    document.getElementById("hero-title").textContent = state.gameValid ? tr("hero_ready") : tr("hero_setup");

    // Show First-Time Setup Wizard automatically if game folder is not valid & not skipped
    const wiz = document.getElementById("setup-wizard");
    wiz.classList.toggle("hidden", state.gameValid || wizardSkipped);
    document.getElementById("wiz-path").textContent = state.gameDir || tr("wiz_no_folder");

    const enabledMods = (state.mods || []).filter((m) => m.enabled).length;
    document.getElementById("home-mods-val").textContent =
      enabledMods > 0 ? `${enabledMods} / ${state.mods.length}` : "0";

    const rawPool = state.onlinePool || "offline";
    const poolKey = rawPool === "seamless" ? "yharnam_together" : rawPool;
    document.getElementById("home-online-val").textContent =
      poolKey === "yharnam_together"
        ? tr("home_pool_coop")
        : poolKey === "dream"
          ? "Hunter's Dream"
          : poolKey === "local_chalice"
            ? tr("home_pool_chalice")
            : tr("pool_offline");
    document.getElementById("dd-online-label").textContent = poolLabel(poolKey);
    document.querySelectorAll("#dd-online-menu .bb-dd-item").forEach((item) => {
      item.classList.toggle("selected", item.dataset.val === poolKey);
    });

    // Strict 2-way sync between Online Mode and Built-in Patches toggles (mutually exclusive).
    const externalDream = poolKey === "dream";
    const chaliceChk = document.getElementById("chk-builtin-chalice");
    const chaliceRow = document.getElementById("row-builtin-chalice");
    const chaliceSub = document.getElementById("builtin-chalice-sub");
    if (chaliceChk && chaliceRow && chaliceSub) {
      chaliceChk.disabled = externalDream;
      chaliceChk.checked = poolKey === "local_chalice";
      chaliceRow.classList.toggle("disabled", externalDream);
      chaliceSub.classList.toggle("warn-note", externalDream);
      chaliceSub.textContent = externalDream
        ? tr("builtin_chalice_disabled")
        : tr("builtin_chalice_sub");
    }
    const coopChk = document.getElementById("chk-builtin-coop");
    const coopRow = document.getElementById("row-builtin-coop");
    const coopSub = document.getElementById("builtin-coop-sub");
    if (coopChk && coopRow && coopSub) {
      coopChk.disabled = externalDream;
      coopChk.checked = poolKey === "yharnam_together";
      coopRow.classList.toggle("disabled", externalDream);
      coopSub.classList.toggle("warn-note", externalDream);
      coopSub.textContent = externalDream
        ? tr("builtin_coop_disabled")
        : tr("builtin_coop_sub");
    }
    const lampChk = document.getElementById("chk-builtin-lamp");
    if (lampChk) {
      lampChk.checked = Boolean(state.lampBonfireMode);
    }
    const urnIncenseChk = document.getElementById("chk-builtin-urn-incense");
    if (urnIncenseChk) {
      urnIncenseChk.checked = Boolean(state.urnIncenseFix);
    }

    // Yharnam Together Co-op Panel inside Online tab
    const coopPanel = document.getElementById("coop-panel");
    if (coopPanel) {
      const showCoop = poolKey === "yharnam_together";
      coopPanel.classList.toggle("hidden", !showCoop);
      const coopMode = state.coopMode === "join" ? "join" : "host";
      const btnHost = document.getElementById("btn-coop-mode-host");
      const btnJoin = document.getElementById("btn-coop-mode-join");
      if (btnHost) btnHost.classList.toggle("active", coopMode === "host");
      if (btnJoin) btnJoin.classList.toggle("active", coopMode === "join");

      const hostBox = document.getElementById("coop-host-box");
      const joinBox = document.getElementById("coop-join-box");
      if (hostBox) hostBox.classList.toggle("hidden", coopMode !== "host");
      if (joinBox) joinBox.classList.toggle("hidden", coopMode !== "join");

      const srvDot = document.getElementById("coop-srv-dot");
      const srvStatus = document.getElementById("coop-srv-status");
      const srvBtn = document.getElementById("btn-coop-server");
      const srvAvail = !!state.coopServerAvailable;
      const srvRunning = !!state.coopServerRunning;
      if (srvDot) srvDot.classList.toggle("running", srvRunning);
      if (srvStatus) {
        srvStatus.textContent = !srvAvail
          ? tr("coop_srv_missing")
          : srvRunning
            ? tr("coop_srv_running")
            : tr("coop_srv_stopped");
      }
      if (srvBtn) {
        srvBtn.disabled = !srvAvail;
        srvBtn.textContent = srvRunning ? tr("coop_btn_stop") : tr("coop_btn_start");
        srvBtn.classList.toggle("danger", srvRunning);
        srvBtn.classList.toggle("accent", !srvRunning);
      }
      const hostIps = Array.isArray(state.coopHostIps) ? state.coopHostIps : [];
      const fallbackHostIp = (hostIps[0] && hostIps[0].ip) || state.coopLanIp || "127.0.0.1";
      const activeHostIp = (state.coopHostIp && state.coopHostIp.trim()) || fallbackHostIp;
      const hostIpInput = document.getElementById("inp-coop-host-ip");
      if (hostIpInput && document.activeElement !== hostIpInput) {
        hostIpInput.value = activeHostIp;
      }
      const chipsWrap = document.getElementById("coop-ip-chips");
      if (chipsWrap) {
        chipsWrap.innerHTML = "";
        hostIps.forEach((entry) => {
          const btn = document.createElement("button");
          btn.type = "button";
          btn.className = "coop-ip-chip" + (entry.ip === activeHostIp ? " active" : "");
          btn.title = entry.iface ? `${entry.label} (${entry.iface})` : entry.label;
          const tagSpan = document.createElement("span");
          tagSpan.className = "chip-tag";
          tagSpan.textContent = entry.label;
          const sepSpan = document.createElement("span");
          sepSpan.textContent = "·";
          const addrSpan = document.createElement("span");
          addrSpan.className = "chip-addr";
          addrSpan.textContent = entry.ip;
          btn.appendChild(tagSpan);
          btn.appendChild(sepSpan);
          btn.appendChild(addrSpan);
          btn.addEventListener("click", async () => {
            playSfx("select");
            if (hostIpInput) hostIpInput.value = entry.ip;
            state = await window.bbInvoke("setCoopSettings", { coopHostIp: entry.ip });
            renderState();
          });
          chipsWrap.appendChild(btn);
        });
      }

      const ipInput = document.getElementById("inp-coop-ip");
      if (ipInput && document.activeElement !== ipInput) {
        ipInput.value = state.coopServerIp || "";
      }
      const nickInput = document.getElementById("inp-coop-nick");
      if (nickInput && document.activeElement !== nickInput) {
        nickInput.value = state.coopNickname || "";
      }
      const glowChk = document.getElementById("chk-coop-no-glow");
      if (glowChk) glowChk.checked = state.coopNoPhantomGlow !== false;
    }

    // The Hunter's Dream Panel inside Online tab
    const thdPanel = document.getElementById("thd-panel");
    if (thdPanel) {
      thdPanel.classList.toggle("hidden", poolKey !== "dream");
      renderThdState(state.thd || {});
    }

    const totalShaders = Math.max(1, state.shaderTotal || 5761);
    const shaderCount = state.shaderCount || 0;
    const recipeCount = state.recipeCount || 0;
    const recipeStages = state.recipeStages || 0;
    const recipePsos = state.recipePsos || 0;
    const fmtNum = (n) => Number(n || 0).toLocaleString("en-US");
    const ruRecipeWord = (n) => {
      const m100 = Math.abs(n) % 100;
      const m10 = m100 % 10;
      if (m100 >= 11 && m100 <= 19) return "рецептов";
      if (m10 === 1) return "рецепт";
      if (m10 >= 2 && m10 <= 4) return "рецепта";
      return "рецептов";
    };
    const pct = Math.min(100, Math.round((shaderCount / totalShaders) * 100));
    const titleEl = document.getElementById("shader-cache-title");
    const recWord = state.lang === "ru" ? ruRecipeWord(recipeCount) : tr("shader_cache_recipes_word");
    const permsWord = tr("shader_cache_perms_word");
    if (titleEl) {
      if (recipeCount > 0) {
        titleEl.textContent = `${tr("shader_cache_base")} (${fmtNum(totalShaders)} + ${fmtNum(recipeCount)} ${recWord})`;
      } else {
        titleEl.textContent = tr("shader_cache_title");
      }
    }
    document.getElementById("home-shader-val").textContent =
      recipeCount > 0
        ? `${pct}% (${fmtNum(shaderCount)} + ${fmtNum(recipeCount)})`
        : `${pct}% (${fmtNum(shaderCount)})`;
    document.getElementById("shader-cache-sub").textContent =
      recipeCount > 0
        ? `${shaderCount} / ${totalShaders} (${pct}%) · +${fmtNum(recipeCount)} ${recWord} (${fmtNum(recipeStages)} ${permsWord}, ${fmtNum(recipePsos)} PSO)`
        : `${shaderCount} / ${totalShaders} (${pct}%)`;
    document.getElementById("home-path-val").textContent = state.gameDir || "—";

    const dlcRow = document.getElementById("row-dlc-status");
    const dlcSub = document.getElementById("dlc-status-sub");
    const dlcBtn = document.getElementById("btn-pick-dlc");
    if (dlcRow && dlcSub && dlcBtn) {
      const ds = state.dlcStatus || "unknown";
      const tid = state.gameTitleId || "";
      dlcRow.classList.toggle("hidden", !state.gameValid || ds === "unknown");
      if (ds === "builtin") {
        dlcSub.textContent = tid ? `${tr("dlc_status_builtin")} (${tid})` : tr("dlc_status_builtin");
        dlcBtn.classList.add("hidden");
      } else if (ds === "installed") {
        const suffix = [tid, state.dlcLabel].filter(Boolean).join(" · ");
        dlcSub.textContent = suffix ? `${tr("dlc_status_installed")} (${suffix})` : tr("dlc_status_installed");
        dlcBtn.textContent = tr("btn_change_dlc");
        dlcBtn.classList.remove("hidden");
      } else if (ds === "missing") {
        dlcSub.textContent = tid ? `${tr("dlc_status_missing")} (${tid})` : tr("dlc_status_missing");
        dlcBtn.textContent = tr("btn_pick_dlc");
        dlcBtn.classList.remove("hidden");
      }
    }

    const sfxPct = Math.round((state.sfxVolume ?? 0.30) * 100);
    document.getElementById("chk-online-upnp").checked = !!state.onlineUpnp;
    document.getElementById("chk-sfx-on").checked = !!state.sfxEnabled;
    document.getElementById("rng-sfx-vol").value = sfxPct;
    document.getElementById("val-sfx-vol").textContent = `${sfxPct}%`;
    document.getElementById("btn-sfx").classList.toggle("muted", audioBackendDisabled || !state.sfxEnabled);

    const bgmTrack = state.bgmTrack === "omen" ? "omen" : "hunters_dream";
    const bgmPct = Math.round((state.bgmVolume ?? 0.28) * 100);
    document.getElementById("chk-bgm-on").checked = !!state.bgmEnabled;
    document.getElementById("rng-bgm-vol").value = bgmPct;
    document.getElementById("val-bgm-vol").textContent = `${bgmPct}%`;
    document.getElementById("dd-bgm-label").textContent =
      bgmTrack === "omen" ? tr("bgm_track_omen") : tr("bgm_track_dream");
    document.querySelectorAll("#dd-bgm-menu .bb-dd-item").forEach((item) => {
      item.classList.toggle("selected", item.dataset.val === bgmTrack);
    });
    const updChan = state.updateChannel === "beta" ? "beta" : "stable";
    const ddUpdLbl = document.getElementById("dd-update-channel-label");
    if (ddUpdLbl) {
      ddUpdLbl.textContent = updChan === "beta" ? tr("upd_chan_beta") : tr("upd_chan_stable");
    }
    document.querySelectorAll("#dd-update-channel-menu .bb-dd-item").forEach((item) => {
      item.classList.toggle("selected", item.dataset.val === updChan);
    });
    const ddUpdEl = document.getElementById("dd-update-channel");
    if (ddUpdEl) {
      ddUpdEl.classList.toggle("hidden", !!state.managedByRecompLauncher);
    }
    const syncLangDd = (menuId, labelId, val) => {
      const code = val || "auto";
      let matchedText = tr("game_lang_auto");
      document.querySelectorAll(`#${menuId} .bb-dd-item`).forEach((item) => {
        const isSel = item.dataset.val === code;
        item.classList.toggle("selected", isSel);
        if (isSel) matchedText = item.textContent;
      });
      const lbl = document.getElementById(labelId);
      if (lbl) lbl.textContent = matchedText;
    };
    syncLangDd("dd-game-text-lang-menu", "dd-game-text-lang-label", state.gameTextLang);
    syncLangDd("dd-game-voice-lang-menu", "dd-game-voice-lang-label", state.gameVoiceLang);
    updateBgmRailVisual();
    renderModsSection();
    renderDebugEnvIndicators();
  }

  // ---- Debug Launch Environment Variables (Modal + Live Validation against bb_env_vars.def) ----
  let debugCatalog = null;
  let debugCatalogMap = null;
  let debugSaveTimer = null;
  let debugDirty = false;
  let debugAcItems = [];
  let debugAcIndex = -1;

  const CYR_TO_LAT = {
    "А": "A", "В": "B", "С": "C", "Е": "E", "Н": "H", "К": "K", "М": "M",
    "О": "O", "Р": "P", "Т": "T", "Х": "X", "У": "Y", "І": "I", "П": "D",
    "Д": "D", "Г": "G", "Л": "L", "З": "Z", "Ф": "F", "Б": "B", "И": "I",
    "Й": "I"
  };

  function normalizeEnvForFuzzy(s) {
    let out = "";
    for (const ch of String(s || "").toUpperCase()) {
      out += CYR_TO_LAT[ch] || ch;
    }
    return out;
  }

  function levenshtein(a, b) {
    const m = a.length, n = b.length;
    if (m === 0) return n;
    if (n === 0) return m;
    const prev = new Array(n + 1);
    const curr = new Array(n + 1);
    for (let j = 0; j <= n; j++) prev[j] = j;
    for (let i = 1; i <= m; i++) {
      curr[0] = i;
      const ai = a.charCodeAt(i - 1);
      for (let j = 1; j <= n; j++) {
        const cost = ai === b.charCodeAt(j - 1) ? 0 : 1;
        curr[j] = Math.min(prev[j] + 1, curr[j - 1] + 1, prev[j - 1] + cost);
      }
      for (let j = 0; j <= n; j++) prev[j] = curr[j];
    }
    return prev[n];
  }

  function suggestClosestEnvVar(rawKey) {
    if (!debugCatalog || !debugCatalog.length || !rawKey) return null;
    const norm = normalizeEnvForFuzzy(rawKey);
    if (debugCatalogMap && debugCatalogMap.has(norm)) return norm;
    const normTokens = norm.split("_").filter((t) => t && t !== "BB");
    let bestName = null;
    let bestScore = Infinity;
    for (const item of debugCatalog) {
      const cand = item.name;
      const dist = levenshtein(norm, cand);
      const candTokens = cand.split("_").filter((t) => t && t !== "BB");
      let shared = 0;
      for (const t of normTokens) {
        if (candTokens.includes(t)) shared++;
      }
      const tokenBonus = shared * 1.6;
      const score = dist - tokenBonus;
      const maxDist = Math.max(3, Math.floor(Math.max(norm.length, cand.length) * 0.42));
      if ((dist <= maxDist || shared >= 2) && score < bestScore) {
        bestScore = score;
        bestName = cand;
      }
    }
    return bestName;
  }

  function parseDebugEnvTokens(rawText) {
    const entries = [];
    const text = String(rawText || "");
    const lines = text.split(/\r?\n/);
    let offset = 0;
    const seenValid = new Map();

    for (let li = 0; li < lines.length; li++) {
      const line = lines[li];
      const lineStart = offset;
      offset += line.length + 1;

      let i = 0;
      while (i < line.length && /\s/.test(line[i])) i++;
      if (i >= line.length || line[i] === "#") continue;

      if (line.slice(i, i + 7) === "export ") {
        i += 7;
        while (i < line.length && /\s/.test(line[i])) i++;
        if (i >= line.length || line[i] === "#") continue;
      }

      while (i < line.length) {
        while (i < line.length && /\s/.test(line[i])) i++;
        if (i >= line.length || line[i] === "#") break;

        const tokStart = i;
        let quote = "";
        let tok = "";
        while (i < line.length) {
          const c = line[i];
          if (quote) {
            if (c === quote) {
              quote = "";
              tok += c;
            } else if (c === "\\" && quote === '"' && i + 1 < line.length) {
              tok += line[i + 1];
              i++;
            } else {
              tok += c;
            }
            i++;
          } else {
            if (/\s/.test(c)) break;
            if (c === "#" && !tok) {
              i = line.length;
              break;
            }
            if (c === '"' || c === "'") quote = c;
            tok += c;
            i++;
          }
        }
        const tokEnd = i;
        if (!tok) continue;

        const eq = tok.indexOf("=");
        if (eq <= 0 || eq >= tok.length - 1) {
          const keyGuess = eq > 0 ? tok.slice(0, eq) : tok;
          entries.push({
            raw: tok,
            key: keyGuess,
            value: "",
            status: "syntax",
            suggestion: suggestClosestEnvVar(keyGuess),
            start: lineStart + tokStart,
            end: lineStart + tokEnd,
          });
          continue;
        }
        const key = tok.slice(0, eq);
        let val = tok.slice(eq + 1);
        if (val.length >= 2 && ((val.startsWith('"') && val.endsWith('"')) || (val.startsWith("'") && val.endsWith("'")))) {
          val = val.slice(1, -1);
        }
        const meta = debugCatalogMap ? debugCatalogMap.get(key) : null;
        if (meta && val.length > 0) {
          const dup = seenValid.has(key);
          seenValid.set(key, true);
          entries.push({
            raw: tok,
            key,
            value: val,
            status: "valid",
            desc: meta.desc,
            kind: meta.kind,
            duplicate: dup,
            start: lineStart + tokStart,
            end: lineStart + tokEnd,
          });
        } else {
          entries.push({
            raw: tok,
            key,
            value: val,
            status: val.length === 0 ? "syntax" : "unrecognized",
            suggestion: suggestClosestEnvVar(key),
            start: lineStart + tokStart,
            end: lineStart + tokEnd,
          });
        }
      }
    }
    return entries;
  }

  async function ensureDebugCatalog() {
    if (debugCatalog) return;
    try {
      const res = await window.bbInvoke("getDebugEnvCatalog", {});
      debugCatalog = Array.isArray(res && res.vars) ? res.vars : [];
      debugCatalogMap = new Map();
      for (const v of debugCatalog) {
        debugCatalogMap.set(v.name, v);
      }
    } catch (_) {
      debugCatalog = [];
      debugCatalogMap = new Map();
    }
  }

  function renderDebugEnvIndicators(overrideCounts = null) {
    const enabled = state.debugEnvEnabled !== false;
    const vCount = overrideCounts ? overrideCounts.valid : (state.debugEnvValidCount || 0);
    const iCount = overrideCounts ? overrideCounts.invalid : (state.debugEnvInvalidCount || 0);

    const railBtn = document.getElementById("btn-debug-env");
    const railDot = document.getElementById("rail-debug-dot");
    const railTip = document.getElementById("rail-debug-tip");
    if (railBtn && railDot) {
      railBtn.classList.toggle("has-valid", enabled && vCount > 0);
      railBtn.classList.toggle("has-invalid", enabled && iCount > 0);
      railDot.classList.toggle("hidden", !(enabled && (vCount > 0 || iCount > 0)));
      railDot.classList.toggle("warn", enabled && iCount > 0 && vCount === 0);
    }
    if (railTip) {
      if (vCount > 0 || iCount > 0) {
        const parts = [];
        if (vCount > 0) parts.push(`✓ ${vCount} ${tr("debug_env_sum_valid")}`);
        if (iCount > 0) parts.push(`✗ ${iCount} ${tr("debug_env_sum_invalid")}`);
        railTip.textContent = `${tr("debug_env_nav")} (${enabled ? parts.join(" · ") : tr("debug_env_pill_paused")})`;
      } else {
        railTip.textContent = tr("debug_env_nav");
      }
    }

    const homePill = document.getElementById("btn-home-debug-pill");
    if (homePill) {
      const showPill = vCount > 0 || iCount > 0;
      homePill.classList.toggle("hidden", !showPill);
      homePill.classList.toggle("has-warn", enabled && iCount > 0);
      homePill.classList.toggle("disabled-state", !enabled);
      if (showPill) {
        if (!enabled) {
          homePill.textContent = `>_  ${tr("debug_env_pill_paused")} (${vCount})`;
        } else {
          const bits = [];
          if (vCount > 0) bits.push(`✓ ${vCount} ${tr("debug_env_pill_active")}`);
          if (iCount > 0) bits.push(`✗ ${iCount} ${tr("debug_env_pill_ignored")}`);
          homePill.textContent = `>_  ${bits.join("  ·  ")}`;
        }
      }
    }
  }

  function renderDebugEnvModalContent() {
    const ta = document.getElementById("txt-debug-env");
    const chk = document.getElementById("chk-debug-env-on");
    const listEl = document.getElementById("debug-env-list");
    const sumEl = document.getElementById("debug-env-summary");
    if (!ta || !listEl || !sumEl) return;

    const enabled = chk ? chk.checked : true;
    const entries = parseDebugEnvTokens(ta.value);
    const uniqueValid = new Set();
    let invalidCount = 0;

    listEl.innerHTML = "";
    if (entries.length === 0) {
      const empty = document.createElement("div");
      empty.className = "debug-parsed-empty";
      empty.textContent = tr("debug_env_empty");
      listEl.appendChild(empty);
    } else {
      for (const item of entries) {
        if (item.status === "valid") uniqueValid.add(item.key);
        else invalidCount++;

        const row = document.createElement("div");
        row.className = "debug-row " + (item.status === "valid" ? "valid" : "invalid") + (!enabled ? " is-disabled" : "");

        const main = document.createElement("div");
        main.className = "debug-row-main";

        const badge = document.createElement("span");
        badge.className = "debug-badge";
        badge.textContent = item.status === "valid" ? "✓" : "✗";
        main.appendChild(badge);

        const body = document.createElement("div");
        body.className = "debug-row-body";

        const expr = document.createElement("div");
        expr.className = "debug-row-expr";
        expr.textContent = item.status === "valid" ? `${item.key}=${item.value}` : item.raw;
        body.appendChild(expr);

        const sub = document.createElement("div");
        sub.className = "debug-row-sub";
        if (item.status === "valid") {
          sub.textContent = item.duplicate
            ? `${tr("debug_env_dup")} · ${item.desc || ""}`
            : (item.desc || "");
        } else if (item.status === "syntax") {
          sub.textContent = tr("debug_env_syntax");
        } else {
          sub.textContent = tr("debug_env_unrecognized");
        }
        body.appendChild(sub);
        main.appendChild(body);
        row.appendChild(main);

        const actions = document.createElement("div");
        actions.className = "debug-row-actions";

        if (item.status !== "valid" && item.suggestion) {
          const fixBtn = document.createElement("button");
          fixBtn.type = "button";
          fixBtn.className = "debug-fix-btn";
          const fixedVal = item.value || "0";
          const replacement = `${item.suggestion}=${fixedVal}`;
          fixBtn.textContent = `${tr("debug_env_fix")} ${item.suggestion}`;
          fixBtn.title = replacement;
          fixBtn.addEventListener("click", () => {
            playSfx("select");
            const cur = ta.value;
            ta.value = cur.slice(0, item.start) + replacement + cur.slice(item.end);
            scheduleDebugEnvSave();
            renderDebugEnvModalContent();
            ta.focus();
          });
          actions.appendChild(fixBtn);
        }

        const delBtn = document.createElement("button");
        delBtn.type = "button";
        delBtn.className = "debug-del-btn";
        delBtn.textContent = "×";
        delBtn.addEventListener("click", () => {
          playSfx("click");
          const cur = ta.value;
          let s = item.start;
          let e = item.end;
          while (e < cur.length && (cur[e] === " " || cur[e] === "\t")) e++;
          if (e < cur.length && cur[e] === "\n" && (s === 0 || cur[s - 1] === "\n")) e++;
          ta.value = (cur.slice(0, s) + cur.slice(e)).replace(/\n{3,}/g, "\n\n").trim();
          scheduleDebugEnvSave();
          renderDebugEnvModalContent();
        });
        actions.appendChild(delBtn);

        row.appendChild(actions);
        listEl.appendChild(row);
      }
    }

    const validCount = uniqueValid.size;
    sumEl.innerHTML = "";
    if (!enabled && (validCount > 0 || invalidCount > 0)) {
      const sp = document.createElement("span");
      sp.className = "muted";
      sp.textContent = tr("debug_env_sum_disabled");
      sumEl.appendChild(sp);
    } else if (validCount === 0 && invalidCount === 0) {
      const sp = document.createElement("span");
      sp.className = "muted";
      sp.textContent = tr("debug_env_sum_none");
      sumEl.appendChild(sp);
    } else {
      if (validCount > 0) {
        const ok = document.createElement("span");
        ok.className = "ok";
        ok.textContent = `✓ ${validCount} ${tr("debug_env_sum_valid")}`;
        sumEl.appendChild(ok);
      }
      if (invalidCount > 0) {
        const bad = document.createElement("span");
        bad.className = "bad";
        bad.textContent = `✗ ${invalidCount} ${tr("debug_env_sum_invalid")}`;
        sumEl.appendChild(bad);
      }
    }
    renderDebugEnvIndicators({ valid: validCount, invalid: invalidCount });
  }

  function hideDebugAutocomplete() {
    const ac = document.getElementById("debug-env-ac");
    if (ac) ac.classList.add("hidden");
    debugAcItems = [];
    debugAcIndex = -1;
  }

  function getActiveTokenRange(ta) {
    const pos = ta.selectionStart || 0;
    const text = ta.value;
    let start = pos;
    while (start > 0 && !/[\s]/.test(text[start - 1])) start--;
    let end = pos;
    while (end < text.length && !/[\s]/.test(text[end])) end++;
    return { start, end, token: text.slice(start, end) };
  }

  function applyAutocompleteItem(item) {
    const ta = document.getElementById("txt-debug-env");
    if (!ta || !item) return;
    const { start, end, token } = getActiveTokenRange(ta);
    const eq = token.indexOf("=");
    const suffix = eq >= 0 ? token.slice(eq) : "=";
    const inserted = item.name + suffix;
    ta.value = ta.value.slice(0, start) + inserted + ta.value.slice(end);
    const caret = start + inserted.length;
    ta.setSelectionRange(caret, caret);
    hideDebugAutocomplete();
    scheduleDebugEnvSave();
    renderDebugEnvModalContent();
    ta.focus();
  }

  function updateDebugAutocomplete() {
    const ta = document.getElementById("txt-debug-env");
    const ac = document.getElementById("debug-env-ac");
    if (!ta || !ac || !debugCatalog || !debugCatalog.length) return;
    const { token } = getActiveTokenRange(ta);
    if (!token || token.startsWith("#") || token.includes("=")) {
      hideDebugAutocomplete();
      return;
    }
    const q = normalizeEnvForFuzzy(token);
    if (q.length < 2) {
      hideDebugAutocomplete();
      return;
    }
    const prefixHits = [];
    const subHits = [];
    for (const v of debugCatalog) {
      if (v.name.startsWith(q)) prefixHits.push(v);
      else if (v.name.includes(q)) subHits.push(v);
    }
    const matches = prefixHits.concat(subHits).slice(0, 8);
    if (matches.length === 0 || (matches.length === 1 && matches[0].name === q)) {
      hideDebugAutocomplete();
      return;
    }
    debugAcItems = matches;
    debugAcIndex = 0;
    ac.innerHTML = "";
    matches.forEach((m, idx) => {
      const btn = document.createElement("button");
      btn.type = "button";
      btn.className = "debug-ac-item" + (idx === 0 ? " active" : "");
      const nm = document.createElement("span");
      nm.className = "debug-ac-name";
      nm.textContent = m.name;
      const ds = document.createElement("span");
      ds.className = "debug-ac-desc";
      ds.textContent = m.desc || "";
      btn.appendChild(nm);
      btn.appendChild(ds);
      btn.addEventListener("mousedown", (e) => {
        e.preventDefault();
        playSfx("select");
        applyAutocompleteItem(m);
      });
      ac.appendChild(btn);
    });
    ac.classList.remove("hidden");
  }

  function scheduleDebugEnvSave() {
    debugDirty = true;
    if (debugSaveTimer) clearTimeout(debugSaveTimer);
    debugSaveTimer = setTimeout(() => { flushDebugEnvSave(); }, 220);
  }

  async function flushDebugEnvSave() {
    if (debugSaveTimer) {
      clearTimeout(debugSaveTimer);
      debugSaveTimer = null;
    }
    if (!debugDirty) return;
    debugDirty = false;
    const ta = document.getElementById("txt-debug-env");
    const chk = document.getElementById("chk-debug-env-on");
    if (!ta) return;
    state = await window.bbInvoke("setDebugEnv", {
      raw: ta.value,
      enabled: chk ? !!chk.checked : true,
    });
    renderDebugEnvIndicators();
  }

  async function openDebugEnvModal() {
    playSfx("click");
    const modal = document.getElementById("debug-env-modal");
    const ta = document.getElementById("txt-debug-env");
    const chk = document.getElementById("chk-debug-env-on");
    if (!modal || !ta) return;
    await ensureDebugCatalog();
    ta.value = state.debugEnvRaw || "";
    if (chk) chk.checked = state.debugEnvEnabled !== false;
    modal.classList.remove("hidden");
    renderDebugEnvModalContent();
    setTimeout(() => ta.focus(), 20);
  }

  async function closeDebugEnvModal() {
    const modal = document.getElementById("debug-env-modal");
    if (!modal || modal.classList.contains("hidden")) return;
    hideDebugAutocomplete();
    await flushDebugEnvSave();
    modal.classList.add("hidden");
  }

  function renderModsSection() {
    if (!state) return;
    lastModsSig = computeModsSignature(state);

    const modsDirSub = document.getElementById("mods-dir-sub");
    const btnResetModsDir = document.getElementById("btn-reset-mods-dir");
    if (modsDirSub) {
      if (state.modsDirCustom && state.modsDir) {
        modsDirSub.textContent = state.modsDir;
      } else if (state.modsDirMissing && state.modsDirConfigured) {
        modsDirSub.textContent = `${tr("mods_dir_missing")} ${state.modsDirConfigured}`;
      } else {
        modsDirSub.textContent = tr("mods_dir_default");
      }
    }
    if (btnResetModsDir) {
      btnResetModsDir.classList.toggle("hidden", !(state.modsDirCustom || state.modsDirMissing));
    }

    const modsDirLabel = state.modsDirCustom && state.modsDir
      ? state.modsDir.replace(/[\\/]+$/, "").split(/[\\/]/).pop() || "mods"
      : "mods";

    const modsList = document.getElementById("mods-list");
    modsList.innerHTML = "";
    if (!state.mods || state.mods.length === 0) {
      const empty = document.createElement("div");
      empty.className = "empty-state";
      empty.textContent = tr("mods_empty");
      modsList.appendChild(empty);
    } else {
      state.mods.forEach((mod) => {
        const row = document.createElement("div");
        row.className = "bb-setting-row";
        row.innerHTML = `
          <div>
            <div class="row-title"></div>
            <div class="row-sub"></div>
          </div>
          <label class="bb-switch">
            <input type="checkbox" ${mod.enabled ? "checked" : ""} />
            <span class="slider"></span>
          </label>`;
        row.querySelector(".row-title").textContent = mod.name;
        row.querySelector(".row-sub").textContent = `${modsDirLabel}/${mod.name}`;
        const inp = row.querySelector("input");
        inp.addEventListener("change", async () => {
          playSfx("select");
          state = await window.bbInvoke("toggleMod", { name: mod.name, enabled: inp.checked });
          renderState();
        });
        modsList.appendChild(row);
      });
    }
  }

  function renderBake(b) {
    const btn = document.getElementById("btn-bake");
    const wrap = document.getElementById("bake-progress-wrap");
    const bar = document.getElementById("bake-progress-bar");
    const lbl = document.getElementById("bake-progress-label");

    if (b.running) {
      if (bakeDoneHideTimer) { clearTimeout(bakeDoneHideTimer); bakeDoneHideTimer = null; }
      btn.textContent = tr("btn_cancel_bake");
      btn.dataset.baking = "1";
      wrap.classList.remove("hidden");
      bar.style.width = `${Math.max(2, b.pct)}%`;
      lbl.textContent = `${b.pct}% — ${b.done} / ${b.total} (${b.phase || "compiling"})`;
    } else {
      btn.textContent = tr("btn_prebake");
      btn.dataset.baking = "0";
      if (b.finished) {
        wrap.classList.remove("hidden");
        bar.style.width = "100%";
        lbl.textContent = `✓ ${tr("toast_bake_done")}${b.elapsed ? " (" + b.elapsed + "s)" : ""}`;
        showToast(tr("toast_bake_done"));
        window.bbInvoke("getState", {}).then((s) => { state = s; renderState(); });
        if (bakeDoneHideTimer) clearTimeout(bakeDoneHideTimer);
        bakeDoneHideTimer = setTimeout(() => {
          bakeDoneHideTimer = null;
          if (btn.dataset.baking !== "1") {
            wrap.classList.add("hidden");
          }
        }, 4000);
      } else if (b.error) {
        if (bakeDoneHideTimer) { clearTimeout(bakeDoneHideTimer); bakeDoneHideTimer = null; }
        wrap.classList.remove("hidden");
        lbl.textContent = b.error;
      } else {
        if (bakeDoneHideTimer) { clearTimeout(bakeDoneHideTimer); bakeDoneHideTimer = null; }
        wrap.classList.add("hidden");
      }
      if (bakePollTimer) { clearInterval(bakePollTimer); bakePollTimer = null; }
    }
  }

  function setRailUpdateState(mode, tipText) {
    railUpdateMode = mode;
    const btn = document.getElementById("btn-rail-update");
    const tip = document.getElementById("rail-update-tip");
    if (btn) {
      btn.classList.remove("checking", "up-to-date", "available", "applying", "error");
      btn.classList.add(mode);
      btn.setAttribute("aria-label", tipText);
    }
    if (tip) {
      tip.textContent = tipText;
    }
  }

  function renderUpdate(u) {
    if (!u) return;
    lastUpdateInfo = u;
    const sysSub = document.getElementById("sys-update-sub");
    const sysCheckBtn = document.getElementById("btn-check-update");
    const sysApplyBtn = document.getElementById("btn-sys-apply-update");
    const sysChanDd = document.getElementById("dd-update-channel");
    const sysProgWrap = document.getElementById("sys-update-progress-wrap");
    const sysBar = document.getElementById("sys-update-bar");
    const sysLbl = document.getElementById("sys-update-progress-label");
    const effChan = (u.channel || (state && state.updateChannel) || "stable") === "beta" ? "beta" : "stable";
    const chanSuffix = effChan === "beta" ? ` [${tr("upd_chan_badge_beta")}]` : "";

    if (u.managedByRecompLauncher || (state && state.managedByRecompLauncher)) {
      if (updPollTimer) { clearInterval(updPollTimer); updPollTimer = null; }
      if (updSettleTimer) { clearTimeout(updSettleTimer); updSettleTimer = null; }
      sysProgWrap.classList.add("hidden");
      if (sysChanDd) sysChanDd.classList.add("hidden");
      if (sysCheckBtn) sysCheckBtn.classList.add("hidden");
      if (sysApplyBtn) sysApplyBtn.classList.add("hidden");
      setRailUpdateState("up-to-date", tr("updates_managed_rl"));
      sysSub.textContent = tr("updates_managed_rl");
      return;
    }

    if (u.checking) {
      if (updSettleTimer) { clearTimeout(updSettleTimer); updSettleTimer = null; }
      if (!updCheckStartedAt) updCheckStartedAt = performance.now();
      setRailUpdateState("checking", `${tr("upd_tip_checking")}${chanSuffix}`);
      sysSub.textContent = `${tr("updates_checking")}${chanSuffix}`;
      return;
    }
    if (u.applying) {
      if (updSettleTimer) { clearTimeout(updSettleTimer); updSettleTimer = null; }
      const pctText = `${u.pct}% — ${u.detail || u.stage}`;
      setRailUpdateState("applying", pctText);
      sysProgWrap.classList.remove("hidden");
      sysBar.style.width = `${Math.max(4, u.pct)}%`;
      sysLbl.textContent = pctText;
      return;
    }

    if (updPollTimer) { clearInterval(updPollTimer); updPollTimer = null; }
    sysProgWrap.classList.add("hidden");

    if (u.restartNeeded) {
      setRailUpdateState("up-to-date", tr("updates_done"));
      sysSub.textContent = tr("updates_done");
      sysApplyBtn.classList.add("hidden");
      showToast(tr("updates_done"));
      // Exit cleanly so the detached Windows/Linux updater finishes swapping binaries and relaunches Launcher
      setTimeout(() => window.bbInvoke("quit", {}), 700);
      return;
    }

    if (u.error) {
      setRailUpdateState("error", tr("upd_tip_failed"));
      sysSub.textContent = u.error;
      return;
    }

    if (u.checked) {
      // Keep the checking spin visible for at least 550 ms so the morph to checkmark/glow always feels intentional
      const elapsed = updCheckStartedAt ? (performance.now() - updCheckStartedAt) : 600;
      const waitMs = Math.max(0, 550 - elapsed);
      const applyCheckedUi = () => {
        updCheckStartedAt = 0;
        if (!u.ok) {
          setRailUpdateState("error", tr("upd_tip_failed"));
          sysSub.textContent = u.error || "Check failed";
        } else if (u.upToDate) {
          const ver = u.localTag || state.version;
          setRailUpdateState("up-to-date", `${tr("upd_tip_uptodate")} · ${ver}${chanSuffix}`);
          sysApplyBtn.classList.add("hidden");
          sysSub.textContent = `${tr("updates_up_to_date")} (${ver})${chanSuffix}`;
        } else {
          setRailUpdateState("available", `${tr("updates_avail")} ${u.remoteTag}${chanSuffix} · ${tr("upd_tip_click")}`);
          sysSub.textContent = `${tr("updates_avail")} ${u.remoteTag}${chanSuffix} (current: ${u.localTag || state.version})`;
          sysApplyBtn.classList.remove("hidden");
        }
      };
      if (waitMs > 20) {
        if (updSettleTimer) clearTimeout(updSettleTimer);
        updSettleTimer = setTimeout(() => { updSettleTimer = null; applyCheckedUi(); }, waitMs);
      } else {
        applyCheckedUi();
      }
    }
  }

  function startUpdatePoll() {
    if (updPollTimer) clearInterval(updPollTimer);
    updPollTimer = setInterval(async () => {
      const u = await window.bbInvoke("pollUpdate", {});
      renderUpdate(u);
    }, 350);
  }

  async function loadSfx() {
    if (audioBackendDisabled) return;
    const res = await window.bbInvoke("getUiSfx", {});
    const clips = res.clips || {};
    const ctx = ensureAudioCtx();
    if (!ctx) return;
    for (const [key, uri] of Object.entries(clips)) {
      try {
        sfxBuffers[key] = await ctx.decodeAudioData(base64DataUriToArrayBuffer(uri));
      } catch (_) {}
    }
  }

  function preloadImageUrl(url, timeoutMs = 700) {
    return new Promise((resolve) => {
      if (!url) { resolve(); return; }
      let settled = false;
      const done = () => { if (!settled) { settled = true; resolve(); } };
      const timer = setTimeout(done, timeoutMs);
      const img = new Image();
      img.onload = () => {
        if (typeof img.decode === "function") {
          img.decode().catch(() => {}).finally(() => { clearTimeout(timer); done(); });
        } else {
          clearTimeout(timer);
          done();
        }
      };
      img.onerror = () => { clearTimeout(timer); done(); };
      img.src = url;
    });
  }

  async function loadHeroArt(preloadedRes = null) {
    const backdrop = document.getElementById("hero-backdrop");
    const artEl = backdrop ? backdrop.querySelector(".hero-art") : null;
    if (!backdrop || !artEl) return;
    try {
      const res = preloadedRes || await window.bbInvoke("getHeroArt", {});
      if (res && res.authentic && res.url) {
        await preloadImageUrl(res.url);
        artEl.style.backgroundImage = `url("${res.url}")`;
        backdrop.classList.add("authentic");
        artEl.classList.remove("fallback");
        artEl.classList.add("authentic");
      } else {
        await preloadImageUrl("assets/hero_home.jpg");
        artEl.style.backgroundImage = "";
        backdrop.classList.remove("authentic");
        artEl.classList.remove("authentic");
        artEl.classList.add("fallback");
      }
    } catch (_) {
      artEl.style.backgroundImage = "";
      backdrop.classList.remove("authentic");
      artEl.classList.remove("authentic");
      artEl.classList.add("fallback");
    }
  }

  async function loadGameFont(preloadedRes = null) {
    let styleEl = document.getElementById("bb-game-font-style");
    try {
      const res = preloadedRes || await window.bbInvoke("getGameFont", {});
      if (res && res.authentic && res.url) {
        if (!styleEl) {
          styleEl = document.createElement("style");
          styleEl.id = "bb-game-font-style";
          document.head.appendChild(styleEl);
        }
        const css = `@font-face { font-family: "BloodborneUI"; src: url("${res.url}") format("truetype"); font-weight: 100 900; font-style: normal; font-display: block; }`;
        if (styleEl.textContent !== css) styleEl.textContent = css;
        if (document.fonts && typeof document.fonts.load === "function") {
          await Promise.race([
            document.fonts.load('16px "BloodborneUI"'),
            new Promise((r) => setTimeout(r, 450)),
          ]);
        }
      } else if (styleEl) {
        styleEl.textContent = "";
      }
    } catch (_) {}
  }

  async function loadAndSyncBgm(forceReload = false) {
    if (audioBackendDisabled || !state.bgmEnabled) {
      stopBgmPlayback(240);
      return;
    }
    const wantTrack = state.bgmTrack === "omen" ? "omen" : "hunters_dream";
    if (!forceReload && bgmLoadedUrl && bgmLoadedTrack === wantTrack) {
      tryStartBgmPlayback(900);
      return;
    }
    try {
      const res = await window.bbInvoke("getBgm", { track: wantTrack });
      if (!res || !res.authentic || !res.url) {
        bgmLoadedUrl = "";
        bgmLoadedTrack = "";
        stopBgmPlayback(150);
        return;
      }
      const urlChanged = bgmLoadedUrl !== res.url;
      bgmLoadedTrack = res.track || wantTrack;
      bgmLoadedUrl = res.url;
      bgmLoopStart = Number(res.loopStart) || 0;
      bgmLoopEnd = Number(res.loopEnd) || 0;
      if (urlChanged) {
        bgmAudio.pause();
        bgmAudio.src = res.url;
        bgmAudio.currentTime = 0;
      }
      if (state.bgmEnabled) {
        tryStartBgmPlayback(1600);
      }
    } catch (_) {}
  }

  async function init() {
    document.getElementById("titlebar-drag").addEventListener("mousedown", (e) => {
      if (e.button === 0) window.bbInvoke("startDrag", {});
    });
    document.getElementById("btn-win-min").addEventListener("click", () => window.bbInvoke("minimizeWindow", {}));
    document.getElementById("btn-win-close").addEventListener("click", () => window.bbInvoke("closeWindow", {}));

    document.addEventListener("pointerenter", (e) => {
      if (e.target && e.target.closest && e.target.closest("button:not(.win-btn), .bb-menu-row")) {
        playSfx("hover");
      }
    }, true);

    document.querySelectorAll("[data-tab]").forEach((btn) => btn.addEventListener("click", () => switchTab(btn.dataset.tab)));
    document.querySelectorAll("[data-goto]").forEach((btn) => btn.addEventListener("click", () => switchTab(btn.dataset.goto)));

    const dd = document.getElementById("dd-online-pool");
    const ddBgm = document.getElementById("dd-bgm-track");
    document.getElementById("dd-online-trigger").addEventListener("click", (e) => {
      e.stopPropagation();
      playSfx("click");
      toggleDropdown(dd);
    });
    document.querySelectorAll("#dd-online-menu .bb-dd-item").forEach((item) => {
      item.addEventListener("click", async () => {
        closeAllDropdowns();
        playSfx("select");
        state = await window.bbInvoke("setOnline", { onlinePool: item.dataset.val });
        renderState();
      });
    });

    const builtinChaliceChk = document.getElementById("chk-builtin-chalice");
    if (builtinChaliceChk) {
      builtinChaliceChk.addEventListener("change", async () => {
        if (builtinChaliceChk.disabled) return;
        playSfx("select");
        const nextPool = builtinChaliceChk.checked ? "local_chalice" : "offline";
        state = await window.bbInvoke("setOnline", { onlinePool: nextPool });
        renderState();
      });
    }

    const builtinCoopChk = document.getElementById("chk-builtin-coop");
    if (builtinCoopChk) {
      builtinCoopChk.addEventListener("change", async () => {
        if (builtinCoopChk.disabled) return;
        playSfx("select");
        const nextPool = builtinCoopChk.checked ? "yharnam_together" : "offline";
        state = await window.bbInvoke("setOnline", { onlinePool: nextPool });
        renderState();
      });
    }

    const builtinLampChk = document.getElementById("chk-builtin-lamp");
    if (builtinLampChk) {
      builtinLampChk.addEventListener("change", async () => {
        playSfx("select");
        state = await window.bbInvoke("setLampBonfire", { enabled: builtinLampChk.checked });
        renderState();
      });
    }

    const builtinUrnIncenseChk = document.getElementById("chk-builtin-urn-incense");
    if (builtinUrnIncenseChk) {
      builtinUrnIncenseChk.addEventListener("change", async () => {
        playSfx("select");
        state = await window.bbInvoke("setUrnIncenseFix", { enabled: builtinUrnIncenseChk.checked });
        renderState();
      });
    }

    // Yharnam Together Co-op Controls
    const setCoopMode = async (mode) => {
      playSfx("select");
      state = await window.bbInvoke("setCoopSettings", { coopMode: mode });
      renderState();
    };
    const btnCoopHost = document.getElementById("btn-coop-mode-host");
    const btnCoopJoin = document.getElementById("btn-coop-mode-join");
    if (btnCoopHost) btnCoopHost.addEventListener("click", () => setCoopMode("host"));
    if (btnCoopJoin) btnCoopJoin.addEventListener("click", () => setCoopMode("join"));

    let coopInputTimer = null;
    const inpCoopIp = document.getElementById("inp-coop-ip");
    if (inpCoopIp) {
      const saveIp = async () => {
        state = await window.bbInvoke("setCoopSettings", { coopServerIp: inpCoopIp.value.trim() });
        renderState();
      };
      inpCoopIp.addEventListener("change", saveIp);
      inpCoopIp.addEventListener("input", () => {
        clearTimeout(coopInputTimer);
        coopInputTimer = setTimeout(saveIp, 250);
      });
    }
    const inpCoopNick = document.getElementById("inp-coop-nick");
    if (inpCoopNick) {
      const saveNick = async () => {
        state = await window.bbInvoke("setCoopSettings", { coopNickname: inpCoopNick.value.trim() });
        renderState();
      };
      inpCoopNick.addEventListener("change", saveNick);
      inpCoopNick.addEventListener("input", () => {
        clearTimeout(coopInputTimer);
        coopInputTimer = setTimeout(saveNick, 250);
      });
    }
    const chkCoopGlow = document.getElementById("chk-coop-no-glow");
    if (chkCoopGlow) {
      chkCoopGlow.addEventListener("change", async (e) => {
        playSfx("select");
        state = await window.bbInvoke("setCoopSettings", { coopNoPhantomGlow: e.target.checked });
        renderState();
      });
    }
    const btnCoopSrv = document.getElementById("btn-coop-server");
    if (btnCoopSrv) {
      btnCoopSrv.addEventListener("click", async () => {
        if (btnCoopSrv.disabled) return;
        btnCoopSrv.disabled = true;
        if (state.coopServerRunning) {
          playSfx("cancel");
          state = await window.bbInvoke("stopCoopServer", {});
          renderState();
          showToast(tr("toast_srv_stopped"));
        } else {
          playSfx("click");
          state = await window.bbInvoke("startCoopServer", {});
          renderState();
          showToast(state.coopServerRunning ? tr("toast_srv_started") : tr("toast_srv_failed"));
        }
      });
    }
    let coopHostIpTimer = null;
    const inpCoopHostIp = document.getElementById("inp-coop-host-ip");
    if (inpCoopHostIp) {
      const saveHostIp = async () => {
        state = await window.bbInvoke("setCoopSettings", { coopHostIp: inpCoopHostIp.value.trim() });
        renderState();
      };
      inpCoopHostIp.addEventListener("change", saveHostIp);
      inpCoopHostIp.addEventListener("input", () => {
        clearTimeout(coopHostIpTimer);
        coopHostIpTimer = setTimeout(saveHostIp, 250);
      });
    }
    const btnCoopRefresh = document.getElementById("btn-coop-refresh-ips");
    if (btnCoopRefresh) {
      btnCoopRefresh.addEventListener("click", async () => {
        playSfx("click");
        state = await window.bbInvoke("getState", {});
        renderState();
        showToast(tr("toast_ips_refreshed"));
      });
    }
    const btnCoopCopy = document.getElementById("btn-coop-copy-ip");
    if (btnCoopCopy) {
      btnCoopCopy.addEventListener("click", async () => {
        playSfx("click");
        const hostIps = Array.isArray(state.coopHostIps) ? state.coopHostIps : [];
        const fallbackIp = (hostIps[0] && hostIps[0].ip) || state.coopLanIp || "127.0.0.1";
        const ip = (inpCoopHostIp && inpCoopHostIp.value.trim()) || state.coopHostIp || fallbackIp;
        try {
          if (navigator.clipboard && navigator.clipboard.writeText) {
            await navigator.clipboard.writeText(ip);
          } else {
            const ta = document.createElement("textarea");
            ta.value = ip;
            document.body.appendChild(ta);
            ta.select();
            document.execCommand("copy");
            document.body.removeChild(ta);
          }
          showToast(tr("toast_ip_copied") + `: ${ip}`);
        } catch (_) {
          showToast(ip);
        }
      });
    }

    // The Hunter's Dream Auth & Server controls
    const btnThdAuth = document.getElementById("btn-thd-auth");
    if (btnThdAuth) {
      btnThdAuth.addEventListener("click", async () => {
        const thd = state.thd || {};
        if (thd.signingIn) {
          playSfx("cancel");
          state.thd = await window.bbInvoke("thdCancelSignIn", {});
          thdWasSigningIn = false;
          renderThdState(state.thd);
          return;
        }
        if (thd.signedIn) {
          playSfx("cancel");
          state = await window.bbInvoke("thdSignOut", {});
          thdWasSigningIn = false;
          renderState();
          showToast(tr("toast_thd_signed_out"));
          return;
        }
        playSfx("click");
        thdWasSigningIn = true;
        state.thd = await window.bbInvoke("thdSignIn", {});
        renderThdState(state.thd);
      });
    }
    const btnThdCopyCode = document.getElementById("btn-thd-copy-code");
    if (btnThdCopyCode) {
      btnThdCopyCode.addEventListener("click", async () => {
        const code = (state.thd && state.thd.userCode) || "";
        if (!code) return;
        playSfx("click");
        try {
          if (navigator.clipboard && navigator.clipboard.writeText) {
            await navigator.clipboard.writeText(code);
          } else {
            const ta = document.createElement("textarea");
            ta.value = code;
            document.body.appendChild(ta);
            ta.select();
            document.execCommand("copy");
            document.body.removeChild(ta);
          }
          showToast(`${tr("toast_thd_code_copied")}: ${code}`);
        } catch (_) {
          showToast(code);
        }
      });
    }
    const btnThdOpenLink = document.getElementById("btn-thd-open-link");
    if (btnThdOpenLink) {
      btnThdOpenLink.addEventListener("click", async () => {
        const url = (state.thd && state.thd.verifyUrl) || "https://thehuntersdream.com/link";
        playSfx("click");
        await window.bbInvoke("openUrl", { url });
      });
    }
    let thdSrvTimer = null;
    const inpThdServer = document.getElementById("inp-thd-server");
    if (inpThdServer) {
      const saveThdSrv = async () => {
        state = await window.bbInvoke("setThdSettings", { thdServer: inpThdServer.value.trim() });
        renderState();
      };
      inpThdServer.addEventListener("change", saveThdSrv);
      inpThdServer.addEventListener("input", () => {
        clearTimeout(thdSrvTimer);
        thdSrvTimer = setTimeout(saveThdSrv, 300);
      });
    }
    const btnThdCheck = document.getElementById("btn-thd-check");
    if (btnThdCheck) {
      btnThdCheck.addEventListener("click", async () => {
        playSfx("click");
        if (inpThdServer) {
          state = await window.bbInvoke("setThdSettings", { thdServer: inpThdServer.value.trim() });
        }
        state.thd = await window.bbInvoke("thdCheck", {});
        renderThdState(state.thd);
      });
    }

    document.getElementById("dd-bgm-trigger").addEventListener("click", (e) => {
      e.stopPropagation();
      playSfx("click");
      toggleDropdown(ddBgm);
    });
    document.querySelectorAll("#dd-bgm-menu .bb-dd-item").forEach((item) => {
      item.addEventListener("click", async () => {
        closeAllDropdowns();
        playSfx("select");
        state = await window.bbInvoke("setUiPref", { bgmTrack: item.dataset.val });
        renderState();
        await loadAndSyncBgm(true);
      });
    });

    document.addEventListener("click", () => closeAllDropdowns());

    let launching = false;
    document.getElementById("btn-play").addEventListener("click", async () => {
      if (launching) return;
      if (debugDirty) {
        await flushDebugEnvSave();
      }
      if (!state.gameValid) {
        playSfx("cancel");
        showToast(tr("toast_need_game"));
        return;
      }
      if ((state.onlinePool || "offline") === "dream" && !(state.thd && state.thd.signedIn)) {
        playSfx("cancel");
        switchTab("online");
        showToast(tr("toast_need_thd_signin"));
        return;
      }
      launching = true;
      const bgmWasPlaying = !bgmAudio.paused && state.bgmEnabled && getTargetBgmVolume() > 0.001;
      let bgmFadeDone = !bgmWasPlaying;
      let sfxDone = false;
      const maybeQuit = () => {
        if (bgmFadeDone && sfxDone) {
          setTimeout(() => window.bbInvoke("quit", {}), 80);
        }
      };
      if (bgmWasPlaying) {
        stopBgmPlayback(1000, () => {
          bgmFadeDone = true;
          maybeQuit();
        });
      } else {
        stopBgmPlayback(0);
      }
      showToast(tr("toast_launching"));
      window.bbInvoke("launchGame", {});
      setTimeout(() => window.bbInvoke("hideWindow", {}), 160);
      playSfx("gamestart", () => {
        sfxDone = true;
        maybeQuit();
      });
    });

    const pickGame = async () => {
      playSfx("click");
      state = await window.bbInvoke("pickGameFolder", {});
      renderState();
      await Promise.all([loadHeroArt(), loadGameFont(), loadSfx()]);
      loadAndSyncBgm(true);
    };
    document.getElementById("btn-pick-game-home").addEventListener("click", pickGame);
    document.getElementById("btn-pick-game-sys").addEventListener("click", pickGame);
    document.getElementById("btn-wiz-pick").addEventListener("click", pickGame);
    document.getElementById("btn-wiz-skip").addEventListener("click", () => {
      playSfx("cancel");
      wizardSkipped = true;
      renderState();
    });

    const langBtn = document.getElementById("btn-lang");
    const langPopover = document.getElementById("lang-popover");
    const langWrap = document.getElementById("rail-lang-wrap");
    if (langBtn && langPopover) {
      langBtn.addEventListener("click", (e) => {
        e.stopPropagation();
        const willOpen = !langPopover.classList.contains("open");
        closeAllDropdowns();
        if (willOpen) {
          playSfx("click");
          langPopover.classList.add("open");
          if (langWrap) langWrap.classList.add("popover-open");
          langBtn.setAttribute("aria-expanded", "true");
        }
      });
      langPopover.addEventListener("click", (e) => e.stopPropagation());
      langPopover.querySelectorAll(".lang-opt").forEach((opt) => {
        opt.addEventListener("click", async () => {
          const chosen = opt.dataset.lang;
          closeAllDropdowns();
          if (!chosen || chosen === state.lang) return;
          playSfx("select");
          state = await window.bbInvoke("setUiPref", { lang: chosen });
          renderState();
        });
      });
    }

    const wireGameLangDd = (ddId, trigId, menuId, field) => {
      const ddEl = document.getElementById(ddId);
      const trigEl = document.getElementById(trigId);
      if (!ddEl || !trigEl) return;
      trigEl.addEventListener("click", (e) => {
        e.stopPropagation();
        playSfx("click");
        toggleDropdown(ddEl);
      });
      document.querySelectorAll(`#${menuId} .bb-dd-item`).forEach((item) => {
        item.addEventListener("click", async () => {
          closeAllDropdowns();
          playSfx("select");
          state = await window.bbInvoke("setGameLanguage", { [field]: item.dataset.val });
          renderState();
        });
      });
    };
    wireGameLangDd("dd-game-text-lang", "dd-game-text-lang-trigger", "dd-game-text-lang-menu", "text");
    wireGameLangDd("dd-game-voice-lang", "dd-game-voice-lang-trigger", "dd-game-voice-lang-menu", "voice");

    const toggleBgm = async (enabled) => {
      state = await window.bbInvoke("setUiPref", { bgmEnabled: enabled });
      renderState();
      if (enabled) {
        playSfx("select");
        await loadAndSyncBgm(false);
      } else {
        playSfx("cancel");
        stopBgmPlayback(240);
      }
    };
    document.getElementById("btn-bgm").addEventListener("click", () => toggleBgm(!state.bgmEnabled));
    document.getElementById("chk-bgm-on").addEventListener("change", (e) => toggleBgm(e.target.checked));
    document.getElementById("rng-bgm-vol").addEventListener("input", (e) => {
      const pct = Math.round(Number(e.target.value));
      state.bgmVolume = pct / 100;
      document.getElementById("val-bgm-vol").textContent = `${pct}%`;
      if (state.bgmEnabled && !bgmAudio.paused) {
        fadeBgmVolume(getTargetBgmVolume(), 40);
      } else if (state.bgmEnabled && bgmLoadedUrl && state.bgmVolume > 0.01) {
        tryStartBgmPlayback(250);
      }
    });
    document.getElementById("rng-bgm-vol").addEventListener("change", async (e) => {
      const v = (Number(e.target.value) / 100).toFixed(2);
      state = await window.bbInvoke("setUiPref", { bgmVolume: v });
      renderState();
    });

    const toggleSfx = async (enabled) => {
      state = await window.bbInvoke("setUiPref", { sfxEnabled: enabled });
      renderState();
      if (enabled) playSfx("select");
    };
    document.getElementById("btn-sfx").addEventListener("click", () => toggleSfx(!state.sfxEnabled));
    document.getElementById("chk-sfx-on").addEventListener("change", (e) => toggleSfx(e.target.checked));
    document.getElementById("rng-sfx-vol").addEventListener("input", (e) => {
      const pct = Math.round(Number(e.target.value));
      state.sfxVolume = pct / 100;
      document.getElementById("val-sfx-vol").textContent = `${pct}%`;
    });
    document.getElementById("rng-sfx-vol").addEventListener("change", async (e) => {
      const v = (Number(e.target.value) / 100).toFixed(2);
      state = await window.bbInvoke("setUiPref", { sfxVolume: v });
      renderState();
      playSfx("click");
    });

    document.getElementById("chk-online-upnp").addEventListener("change", async (e) => {
      playSfx("select");
      state = await window.bbInvoke("setOnline", { onlineUpnp: e.target.checked });
      renderState();
    });

    // Live Shader Pre-Baker
    document.getElementById("btn-bake").addEventListener("click", async (e) => {
      if (e.currentTarget.dataset.baking === "1") {
        playSfx("cancel");
        const b = await window.bbInvoke("cancelBake", {});
        renderBake(b);
        return;
      }
      playSfx("click");
      const b = await window.bbInvoke("startBake", {});
      renderBake(b);
      if (bakePollTimer) clearInterval(bakePollTimer);
      bakePollTimer = setInterval(async () => {
        const cur = await window.bbInvoke("pollBake", {});
        renderBake(cur);
      }, 450);
    });

    document.getElementById("btn-clear-cache").addEventListener("click", async () => {
      playSfx("cancel");
      if (bakeDoneHideTimer) { clearTimeout(bakeDoneHideTimer); bakeDoneHideTimer = null; }
      const wrap = document.getElementById("bake-progress-wrap");
      if (wrap) wrap.classList.add("hidden");
      state = await window.bbInvoke("clearShaderCache", {});
      renderState();
      showToast(tr("toast_cache_cleared"));
    });

    document.getElementById("btn-safe-reset").addEventListener("click", async () => {
      playSfx("cancel");
      state = await window.bbInvoke("resetSafeMode", {});
      renderState();
      showToast(tr("toast_safe_reset"));
    });

    const btnPickDlc = document.getElementById("btn-pick-dlc");
    if (btnPickDlc) {
      btnPickDlc.addEventListener("click", async () => {
        playSfx("click");
        const res = await window.bbInvoke("pickDlcFolder", {});
        state = res;
        renderState();
        if (!res.dlcPickCancelled) {
          showToast(res.dlcPickOk ? tr("toast_dlc_ok") : tr("toast_dlc_invalid"));
        }
      });
    }

    // 1-Click SHA-256 Updater (disabled under RECOMPLAUNCHER=1 so RecompLauncher manages updates)
    const triggerCheck = async (silent = false) => {
      if (state && state.managedByRecompLauncher) {
        renderUpdate({ managedByRecompLauncher: true, checked: true, ok: true, upToDate: true });
        return;
      }
      if (!silent) playSfx("click");
      updCheckStartedAt = performance.now();
      setRailUpdateState("checking", tr("upd_tip_checking"));
      const u = await window.bbInvoke("checkUpdate", {});
      renderUpdate(u);
      startUpdatePoll();
    };
    const triggerApply = async () => {
      if (state && state.managedByRecompLauncher) return;
      playSfx("click");
      const u = await window.bbInvoke("applyUpdate", {});
      renderUpdate(u);
      startUpdatePoll();
    };
    document.getElementById("btn-check-update").addEventListener("click", () => triggerCheck(false));
    document.getElementById("btn-sys-apply-update").addEventListener("click", triggerApply);
    const ddUpdChan = document.getElementById("dd-update-channel");
    const ddUpdChanTrig = document.getElementById("dd-update-channel-trigger");
    if (ddUpdChan && ddUpdChanTrig) {
      ddUpdChanTrig.addEventListener("click", (e) => {
        e.stopPropagation();
        playSfx("click");
        toggleDropdown(ddUpdChan);
      });
      document.querySelectorAll("#dd-update-channel-menu .bb-dd-item").forEach((item) => {
        item.addEventListener("click", async () => {
          closeAllDropdowns();
          playSfx("select");
          state = await window.bbInvoke("setUiPref", { updateChannel: item.dataset.val });
          renderState();
          triggerCheck(true);
        });
      });
    }
    document.getElementById("btn-rail-update").addEventListener("click", () => {
      if (railUpdateMode === "available") {
        triggerApply();
      } else if (railUpdateMode !== "checking" && railUpdateMode !== "applying") {
        triggerCheck(false);
      }
    });

    document.getElementById("btn-open-mods").addEventListener("click", () => { playSfx("click"); window.bbInvoke("openFolder", { which: "mods" }); });
    const btnPickModsDir = document.getElementById("btn-pick-mods-dir");
    if (btnPickModsDir) {
      btnPickModsDir.addEventListener("click", async () => {
        playSfx("click");
        const res = await window.bbInvoke("pickModsFolder", {});
        state = res;
        renderState();
        if (!res.modsPickCancelled && res.modsPickOk) {
          showToast(tr("toast_mods_dir_set"));
        }
      });
    }
    const btnResetModsDir = document.getElementById("btn-reset-mods-dir");
    if (btnResetModsDir) {
      btnResetModsDir.addEventListener("click", async () => {
        playSfx("click");
        state = await window.bbInvoke("resetModsFolder", {});
        renderState();
        showToast(tr("toast_mods_dir_reset"));
      });
    }
    document.getElementById("btn-open-saves").addEventListener("click", () => { playSfx("click"); window.bbInvoke("openFolder", { which: "saves" }); });
    document.getElementById("btn-open-logs").addEventListener("click", () => { playSfx("click"); window.bbInvoke("openFolder", { which: "logs" }); });

    // Debug Launch Env modal wiring
    const btnDebugRail = document.getElementById("btn-debug-env");
    if (btnDebugRail) btnDebugRail.addEventListener("click", () => { openDebugEnvModal(); });
    const btnHomeDebugPill = document.getElementById("btn-home-debug-pill");
    if (btnHomeDebugPill) btnHomeDebugPill.addEventListener("click", () => { openDebugEnvModal(); });
    const btnDebugClose = document.getElementById("btn-debug-env-close");
    if (btnDebugClose) btnDebugClose.addEventListener("click", () => { playSfx("cancel"); closeDebugEnvModal(); });
    const btnDebugDone = document.getElementById("btn-debug-env-done");
    if (btnDebugDone) btnDebugDone.addEventListener("click", () => { playSfx("select"); closeDebugEnvModal(); });
    const btnDebugClear = document.getElementById("btn-debug-env-clear");
    if (btnDebugClear) {
      btnDebugClear.addEventListener("click", async () => {
        playSfx("click");
        const ta = document.getElementById("txt-debug-env");
        if (ta) ta.value = "";
        hideDebugAutocomplete();
        debugDirty = true;
        await flushDebugEnvSave();
        renderDebugEnvModalContent();
        showToast(tr("toast_debug_env_cleared"));
      });
    }
    const chkDebugOn = document.getElementById("chk-debug-env-on");
    if (chkDebugOn) {
      chkDebugOn.addEventListener("change", async () => {
        playSfx("select");
        debugDirty = true;
        await flushDebugEnvSave();
        renderDebugEnvModalContent();
      });
    }
    const txtDebugEnv = document.getElementById("txt-debug-env");
    if (txtDebugEnv) {
      txtDebugEnv.addEventListener("input", () => {
        scheduleDebugEnvSave();
        renderDebugEnvModalContent();
        updateDebugAutocomplete();
      });
      txtDebugEnv.addEventListener("keydown", (e) => {
        const ac = document.getElementById("debug-env-ac");
        const acOpen = ac && !ac.classList.contains("hidden") && debugAcItems.length > 0;
        if (acOpen) {
          if (e.key === "ArrowDown") {
            e.preventDefault();
            debugAcIndex = (debugAcIndex + 1) % debugAcItems.length;
            ac.querySelectorAll(".debug-ac-item").forEach((el, idx) => el.classList.toggle("active", idx === debugAcIndex));
            return;
          }
          if (e.key === "ArrowUp") {
            e.preventDefault();
            debugAcIndex = (debugAcIndex - 1 + debugAcItems.length) % debugAcItems.length;
            ac.querySelectorAll(".debug-ac-item").forEach((el, idx) => el.classList.toggle("active", idx === debugAcIndex));
            return;
          }
          if (e.key === "Tab" || e.key === "Enter") {
            e.preventDefault();
            playSfx("select");
            applyAutocompleteItem(debugAcItems[Math.max(0, debugAcIndex)]);
            return;
          }
          if (e.key === "Escape") {
            e.preventDefault();
            e.stopPropagation();
            hideDebugAutocomplete();
            return;
          }
        }
      });
      txtDebugEnv.addEventListener("blur", () => {
        setTimeout(() => hideDebugAutocomplete(), 120);
      });
    }
    const debugModalEl = document.getElementById("debug-env-modal");
    if (debugModalEl) {
      debugModalEl.addEventListener("mousedown", (e) => {
        if (e.target === debugModalEl) {
          playSfx("cancel");
          closeDebugEnvModal();
        }
      });
    }
    document.addEventListener("keydown", (e) => {
      if (e.key === "Escape") {
        const m = document.getElementById("debug-env-modal");
        if (m && !m.classList.contains("hidden")) {
          playSfx("cancel");
          closeDebugEnvModal();
        }
      }
    });

    // Auto-detect mods added/removed on disk when returning focus or while Mods tab is open.
    window.addEventListener("focus", () => {
      if (isModsTabActive()) refreshModsIfChanged();
      syncModsAutoPoll();
    });
    document.addEventListener("visibilitychange", () => {
      if (document.visibilityState === "visible" && isModsTabActive()) {
        refreshModsIfChanged();
      }
      syncModsAutoPoll();
    });

    const boot = window.__BB_BOOT || null;
    state = (boot && boot.state) ? boot.state : await window.bbInvoke("getState", {});
    renderState();

    // Decode & bind the authentic hero art and Bloodborne TTF font BEFORE revealing
    // the window so the user sees the finished UI on the very first visible frame.
    await Promise.all([
      loadHeroArt(boot ? boot.heroArt : null),
      loadGameFont(boot ? boot.gameFont : null),
    ]);
    await new Promise((r) => requestAnimationFrame(() => requestAnimationFrame(r)));
    const frameEl = document.querySelector(".window-frame");
    if (frameEl) frameEl.classList.add("ready");
    window.bbInvoke("readyToShow", {});

    // Load SFX & Hunter's Dream ambient asynchronously right after the window is visible
    loadSfx();
    loadAndSyncBgm(false);

    // Immediate visible background update check right after first paint (skipped under RECOMPLAUNCHER=1)
    if (state && state.managedByRecompLauncher) {
      renderUpdate({ managedByRecompLauncher: true, checked: true, ok: true, upToDate: true });
    } else {
      setRailUpdateState("checking", tr("upd_tip_checking"));
      setTimeout(() => { triggerCheck(true); }, 120);
    }
  }

  window.addEventListener("DOMContentLoaded", init);
})();

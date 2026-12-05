// SPDX-License-Identifier: GPL-2.0-or-later
// Authentic Bloodborne in-game UI & multiplayer bell SFX decoded at runtime from the player's
// local dvdroot_ps4/sound/sprj_main_*.fsb (FSB5 ATRAC9) via LibAtrac9 into an in-memory PCM cache,
// mixed lock-lightly onto a dedicated SDL3 playback stream. Zero copyrighted assets are shipped.
#pragma once

namespace BbUiSfx {

enum class Sound : int {
    Hover = 0,     ///< CURSOL_MOVE (debounced)
    Select,        ///< CURSOL_SELECT
    Confirm,       ///< CURSOL_OK (major confirmation)
    Cancel,        ///< CURSOL_CANCEL (back / decline / escape / RMB)
    MenuOpen,      ///< menu_open (F2 / Map / Insert open)
    MenuClose,     ///< menu_close (F2 / Map / Insert close)
    TabSwitch,     ///< mainmenu_categoly_kirikae (subpage / tab change)
    BellHost,      ///< bell_host_oneshot_new (team created / hunt begun)
    BellFriend,    ///< bell_friend_oneshot_new (invite received / hunter joined)
    BellCancel,    ///< bell_cansel (leave team / remove / cancel match)
    InvasionOmen,  ///< multi_yocho_start_1shot (invasion / duel omen)
    TravelWarp,    ///< multi_kikan (lamp / team warp confirmed)
    Count
};

/// Starts a background one-shot decode of the authentic UI & bell clips from sprj_main_*.fsb.
/// Safe to call multiple times; immediately no-ops if BB_AUDIO=none or the game files are absent.
void Init();

/// Plays a decoded UI sound effect non-blockingly on a dedicated SDL3 audio stream.
/// Respects BbSettings::Get().ui_sfx, BbSettings::Get().se_volume (0..10), and BB_AUDIO_GAIN.
void Play(Sound sound, float gain_scale = 1.0f);

/// Returns how many of the 12 UI clips decoded successfully (for diagnostics).
int LoadedClipCount();

} // namespace BbUiSfx

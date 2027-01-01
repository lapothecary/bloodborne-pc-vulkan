// SPDX-License-Identifier: GPL-2.0-or-later
// Native offline Cheats & Trainer module for Bloodborne 1.09 (CUSA03173).
#include "bbport_cheats.h"
#include "bb_guest_mem.h"
#include "bb_world_state.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <span>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <sys/uio.h>
#include <unistd.h>
#endif

#include <SDL3/SDL.h>

#include "../bbcoop_api.h"
#include "../bbgpu.h"
#include "bbport_camera_follow.h"
#include "bbport_fast_load.h"
#include "bbport_game_menu.h"
#include "bbport_guest_code_hooks.h"
#include "bbport_guest_hooks.h"
#include "bbport_lamp_bonfire.h"
#include "bbport_overlay.h"
#include "bbport_settings.h"

extern "C" {
int runtime_memory_is_mapped(std::uintptr_t address, std::uint64_t size);
}

#define BB_GAME_ABI __attribute__((sysv_abi))

namespace BbCheats {
namespace {

using u8  = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;

constexpr std::array<u8, 8> kPrologueSetHp  = {0x44, 0x8B, 0x47, 0x08, 0x85, 0xF6, 0x78, 0x0A};
constexpr std::array<u8, 8> kPrologueR15R14 = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56};
constexpr u32 kGoodsHandleBase  = 0xB0000000u;
constexpr u32 kGoodsItemBase    = 0x40000000u;
constexpr u32 kQuicksilverId    = 900u;  // 0x384 -> 0x40000384
constexpr u32 kBloodVialId      = 1000u; // 0x3E8 -> 0x400003E8
constexpr s32 kMinInfiniteStock = 20;    // Ensures Cannon (12), Tools (7), and Vials always fire/heal

// Bitmask of WorldChrManDbg static u8 flags currently owned/modified by BbCheats.
enum DbgOwnedBit : u32 {
    DbgBitPlayerNoDead      = 1u << 0,
    DbgBitPlayerExterminate = 1u << 1,
    DbgBitNoArrow           = 1u << 2,
    DbgBitNoMagicQty        = 1u << 3,
    DbgBitPlayerHide        = 1u << 4,
    DbgBitPlayerSilence     = 1u << 5,
    DbgBitAllNoAttack       = 1u << 6,
    DbgBitAllNoUpdateAi     = 1u << 7,
    DbgBitAllNoMove         = 1u << 8,
};

// Zero thread_local variables (preserves PT_TLS <= 0x124e8).
std::atomic<u64>  g_image_base{0};
std::atomic<u64>  g_image_size{0};
std::atomic<bool> g_hooks_ready{false};
std::atomic<bool> g_needs_tick{false};
std::atomic<bool> g_want_refresh{false};
std::atomic<bool> g_fly_active{false};
std::atomic<bool> g_world_freeze_ab_live{false};
std::atomic<bool> g_lamp_hook_ready{false};
std::atomic<bool> g_unlock_all_lamps_live{false};
std::atomic<bool> g_capturing_fly_hotkey{false};
std::atomic<bool> g_capture_armed{false};

// Skip flag consumed by Core::InstallGuestCodeHook trampoline on main-thread IsEventFlag calls.
u8 g_skip_is_event_flag = 0u;

// Sorted exact 44 playable lamp unlock flags from m21_00_00_00.emevd.dcx Events 12105020..12105024
// across all 5 Hunter's Dream headstones (Yharnam, Frontier, Unseen, Nightmare, Old Hunters DLC).
constexpr std::array<s32, 44> kPlayableLampFlags = {
    12117810, // Abandoned Old Workshop
    12207810, // Hemwick Charnel Lane
    12207830, // Witch's Abode
    12307810, // Old Yharnam
    12307830, // Church of the Good Chalice
    12307850, // Graveyard of the Darkbeast
    12407810, // Cathedral Ward
    12407830, // Grand Cathedral
    12417810, // 1st Floor Sickroom
    12417830, // Central Yharnam
    12417850, // Great Bridge
    12417870, // Tomb of Oedon
    12427810, // Upper Cathedral Ward
    12427830, // Lumenflower Gardens
    12427850, // Altar of Despair
    12507810, // Forsaken Castle Cainhurst
    12507830, // Logarius' Seat
    12507850, // Vileblood Queen's Chamber
    12607810, // Nightmare of Mensis
    12607830, // Mergo's Loft: Base
    12607850, // Mergo's Loft: Middle
    12607870, // Wet Nurse's Lunarium
    12707810, // Forbidden Woods
    12707830, // Forbidden Grave
    12807810, // Yahar'gul, Unseen Village
    12807830, // Yahar'gul Chapel
    12807850, // Advent Plaza
    12807870, // Hypogean Gaol
    13207810, // Byrgenwerth
    13207830, // Lecture Building
    13207850, // Moonside Lake
    13207870, // Lecture Building 2nd Floor
    13307810, // Nightmare Frontier
    13307830, // Amygdala's Chamber
    13407810, // Hunter's Nightmare (DLC)
    13407830, // Nightmare Church (DLC)
    13407850, // Underground Corpse Pile (DLC)
    13407870, // Grand Cathedral — Laurence (DLC)
    13507810, // Research Hall (DLC)
    13507830, // Lumenwood Garden (DLC)
    13507850, // Astral Clocktower (DLC)
    13607810, // Fishing Hamlet (DLC)
    13607830, // Lighthouse Hut (DLC)
    13607850, // Coast (DLC)
};
static_assert([]() constexpr {
    for (std::size_t i = 1; i < kPlayableLampFlags.size(); ++i) {
        if (kPlayableLampFlags[i - 1] >= kPlayableLampFlags[i]) {
            return false;
        }
    }
    return true;
}(), "kPlayableLampFlags must be strictly sorted for std::binary_search");

void BB_GAME_ABI OnIsEventFlag(u64, const Core::GuestRegisterSnapshot* regs) {
    if (!regs || !g_unlock_all_lamps_live.load(std::memory_order_relaxed)) {
        return;
    }
    const s32 flag_id = static_cast<s32>(regs->rsi);
    if (IsUnlockableLampOrHeadstoneFlag(flag_id)) {
        const_cast<Core::GuestRegisterSnapshot*>(regs)->rax = 1u;
        g_skip_is_event_flag = 1u;
    }
}

// Live gamepad snapshot captured in FilterPadInput() while Fly is active.
std::atomic<float> g_pad_fwd{0.0f};
std::atomic<float> g_pad_right{0.0f};
std::atomic<float> g_pad_up{0.0f};
std::atomic<bool>  g_pad_fast{false};
std::atomic<bool>  g_pad_slow{false};

struct PendingTeleportRequest {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    u32 target_packed_map = 0u;
    s32 preferred_bonfire_id = 0;
    bool set_camera = false;
    float cam_yaw_deg = 0.0f;
    float cam_pitch_deg = 0.0f;
    bool set_char_rot = false;
    float char_rot_deg = 0.0f;
};

struct PendingSameMapPin {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    bool set_char_rot = false;
    float char_rot_deg = 0.0f;
    int ticks_left = 0;
};

struct PendingArrivalTeleport {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    u32 src_packed_map = 0u;
    u32 target_packed_map = 0u;
    u64 src_chr_physics = 0u;
    bool set_camera = false;
    float cam_yaw_deg = 0.0f;
    float cam_pitch_deg = 0.0f;
    bool set_char_rot = false;
    float char_rot_deg = 0.0f;
    bool saw_loading = false;
    bool settled = false;
    bool applied_once = false;
    int pin_ticks = 0;
    int verified_ticks = 0;
    int reapplies = 0;
    std::chrono::steady_clock::time_point armed_at{};
    std::chrono::steady_clock::time_point arrived_at{};
    std::chrono::steady_clock::time_point verified_since{};
};

std::mutex g_mutex;
ToggleState g_desired{};
std::optional<s32> g_pending_insight;
bool g_pending_full_recover = false;
float g_pending_kill_radius = 0.0f;
std::optional<s32> g_pending_warp_bonfire;
std::optional<PendingTeleportRequest> g_pending_teleport;
std::optional<PendingSameMapPin> g_pending_same_map_pin;
std::optional<PendingArrivalTeleport> g_pending_arrival_tp;

// Game-thread tracking state so we revert ONLY bits/bytes that BbCheats actually set.
u64 g_last_chr_data = 0;
u16 g_owned_chr_flags = 0;
u64 g_last_player_ins = 0;
bool g_owned_no_gravity = false;
u64 g_last_chr_ctrl = 0;
bool g_owned_no_map_hit = false;
u32 g_owned_dbg_bits = 0;
std::optional<s32> g_frozen_echoes;
bool g_refill_ready = false;
std::chrono::steady_clock::time_point g_last_stock_refill{};
std::chrono::steady_clock::time_point g_last_fly_step{};

// Cached SDL scancodes resolved from user's BbSettings bindings (refreshed every 500 ms while flying).
struct FlyKeyCache {
    std::chrono::steady_clock::time_point refreshed{};
    std::array<int, 4> fwd{-1, -1, -1, -1};
    std::array<int, 4> back{-1, -1, -1, -1};
    std::array<int, 4> left{-1, -1, -1, -1};
    std::array<int, 4> right{-1, -1, -1, -1};
    std::array<int, 4> sprint{-1, -1, -1, -1};
    std::array<int, 4> walk{-1, -1, -1, -1};
    bool walk_uses_ctrl = false;
};
FlyKeyCache g_fly_keys{};

constexpr float kFlySpeedNormal = 8.0f;  // m/s
constexpr float kFlySpeedFast   = 24.0f; // m/s (Shift / Sprint)
constexpr float kFlySpeedSlow   = 2.4f;  // m/s (Alt / Walk)

bool InUiOrGameMenu() noexcept {
    return BbOverlay::CapturesInput() || BbGameMenu::CapturesInput() || bbgpu_pointer_wanted() != 0;
}

void ParseActionScancodes(int action, std::array<int, 4>& out) noexcept {
    out = {-1, -1, -1, -1};
    const std::string raw = BbSettings::GetKeyBinding(action);
    if (raw.empty() || raw == "None" || raw == "none" || raw == "Unbound") {
        return;
    }
    std::size_t pos = 0;
    int count = 0;
    while (pos < raw.size() && count < 4) {
        const std::size_t comma = raw.find(',', pos);
        std::string tok = raw.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        pos = comma == std::string::npos ? raw.size() : comma + 1;
        const auto a = tok.find_first_not_of(" \t");
        if (a == std::string::npos) continue;
        tok = tok.substr(a, tok.find_last_not_of(" \t") - a + 1);
        // Skip chords or mouse buttons.
        if (tok.empty() || tok.find('+') != std::string::npos || tok.rfind("Mouse", 0) == 0) continue;
        if (tok == "Enter") tok = "Return";
        const SDL_Scancode sc = SDL_GetScancodeFromName(tok.c_str());
        if (sc != SDL_SCANCODE_UNKNOWN) {
            out[count++] = int(sc);
        }
    }
}

void RefreshFlyKeyCacheIfNeeded() noexcept {
    const auto now = std::chrono::steady_clock::now();
    if (g_fly_keys.refreshed != std::chrono::steady_clock::time_point{} &&
        now - g_fly_keys.refreshed < std::chrono::milliseconds{500}) {
        return;
    }
    g_fly_keys.refreshed = now;
    ParseActionScancodes(BbSettings::KeyMoveUp, g_fly_keys.fwd);
    ParseActionScancodes(BbSettings::KeyMoveDown, g_fly_keys.back);
    ParseActionScancodes(BbSettings::KeyMoveLeft, g_fly_keys.left);
    ParseActionScancodes(BbSettings::KeyMoveRight, g_fly_keys.right);
    ParseActionScancodes(BbSettings::KeySprint, g_fly_keys.sprint);
    ParseActionScancodes(BbSettings::KeyWalk, g_fly_keys.walk);
    g_fly_keys.walk_uses_ctrl = false;
    for (int sc : g_fly_keys.walk) {
        if (sc == SDL_SCANCODE_LCTRL || sc == SDL_SCANCODE_RCTRL) {
            g_fly_keys.walk_uses_ctrl = true;
        }
    }
}

bool AnyScancodeDown(const bool* keys, int num_keys, const std::array<int, 4>& list,
                     int fallback_sc) noexcept {
    bool had_any = false;
    for (int sc : list) {
        if (sc > 0 && sc < num_keys) {
            had_any = true;
            if (keys[sc]) return true;
        }
    }
    return !had_any && fallback_sc > 0 && fallback_sc < num_keys && keys[fallback_sc];
}

bool ScancodeListOrPairDown(const bool* keys, int num_keys, const std::array<int, 4>& list,
                            int extra_a, int extra_b) noexcept {
    for (int sc : list) {
        if (sc > 0 && sc < num_keys && keys[sc]) return true;
    }
    if (extra_a > 0 && extra_a < num_keys && keys[extra_a]) return true;
    if (extra_b > 0 && extra_b < num_keys && keys[extra_b]) return true;
    return false;
}

// Live status mirrored for the overlay thread.
std::mutex g_status_mutex;
Status g_status{};

bool IsOnlineBlocked() noexcept {
    return bbcoop_active() != 0 && !BbGameMenu::IsOfflineMode();
}

template <typename T>
bool SafeRead(u64 addr, T& out) noexcept {
    const u64 base = g_image_base.load(std::memory_order_acquire);
    const u64 size = g_image_size.load(std::memory_order_acquire);
    return BbGuestMem::SafeRead(static_cast<std::uintptr_t>(addr), out,
                                static_cast<std::uintptr_t>(base), static_cast<std::size_t>(size));
}

template <typename T>
bool SafeReadAt(u64 base, u64 offset, T& out) noexcept {
    const u64 img_base = g_image_base.load(std::memory_order_acquire);
    const u64 img_size = g_image_size.load(std::memory_order_acquire);
    return BbGuestMem::SafeReadAt(static_cast<std::uintptr_t>(base),
                                  static_cast<std::uintptr_t>(offset), out,
                                  static_cast<std::uintptr_t>(img_base),
                                  static_cast<std::size_t>(img_size));
}

template <typename T>
bool SafeWrite(u64 addr, const T& val) noexcept {
    const u64 base = g_image_base.load(std::memory_order_acquire);
    const u64 size = g_image_size.load(std::memory_order_acquire);
    return BbGuestMem::SafeWrite(static_cast<std::uintptr_t>(addr), val,
                                 static_cast<std::uintptr_t>(base), static_cast<std::size_t>(size));
}

template <typename T>
bool SafeWriteAt(u64 base, u64 offset, const T& val) noexcept {
    const u64 img_base = g_image_base.load(std::memory_order_acquire);
    const u64 img_size = g_image_size.load(std::memory_order_acquire);
    return BbGuestMem::SafeWriteAt(static_cast<std::uintptr_t>(base),
                                   static_cast<std::uintptr_t>(offset), val,
                                   static_cast<std::uintptr_t>(img_base),
                                   static_cast<std::size_t>(img_size));
}

u32 ReadCurrentPackedMap(u64 base) noexcept {
    u64 map_list = 0;
    if (!SafeRead(base + Vma::CurrentMapListPtr, map_list) || map_list < 0x10000ull) {
        return 0u;
    }
    s32 index = -1;
    u64 map_array = 0;
    if (!SafeReadAt(map_list, 0x20u, index) || index < 0 ||
        !SafeReadAt(map_list, 0x10u, map_array) || map_array < 0x10000ull) {
        return 0u;
    }
    s32 count = 0;
    u64 entries = 0;
    if (!SafeReadAt(map_array, 0x18u, count) || index >= count ||
        !SafeReadAt(map_array, 0x20u, entries) || entries < 0x10000ull) {
        return 0u;
    }
    constexpr u64 kMapEntryStride = 0xA0u;
    const u64 entry_off = static_cast<u64>(index) * kMapEntryStride;
    if (entry_off > std::numeric_limits<u64>::max() - entries) {
        return 0u;
    }
    u32 packed_map = 0u;
    return SafeReadAt(entries + entry_off, sizeof(u64), packed_map) ? packed_map : 0u;
}

bool IsNowLoadingScreenOpen(u64 base) noexcept {
    if (BbFastLoad::IsLoadingBurstActive()) {
        return true;
    }
    if (base == 0) {
        return false;
    }
    const u64 img_size = g_image_size.load(std::memory_order_acquire);
    return BbWorldState::IsLoadingScreenActiveNow(static_cast<std::uintptr_t>(base),
                                                  static_cast<std::size_t>(img_size));
}

void SetLastMessage(std::string en, std::string ru, bool is_error) {
    std::scoped_lock lock{g_status_mutex};
    g_status.last_message_en = std::move(en);
    g_status.last_message_ru = std::move(ru);
    g_status.last_error = is_error;
}

struct LivePointers {
    u64 game_data_man = 0;
    u64 player_game_data = 0;
    u64 world_chr_man = 0;
    u64 local_player = 0;
    u64 chr_ctrl = 0;
    u64 chr_data = 0;
    u64 chr_physics = 0;
    bool dbg_ready = false;
    bool in_world = false;
};

LivePointers ReadLivePointers(u64 base) noexcept {
    LivePointers lp{};
    if (base == 0 || !g_hooks_ready.load(std::memory_order_acquire)) {
        return lp;
    }

    u64 dbg_singleton = 0;
    lp.dbg_ready = SafeRead(base + Vma::WorldChrManDbgPtr, dbg_singleton) && dbg_singleton >= 0x10000ull;

    u64 global_state = 0;
    u8 loading_flag = 1;
    if (!SafeRead(base + Vma::GlobalStatePtr, global_state) ||
        !SafeReadAt(global_state, Vma::LoadingFlagOff, loading_flag) || loading_flag != 0) {
        return lp;
    }

    if (!SafeRead(base + Vma::GameDataManPtr, lp.game_data_man) ||
        !SafeReadAt(lp.game_data_man, Vma::PlayerGameDataOff, lp.player_game_data) ||
        lp.player_game_data < 0x10000ull) {
        return lp;
    }

    if (!SafeRead(base + Vma::WorldChrManPtr, lp.world_chr_man) ||
        !SafeReadAt(lp.world_chr_man, Vma::LocalPlayerOff, lp.local_player) ||
        lp.local_player < 0x10000ull) {
        return lp;
    }

    (void)SafeReadAt(lp.local_player, Vma::ChrCtrlOff, lp.chr_ctrl);

    u64 modules = 0;
    if (SafeReadAt(lp.local_player, Vma::ChrModulesOff, modules) && modules >= 0x10000ull) {
        (void)SafeReadAt(modules, Vma::ChrDataModuleOff, lp.chr_data);
        (void)SafeReadAt(modules, Vma::ChrPhysicsModuleOff, lp.chr_physics);
    }

    lp.in_world = (lp.chr_data >= 0x10000ull);
    return lp;
}

void SyncDbgBool(u64 base, bool dbg_ready, u64 vma, u32 bit, bool want) noexcept {
    if (!dbg_ready) {
        g_owned_dbg_bits &= ~bit;
        return;
    }
    if (want) {
        u8 cur = 0;
        if (SafeRead(base + vma, cur)) {
            if (cur == 0) {
                const u8 one = 1;
                if (SafeWrite(base + vma, one)) {
                    g_owned_dbg_bits |= bit;
                }
            } else if ((g_owned_dbg_bits & bit) != 0) {
                // Already owned by us and still active.
            }
        }
    } else if ((g_owned_dbg_bits & bit) != 0) {
        const u8 zero = 0;
        (void)SafeWrite(base + vma, zero);
        g_owned_dbg_bits &= ~bit;
    }
}

void RevertAllDbgBools(u64 base, bool dbg_ready) noexcept {
    if (g_owned_dbg_bits == 0) {
        return;
    }
    SyncDbgBool(base, dbg_ready, Vma::DbgPlayerNoDead, DbgBitPlayerNoDead, false);
    SyncDbgBool(base, dbg_ready, Vma::DbgPlayerExterminate, DbgBitPlayerExterminate, false);
    SyncDbgBool(base, dbg_ready, Vma::DbgAllNoArrowConsume, DbgBitNoArrow, false);
    SyncDbgBool(base, dbg_ready, Vma::DbgAllNoMagicQty, DbgBitNoMagicQty, false);
    SyncDbgBool(base, dbg_ready, Vma::DbgPlayerHide, DbgBitPlayerHide, false);
    SyncDbgBool(base, dbg_ready, Vma::DbgPlayerSilence, DbgBitPlayerSilence, false);
    SyncDbgBool(base, dbg_ready, Vma::DbgAllNoAttack, DbgBitAllNoAttack, false);
    SyncDbgBool(base, dbg_ready, Vma::DbgAllNoMove, DbgBitAllNoMove, false);
    SyncDbgBool(base, dbg_ready, Vma::DbgAllNoUpdateAi, DbgBitAllNoUpdateAi, false);
    g_owned_dbg_bits = 0;
}

void SyncChrFlags(u64 chr_data, u16 desired_mask) noexcept {
    // If the player object was recreated after a warp/reload, drop stale ownership.
    if (chr_data != g_last_chr_data) {
        g_last_chr_data = chr_data;
        g_owned_chr_flags = 0;
    }
    if (chr_data < 0x10000ull) {
        return;
    }

    u16 cur = 0;
    if (!SafeReadAt(chr_data, Vma::ChrFlagsOff, cur)) {
        return;
    }

    const u16 to_clear = static_cast<u16>(g_owned_chr_flags & ~desired_mask);
    const u16 to_set = static_cast<u16>(desired_mask & ~cur);
    if (to_clear != 0 || to_set != 0) {
        const u16 next = static_cast<u16>((cur & ~to_clear) | to_set);
        if (SafeWriteAt(chr_data, Vma::ChrFlagsOff, next)) {
            g_owned_chr_flags = static_cast<u16>((g_owned_chr_flags & ~to_clear) | to_set);
        }
    }
}

void SyncNoGravityFlag(u64 local_player, bool want) noexcept {
    if (local_player != g_last_player_ins) {
        g_last_player_ins = local_player;
        g_owned_no_gravity = false;
    }
    if (local_player < 0x10000ull) {
        return;
    }
    u8 cur = 0;
    if (!SafeReadAt(local_player, Vma::ChrNoGravityByteOff, cur)) {
        return;
    }
    if (want) {
        if ((cur & Vma::ChrNoGravityBit) == 0) {
            const u8 next = static_cast<u8>(cur | Vma::ChrNoGravityBit);
            if (SafeWriteAt(local_player, Vma::ChrNoGravityByteOff, next)) {
                g_owned_no_gravity = true;
            }
        }
    } else if (g_owned_no_gravity) {
        const u8 next = static_cast<u8>(cur & ~Vma::ChrNoGravityBit);
        (void)SafeWriteAt(local_player, Vma::ChrNoGravityByteOff, next);
        g_owned_no_gravity = false;
    }
}

void SyncNoMapHitFlag(u64 chr_ctrl, bool want) noexcept {
    if (chr_ctrl != g_last_chr_ctrl) {
        g_last_chr_ctrl = chr_ctrl;
        g_owned_no_map_hit = false;
    }
    if (chr_ctrl < 0x10000ull) {
        return;
    }
    u16 cur = 0;
    if (!SafeReadAt(chr_ctrl, Vma::ChrCtrlMapHitFlagsOff, cur)) {
        return;
    }
    if (want) {
        if ((cur & Vma::ChrCtrlDisableMapHit) == 0) {
            const u16 next = static_cast<u16>(cur | Vma::ChrCtrlDisableMapHit);
            if (SafeWriteAt(chr_ctrl, Vma::ChrCtrlMapHitFlagsOff, next)) {
                g_owned_no_map_hit = true;
            }
        }
    } else if (g_owned_no_map_hit) {
        const u16 next = static_cast<u16>(cur & ~Vma::ChrCtrlDisableMapHit);
        (void)SafeWriteAt(chr_ctrl, Vma::ChrCtrlMapHitFlagsOff, next);
        g_owned_no_map_hit = false;
    }
}

void ApplyPlayerPosition(u64 chr_physics, const float new_pos[3], bool set_rot = false,
                         float rot_deg = 0.0f) noexcept {
    if (chr_physics < 0x10000ull) {
        return;
    }
    if (set_rot && std::isfinite(rot_deg)) {
        constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
        constexpr float kTwoPi = 6.28318530717958647692f;
        alignas(16) float rot4[4] = {0.0f, std::remainder(rot_deg * kDegToRad, kTwoPi), 0.0f, 0.0f};
        (void)SafeWriteAt(chr_physics, Vma::ChrRotOff, rot4);
    }
    // Exact ChrIns::SetPosition (0x018C1820) layout:
    //   phys+0x1E0 = pos, phys+0x1F0 = prev_pos, phys+0x210 = 0x0101, phys+0x32A = 1,
    //   Havok hkpCharacterProxy (holder +0x218 -> proxy +0x38 -> m_position +0x70) = pos,
    //   phys+0x211 = 0.
    const float pos4[4] = {new_pos[0], new_pos[1], new_pos[2], 1.0f};
    if (!SafeWriteAt(chr_physics, Vma::ChrPosOff, pos4)) {
        return;
    }
    (void)SafeWriteAt(chr_physics, Vma::ChrPrevPosOff, pos4);
    const u16 warp_flags = 0x0101u;
    const u8 one = 1u;
    const u8 zero = 0u;
    (void)SafeWriteAt(chr_physics, Vma::ChrWarpFlagsOff, warp_flags);
    (void)SafeWriteAt(chr_physics, Vma::ChrSyncHavokOff, one);

    u64 holder = 0;
    u64 proxy = 0;
    if (SafeReadAt(chr_physics, Vma::ChrProxyHolderOff, holder) && holder >= 0x10000ull &&
        SafeReadAt(holder, Vma::ChrProxyPtrOff, proxy) && proxy >= 0x10000ull) {
        (void)SafeWriteAt(proxy, Vma::ChrProxyPosOff, pos4);
    }
    (void)SafeWriteAt(chr_physics, Vma::ChrWarpFlagClearOff, zero);
}

void StepFlightMovement(const LivePointers& lp) noexcept {
    if (!lp.in_world || lp.chr_physics < 0x10000ull) {
        g_last_fly_step = {};
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    float wall_dt = 1.0f / 60.0f;
    if (g_last_fly_step != std::chrono::steady_clock::time_point{}) {
        wall_dt = std::chrono::duration<float>(now - g_last_fly_step).count();
    }
    g_last_fly_step = now;
    if (InUiOrGameMenu()) {
        return;
    }

    float kb_fwd = 0.0f;
    float kb_right = 0.0f;
    float kb_up = 0.0f;
    bool kb_fast = false;
    bool kb_slow = false;
    bool kb_any = false;

    if (SDL_WasInit(SDL_INIT_VIDEO)) {
        int num_keys = 0;
        const bool* keys = SDL_GetKeyboardState(&num_keys);
        if (keys && num_keys > 0) {
            RefreshFlyKeyCacheIfNeeded();
            if (AnyScancodeDown(keys, num_keys, g_fly_keys.fwd, SDL_SCANCODE_W))   { kb_fwd += 1.0f; kb_any = true; }
            if (AnyScancodeDown(keys, num_keys, g_fly_keys.back, SDL_SCANCODE_S))  { kb_fwd -= 1.0f; kb_any = true; }
            if (AnyScancodeDown(keys, num_keys, g_fly_keys.right, SDL_SCANCODE_D)) { kb_right += 1.0f; kb_any = true; }
            if (AnyScancodeDown(keys, num_keys, g_fly_keys.left, SDL_SCANCODE_A))  { kb_right -= 1.0f; kb_any = true; }
            if (SDL_SCANCODE_SPACE < num_keys && keys[SDL_SCANCODE_SPACE])         { kb_up += 1.0f; kb_any = true; }
            if (!g_fly_keys.walk_uses_ctrl &&
                ((SDL_SCANCODE_LCTRL < num_keys && keys[SDL_SCANCODE_LCTRL]) ||
                 (SDL_SCANCODE_RCTRL < num_keys && keys[SDL_SCANCODE_RCTRL]))) {
                kb_up -= 1.0f;
                kb_any = true;
            }
            if (ScancodeListOrPairDown(keys, num_keys, g_fly_keys.sprint,
                                       SDL_SCANCODE_LSHIFT, SDL_SCANCODE_RSHIFT)) {
                kb_fast = true;
                kb_any = true;
            }
            if (ScancodeListOrPairDown(keys, num_keys, g_fly_keys.walk,
                                       SDL_SCANCODE_LALT, SDL_SCANCODE_RALT)) {
                kb_slow = true;
                kb_any = true;
            }
        }
    }

    // Use keyboard exclusively whenever any keyboard flight key is down so bindings.c's
    // synthesized pad stick/Circle(Space/Shift) never double-counts or triggers fast speed on Space.
    float move_fwd = kb_any ? kb_fwd : g_pad_fwd.load(std::memory_order_relaxed);
    float move_right = kb_any ? kb_right : g_pad_right.load(std::memory_order_relaxed);
    float move_up = kb_any ? kb_up : g_pad_up.load(std::memory_order_relaxed);
    const bool fast_mod = kb_any ? kb_fast : g_pad_fast.load(std::memory_order_relaxed);
    const bool slow_mod = kb_any ? kb_slow : g_pad_slow.load(std::memory_order_relaxed);

    move_fwd = std::clamp(move_fwd, -1.0f, 1.0f);
    move_right = std::clamp(move_right, -1.0f, 1.0f);
    move_up = std::clamp(move_up, -1.0f, 1.0f);
    if (std::fabs(move_fwd) < 1e-4f && std::fabs(move_right) < 1e-4f &&
        std::fabs(move_up) < 1e-4f) {
        return;
    }

    float cam_fwd[3]{};
    float cam_right[3]{};
    float cam_dt = wall_dt;
    if (!BbCameraFollow::GetLatestCameraBasis(cam_fwd, cam_right, cam_dt)) {
        return;
    }
    const float dt = std::clamp(wall_dt > 0.0f ? wall_dt : cam_dt, 1.0f / 2000.0f, 0.05f);

    float delta[3]{};
    ComputeFlightDelta(cam_fwd, cam_right, move_fwd, move_right, move_up, fast_mod, slow_mod, dt,
                       delta);

    float pos[3]{};
    if (!SafeReadAt(lp.chr_physics, Vma::ChrPosOff, pos)) {
        return;
    }
    if (!std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2])) {
        return;
    }
    pos[0] += delta[0];
    pos[1] += delta[1];
    pos[2] += delta[2];
    ApplyPlayerPosition(lp.chr_physics, pos);
}

void RevertAll(u64 base, const LivePointers& lp) noexcept {
    RevertAllDbgBools(base, lp.dbg_ready);
    if (lp.in_world && lp.chr_data >= 0x10000ull) {
        SyncChrFlags(lp.chr_data, 0u);
    } else {
        g_last_chr_data = 0;
        g_owned_chr_flags = 0;
    }
    if (lp.in_world && lp.chr_ctrl >= 0x10000ull) {
        SyncNoMapHitFlag(lp.chr_ctrl, false);
    } else {
        g_last_chr_ctrl = 0;
        g_owned_no_map_hit = false;
    }
    if (lp.in_world && lp.local_player >= 0x10000ull) {
        SyncNoGravityFlag(lp.local_player, false);
    } else {
        g_last_player_ins = 0;
        g_owned_no_gravity = false;
    }
    g_fly_active.store(false, std::memory_order_relaxed);
    g_unlock_all_lamps_live.store(false, std::memory_order_release);
    g_last_fly_step = {};
    g_pad_fwd.store(0.0f, std::memory_order_relaxed);
    g_pad_right.store(0.0f, std::memory_order_relaxed);
    g_pad_up.store(0.0f, std::memory_order_relaxed);
    g_pad_fast.store(false, std::memory_order_relaxed);
    g_pad_slow.store(false, std::memory_order_relaxed);
    g_frozen_echoes.reset();
}

void EnsureMinimumBulletsAndVials(u64 base, const LivePointers& lp) noexcept {
    if (!g_refill_ready || !lp.in_world) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (g_last_stock_refill != std::chrono::steady_clock::time_point{} &&
        now - g_last_stock_refill < std::chrono::milliseconds{500}) {
        return;
    }

    using CountFn = s32(BB_GAME_ABI*)(u64 player);
    const s32 cur_bullets = reinterpret_cast<CountFn>(base + Vma::GetQuicksilverBullets)(lp.local_player);
    const s32 cur_vials = reinterpret_cast<CountFn>(base + Vma::GetBloodVials)(lp.local_player);
    const s32 need_bullets = std::max(0, kMinInfiniteStock - cur_bullets);
    const s32 need_vials = std::max(0, kMinInfiniteStock - cur_vials);
    if (need_bullets == 0 && need_vials == 0) {
        return;
    }

    u64 map_item_man = 0;
    u64 vtable = 0;
    if (!SafeRead(base + Vma::MapItemManPtr, map_item_man) ||
        !SafeRead(map_item_man, vtable) || vtable != base + Vma::MapItemManVtable) {
        return;
    }

    struct GiveEntry {
        u32 handle;
        u32 item_id;
        s32 count;
        s32 extra;
    };
    struct GiveList {
        u32 count;
        GiveEntry entries[6];
    };

    GiveList list{};
    if (need_bullets > 0) {
        list.entries[list.count++] = {kGoodsHandleBase | kQuicksilverId,
                                      kGoodsItemBase | kQuicksilverId, need_bullets, -1};
    }
    if (need_vials > 0) {
        list.entries[list.count++] = {kGoodsHandleBase | kBloodVialId,
                                      kGoodsItemBase | kBloodVialId, need_vials, -1};
    }

    using GiveFn = void(BB_GAME_ABI*)(u64 map_item_man, GiveList* list);
    reinterpret_cast<GiveFn>(base + Vma::GiveItems)(map_item_man, &list);
    g_last_stock_refill = now;
}

void ExecuteKillNearbyEnemies(u64 base, const LivePointers& lp, float radius_m) noexcept {
    if (!lp.in_world || lp.chr_physics < 0x10000ull) {
        SetLastMessage("Load into a character first.", "Сначала загрузите персонажа в мир.", true);
        return;
    }
    float my_pos[3] = {};
    if (!SafeReadAt(lp.chr_physics, Vma::ChrPosOff, my_pos)) {
        SetLastMessage("Could not read player position.",
                       "Не удалось определить позицию игрока.", true);
        return;
    }

    s32 blocks = 0;
    u64 block_array = 0;
    if (!SafeReadAt(lp.world_chr_man, Vma::WorldBlocksCountOff, blocks) ||
        !SafeReadAt(lp.world_chr_man, Vma::WorldBlocksArrayOff, block_array) ||
        block_array < 0x10000ull) {
        return;
    }

    const float radius_sq = radius_m * radius_m;
    using SetHpFn = void(BB_GAME_ABI*)(u64 hp_block, s32 new_hp, s32 clear_regain, s32 from_hit,
                                       float regain_rate);
    auto set_hp = reinterpret_cast<SetHpFn>(base + Vma::SetHp);

    int killed = 0;
    const s32 max_blocks = std::clamp(blocks, 0, 64);
    for (s32 b = 0; b < max_blocks; ++b) {
        const u64 block_entry = block_array + static_cast<u64>(b) * Vma::WorldBlockStride;
        s32 count = 0;
        u64 chars = 0;
        if (!SafeReadAt(block_entry, Vma::BlockChrCountOff, count) ||
            !SafeReadAt(block_entry, Vma::BlockChrArrayOff, chars) || chars < 0x10000ull) {
            continue;
        }
        const s32 max_chars = std::clamp(count, 0, 1024);
        for (s32 i = 0; i < max_chars; ++i) {
            u64 chr = 0;
            if (!SafeReadAt(chars, static_cast<u64>(i) * Vma::BlockChrEntryStride, chr) ||
                chr < 0x10000ull || chr == lp.local_player) {
                continue;
            }
            s32 team = 0;
            if (!SafeReadAt(chr, Vma::ChrTeamOff, team) || !IsHostileEnemyTeam(team)) {
                continue;
            }
            u64 mods = 0, data = 0, phys = 0;
            if (!SafeReadAt(chr, Vma::ChrModulesOff, mods) || mods < 0x10000ull ||
                !SafeReadAt(mods, Vma::ChrDataModuleOff, data) || data < 0x10000ull ||
                !SafeReadAt(mods, Vma::ChrPhysicsModuleOff, phys) || phys < 0x10000ull) {
                continue;
            }
            s32 hp = 0, max_hp = 0;
            if (!SafeReadAt(data, Vma::ChrHpOff, hp) || !SafeReadAt(data, Vma::ChrMaxHpOff, max_hp) ||
                hp <= 0 || max_hp <= 0) {
                continue;
            }
            float pos[3] = {};
            if (!SafeReadAt(phys, Vma::ChrPosOff, pos)) {
                continue;
            }
            const float dx = pos[0] - my_pos[0];
            const float dy = pos[1] - my_pos[1];
            const float dz = pos[2] - my_pos[2];
            if (dx * dx + dy * dy + dz * dz > radius_sq) {
                continue;
            }
            set_hp(data + Vma::ChrHpBlockOff, 0, 1, 1, 0.0f);
            ++killed;
        }
    }

    char en[128], ru[128];
    if (killed > 0) {
        std::snprintf(en, sizeof(en), "Defeated %d nearby hostile enemy(ies).", killed);
        std::snprintf(ru, sizeof(ru), "Уничтожено врагов поблизости: %d.", killed);
    } else {
        std::snprintf(en, sizeof(en), "No hostile enemies found within %.0fm.", radius_m);
        std::snprintf(ru, sizeof(ru), "Враждебных врагов в радиусе %.0f м не найдено.", radius_m);
    }
    SetLastMessage(en, ru, false);
}

void UpdateNeedsTickFlagLocked() noexcept {
    const bool keep_ticking =
        g_desired.AnyActive() || g_pending_insight.has_value() || g_pending_full_recover ||
        g_pending_kill_radius > 0.0f || g_pending_warp_bonfire.has_value() ||
        g_pending_teleport.has_value() || g_pending_same_map_pin.has_value() ||
        g_pending_arrival_tp.has_value() ||
        g_owned_chr_flags != 0 || g_owned_dbg_bits != 0 ||
        g_owned_no_gravity || g_owned_no_map_hit || g_frozen_echoes.has_value();
    g_needs_tick.store(keep_ticking, std::memory_order_release);
}

std::uint64_t QueryRealUnlockedLampMask(u64 base) noexcept {
    if (base == 0) {
        return 0ull;
    }
    using IsEventFlagFn = u8(BB_GAME_ABI*)(void*, s32);
    auto is_flag_fn = reinterpret_cast<IsEventFlagFn>(base + Vma::IsEventFlag);
    // Bypass Unlock All Lamps spoofing briefly on the main thread so the Travel UI always
    // reflects the save file's genuine lit/unlit lamp status.
    const bool prev_spoof = g_unlock_all_lamps_live.exchange(false, std::memory_order_acq_rel);
    std::uint64_t mask = 0ull;
    for (std::size_t i = 0; i < BbLampBonfire::kLamps.size(); ++i) {
        if (is_flag_fn(nullptr, BbLampBonfire::kLamps[i].unlock_flag) != 0u) {
            mask |= (1ull << i);
        }
    }
    if (prev_spoof) {
        g_unlock_all_lamps_live.store(true, std::memory_order_release);
    }
    return mask;
}

void ExecuteInstantWarpToLamp(u64 base, const LivePointers& lp, s32 bonfire_id) noexcept {
    if (base == 0 || !lp.in_world || !IsValidWarpDestinationId(bonfire_id)) {
        return;
    }
    // Cancel any active Rest-at-Lamps session cleanly before starting a stage reload.
    BbLampBonfire::AbortSessionForExternalWarp();

    // Disable Flight & No Map Hit so the Hunter lands cleanly on the floor at the target lamp.
    {
        std::scoped_lock lock{g_mutex};
        g_desired.fly = false;
        g_desired.no_map_hit = false;
    }
    SyncNoMapHitFlag(lp.chr_ctrl, false);
    SyncNoGravityFlag(lp.local_player, false);
    g_fly_active.store(false, std::memory_order_relaxed);
    g_last_fly_step = {};

    using IsEventFlagFn       = u8(BB_GAME_ABI*)(void*, s32);
    using VoidGuestFn         = void(BB_GAME_ABI*)();
    using WarpByReturnPointFn = void(BB_GAME_ABI*)(s32);

    s32 dest_id = bonfire_id;
    const char* name_en = "Hunter's Dream";
    const char* name_ru = "Сон Охотника";
    if (bonfire_id == BbLampBonfire::kDreamDefaultBonfireId) {
        auto is_flag_fn = reinterpret_cast<IsEventFlagFn>(base + Vma::IsEventFlag);
        if (is_flag_fn(nullptr, BbLampBonfire::ProgFlag::FirstDreamVisit) != 0u) {
            dest_id = BbLampBonfire::kDreamFirstVisitBonfireId;
        }
    } else if (const auto* lamp = BbLampBonfire::FindLampByBonfireId(bonfire_id)) {
        name_en = lamp->name_en;
        name_ru = lamp->name_ru;
    }

    // Native pre-warp recover & storage auto-refill (same sequence as common EV 7200 / headstones).
    auto req_recover = reinterpret_cast<VoidGuestFn>(base + BbLampBonfire::Vma::RequestFullRecover);
    req_recover();
    auto clear_blood_bullets = reinterpret_cast<VoidGuestFn>(base + BbLampBonfire::Vma::ClearBloodBullets);
    clear_blood_bullets();
    auto refill_storage = reinterpret_cast<VoidGuestFn>(base + BbLampBonfire::Vma::StorageAutoRefill);
    refill_storage();

    std::fprintf(stderr, "[bb-travel] Instant warp -> bonfire_id=%d (dest=%d, %s)\n",
                 bonfire_id, dest_id, name_en);
    auto warp_fn = reinterpret_cast<WarpByReturnPointFn>(base + BbLampBonfire::Vma::WarpByReturnPoint);
    warp_fn(dest_id);

    char en[128], ru[128];
    std::snprintf(en, sizeof(en), "Warping to %s...", name_en);
    std::snprintf(ru, sizeof(ru), "Перемещение: %s...", name_ru);
    SetLastMessage(en, ru, false);
}

void PublishStatus(u64 base, const LivePointers& lp, const ToggleState& effective,
                   bool online_blocked) noexcept {
    Status next{};
    {
        std::scoped_lock lock{g_status_mutex};
        next.last_message_en = g_status.last_message_en;
        next.last_message_ru = g_status.last_message_ru;
        next.last_error = g_status.last_error;
    }
    next.hooks_ready = g_hooks_ready.load(std::memory_order_acquire);
    next.in_world = lp.in_world;
    next.online_blocked = online_blocked;
    next.toggles = effective;
    if (lp.in_world) {
        (void)SafeReadAt(lp.player_game_data, Vma::PgdInsightOff, next.current_insight);
        (void)SafeReadAt(lp.player_game_data, Vma::PgdEchoesOff, next.current_echoes);
        (void)SafeReadAt(lp.chr_data, Vma::ChrHpOff, next.current_hp);
        (void)SafeReadAt(lp.chr_data, Vma::ChrMaxHpOff, next.max_hp);
        next.current_packed_map = ReadCurrentPackedMap(base);
        next.unlocked_lamp_mask = QueryRealUnlockedLampMask(base);
        float pos[3]{};
        if (lp.chr_physics >= 0x10000ull && SafeReadAt(lp.chr_physics, Vma::ChrPosOff, pos) &&
            std::isfinite(pos[0]) && std::isfinite(pos[1]) && std::isfinite(pos[2])) {
            next.current_pos[0] = pos[0];
            next.current_pos[1] = pos[1];
            next.current_pos[2] = pos[2];
            next.has_pos = true;
        }
        float rot[4]{};
        if (lp.chr_physics >= 0x10000ull && SafeReadAt(lp.chr_physics, Vma::ChrRotOff, rot) &&
            std::isfinite(rot[1])) {
            constexpr float kRadToDeg = 180.0f / 3.14159265358979323846f;
            next.current_char_rot_deg = std::remainder(rot[1] * kRadToDeg, 360.0f);
            next.has_char_rot = true;
        }
        float cam_yaw = 0.0f, cam_pitch = 0.0f;
        if (BbGuestHooks::GetCurrentCameraAnglesDeg(cam_yaw, cam_pitch)) {
            next.current_cam_yaw_deg = cam_yaw;
            next.current_cam_pitch_deg = cam_pitch;
            next.has_cam = true;
        }
    }
    std::scoped_lock lock{g_status_mutex};
    g_status = std::move(next);
}

} // namespace

// ---- Pure helpers ----

u16 ComputeDesiredChrFlags(const ToggleState& t) noexcept {
    u16 mask = 0u;
    if (t.god_mode)        mask |= Vma::ChrFlagNoDead;
    if (t.no_damage)       mask |= Vma::ChrFlagNoDamage;
    if (t.no_hit)          mask |= Vma::ChrFlagNoHit;
    if (t.fly)             mask |= Vma::ChrFlagNoMove;
    if (t.inf_stamina)     mask |= Vma::ChrFlagNoStamina;
    if (t.inf_consumables) mask |= Vma::ChrFlagNoGoodsConsume;
    return mask;
}

bool ShouldEnableNoMapHit(const ToggleState& t) noexcept {
    return t.fly && t.no_map_hit;
}

bool IsHostileEnemyTeam(s32 team) noexcept {
    // Verified from eboot.bin relation tables & bloodborne_party.h:4415:
    //   6  = friendly / quest NPCs (Doll, Eileen, Alfred, Chapel Dweller, etc.)
    //   19 = host player, 20 = co-op guest, 21 = invader
    //   23..25 = hostile enemies / mobs / bosses
    return team >= 23 && team <= 25;
}

void ComputeFlightDelta(const float cam_fwd[3], const float cam_right[3], float move_fwd,
                        float move_right, float move_up, bool fast_mod, bool slow_mod, float dt,
                        float out_delta[3]) noexcept {
    out_delta[0] = 0.0f;
    out_delta[1] = 0.0f;
    out_delta[2] = 0.0f;
    if (!std::isfinite(dt) || dt <= 0.0f) {
        return;
    }
    float vx = cam_fwd[0] * move_fwd + cam_right[0] * move_right;
    float vy = cam_fwd[1] * move_fwd + cam_right[1] * move_right + move_up;
    float vz = cam_fwd[2] * move_fwd + cam_right[2] * move_right;
    const float len_sq = vx * vx + vy * vy + vz * vz;
    if (!std::isfinite(len_sq) || len_sq <= 1e-8f) {
        return;
    }
    // Normalize only when combined input magnitude exceeds 1.0 (keeps diagonal speed uniform
    // while preserving smooth partial analog-stick deflection).
    if (len_sq > 1.0f) {
        const float inv = 1.0f / std::sqrt(len_sq);
        vx *= inv;
        vy *= inv;
        vz *= inv;
    }
    float speed = kFlySpeedNormal;
    if (fast_mod && !slow_mod) {
        speed = kFlySpeedFast;
    } else if (slow_mod && !fast_mod) {
        speed = kFlySpeedSlow;
    }
    const float dist = speed * dt;
    out_delta[0] = vx * dist;
    out_delta[1] = vy * dist;
    out_delta[2] = vz * dist;
}

bool IsValidWarpDestinationId(s32 bonfire_id) noexcept {
    return bonfire_id == BbLampBonfire::kDreamDefaultBonfireId ||
           BbLampBonfire::FindLampByBonfireId(bonfire_id) != nullptr;
}

bool IsUnlockableLampOrHeadstoneFlag(s32 flag_id) noexcept {
    if (flag_id >= 12105030 && flag_id <= 12105034) {
        return true;
    }
    if (flag_id < kPlayableLampFlags.front() || flag_id > kPlayableLampFlags.back()) {
        return false;
    }
    const s32 rem = flag_id % 10000;
    if (rem < 7810 || rem > 7870 || (rem % 20) != 10) {
        return false;
    }
    return std::binary_search(kPlayableLampFlags.begin(), kPlayableLampFlags.end(), flag_id);
}

bool ShouldSpoofEventFlag(std::int32_t flag_id) noexcept {
    if (!g_unlock_all_lamps_live.load(std::memory_order_relaxed)) [[likely]] {
        return false;
    }
    return IsUnlockableLampOrHeadstoneFlag(flag_id);
}

bool IsUnlockAllLampsRequested() noexcept {
    if (IsOnlineBlocked()) {
        return false;
    }
    std::scoped_lock lock{g_mutex};
    return g_desired.unlock_all_lamps;
}

// ---- Public runtime API ----

void PatchImage(unsigned char* image, u64 size) {
    g_image_base.store(reinterpret_cast<u64>(image), std::memory_order_release);
    g_image_size.store(size, std::memory_order_release);
    const bool ok = image && Vma::SetHp + kPrologueSetHp.size() <= size &&
                    std::memcmp(image + Vma::SetHp, kPrologueSetHp.data(),
                                kPrologueSetHp.size()) == 0;
    auto check_r15 = [&](u64 vma) {
        return image && vma + kPrologueR15R14.size() <= size &&
               std::memcmp(image + vma, kPrologueR15R14.data(), kPrologueR15R14.size()) == 0;
    };
    g_refill_ready = check_r15(Vma::GiveItems) && check_r15(Vma::GetQuicksilverBullets) &&
                     check_r15(Vma::GetBloodVials);
    bool lamp_hook_ok = false;
    if (ok && check_r15(Vma::IsEventFlag)) {
        lamp_hook_ok = Core::InstallGuestCodeHook(
            image + Vma::IsEventFlag,
            std::span<const u8>(kPrologueR15R14.data(), kPrologueR15R14.size()),
            Vma::IsEventFlag, &OnIsEventFlag, &g_skip_is_event_flag);
    }
    g_lamp_hook_ready.store(lamp_hook_ok, std::memory_order_release);
    g_hooks_ready.store(ok, std::memory_order_release);
    if (ok && !IsOnlineBlocked()) {
        const u32 saved_mask =
            BbSettings::Get().saved_cheat_toggles_mask.load(std::memory_order_relaxed) &
            BbSettings::CheatToggleBit::AllSafeMask;
        if (saved_mask != 0u) {
            std::scoped_lock lock{g_mutex};
            g_desired = ToggleStateFromSavedMask(saved_mask);
            g_needs_tick.store(true, std::memory_order_release);
            const std::string desc = BbSettings::FormatSavedCheatToggles(saved_mask);
            std::fprintf(stderr, "[bb-cheats] restored saved offline toggles: %s\n", desc.c_str());
        }
    }
    std::fprintf(stderr, "[bb-cheats] 1.09 hooks %s (lamp_hook=%s, base=0x%llx)\n",
                 ok ? "verified" : "MISMATCH — disabled",
                 lamp_hook_ok ? "ok" : "off",
                 static_cast<unsigned long long>(reinterpret_cast<u64>(image)));
}

bool NeedsTick() noexcept {
    return g_needs_tick.load(std::memory_order_relaxed) ||
           g_want_refresh.load(std::memory_order_relaxed) ||
           BbSettings::Get().dbg_freeze_world_ab.load(std::memory_order_relaxed) ||
           g_world_freeze_ab_live.load(std::memory_order_relaxed);
}

bool IsWorldFreezeAbLive() noexcept {
    return g_world_freeze_ab_live.load(std::memory_order_relaxed);
}

bool IsFlyActive() noexcept {
    return g_fly_active.load(std::memory_order_relaxed);
}

void FilterPadInput(std::uint32_t* buttons, std::uint8_t* sticks) noexcept {
    const bool fly_live = g_fly_active.load(std::memory_order_relaxed);
    const bool freeze_live = g_world_freeze_ab_live.load(std::memory_order_relaxed);
    if ((!fly_live && !freeze_live) || InUiOrGameMenu()) {
        g_pad_fwd.store(0.0f, std::memory_order_relaxed);
        g_pad_right.store(0.0f, std::memory_order_relaxed);
        g_pad_up.store(0.0f, std::memory_order_relaxed);
        g_pad_fast.store(false, std::memory_order_relaxed);
        g_pad_slow.store(false, std::memory_order_relaxed);
        return;
    }
    if (!fly_live) {
        g_pad_fwd.store(0.0f, std::memory_order_relaxed);
        g_pad_right.store(0.0f, std::memory_order_relaxed);
        g_pad_up.store(0.0f, std::memory_order_relaxed);
        g_pad_fast.store(false, std::memory_order_relaxed);
        g_pad_slow.store(false, std::memory_order_relaxed);
        // WorldFreeze A/B: suppress left-stick locomotion (WASD) and combat/action buttons
        // (R1/R2/L1/L2/face/L3/R3/D-pad) so WASD cannot twitch the Hunter and LMB cannot drive
        // torch/attack upper-body camera-pitch tracking, while keeping mouse / right-stick camera
        // orbit, Options/Esc, and Insert overlay fully responsive.
        if (sticks) {
            sticks[0] = 128u;
            sticks[1] = 128u;
        }
        if (buttons) {
            constexpr u32 kFreezeGameplayButtonsMask =
                0x0002u | // L3
                0x0004u | // R3 (lock-on)
                0x0010u | // D-pad Up
                0x0020u | // D-pad Right
                0x0040u | // D-pad Down
                0x0080u | // D-pad Left
                0x0100u | // L2
                0x0200u | // R2
                0x0400u | // L1
                0x0800u | // R1 (LMB)
                0x1000u | // Triangle
                0x2000u | // Circle
                0x4000u | // Cross
                0x8000u;  // Square
            *buttons &= ~kFreezeGameplayButtonsMask;
        }
        return;
    }
    // OrbisPad button bits (from src/runtime_pad.c):
    //   L3=0x0002, L2=0x0100, R2=0x0200, L1=0x0400, Circle=0x2000, Cross=0x4000
    constexpr u32 kBtnL3     = 0x0002u;
    constexpr u32 kBtnL2     = 0x0100u;
    constexpr u32 kBtnR2     = 0x0200u;
    constexpr u32 kBtnL1     = 0x0400u;
    constexpr u32 kBtnCircle = 0x2000u;

    float pad_r = 0.0f;
    float pad_f = 0.0f;
    if (sticks) {
        auto axis = [](std::uint8_t v) {
            const float n = (static_cast<float>(v) - 128.0f) / 127.0f;
            return std::fabs(n) < 0.16f ? 0.0f : std::clamp(n, -1.0f, 1.0f);
        };
        pad_r = axis(sticks[0]);
        pad_f = -axis(sticks[1]); // Up on Left Stick is 0 -> forward (+1)
    }
    const u32 b = buttons ? *buttons : 0u;
    float pad_u = 0.0f;
    if ((b & kBtnR2) != 0u) pad_u += 1.0f;
    if ((b & kBtnL2) != 0u) pad_u -= 1.0f;
    const bool pad_fast = ((b & (kBtnCircle | kBtnL3)) != 0u);
    const bool pad_slow = ((b & kBtnL1) != 0u);

    g_pad_fwd.store(pad_f, std::memory_order_relaxed);
    g_pad_right.store(pad_r, std::memory_order_relaxed);
    g_pad_up.store(pad_u, std::memory_order_relaxed);
    g_pad_fast.store(pad_fast, std::memory_order_relaxed);
    g_pad_slow.store(pad_slow, std::memory_order_relaxed);

    // Suppress sprint/dodge/jump/R2/L2/L1 buttons so Shift/Space/Ctrl/gamepad flight modifiers
    // never trigger mid-air rolls, attacks, or backsteps while flying.
    if (buttons) {
        *buttons &= ~(kBtnCircle | kBtnL3 | kBtnL2 | kBtnR2 | kBtnL1);
    }
}

void ToggleFlyFromHotkey(bool& out_now_enabled, bool& out_blocked) noexcept {
    out_now_enabled = false;
    out_blocked = false;
    if (IsOnlineBlocked()) {
        out_blocked = true;
        SetLastMessage("Cheats are disabled while Online Co-op is active.",
                       "Читы отключены во время сетевого коопа.", true);
        return;
    }
    if (!g_hooks_ready.load(std::memory_order_acquire)) {
        out_blocked = true;
        return;
    }
    {
        std::scoped_lock lock{g_mutex};
        g_desired.fly = !g_desired.fly;
        out_now_enabled = g_desired.fly;
        g_needs_tick.store(true, std::memory_order_release);
    }
    g_want_refresh.store(true, std::memory_order_release);
}

void SetCapturingFlyHotkey(bool capturing) noexcept {
    g_capturing_fly_hotkey.store(capturing, std::memory_order_release);
    if (!capturing) {
        g_capture_armed.store(false, std::memory_order_relaxed);
    }
}

bool IsCapturingFlyHotkey() noexcept {
    return g_capturing_fly_hotkey.load(std::memory_order_acquire);
}

void BeginFlyHotkeyCapture() noexcept {
    g_capture_armed.store(false, std::memory_order_relaxed);
    g_capturing_fly_hotkey.store(true, std::memory_order_release);
}

bool PollFlyHotkeyCapture(bool& out_cleared) noexcept {
    out_cleared = false;
    if (!g_capturing_fly_hotkey.load(std::memory_order_acquire) || !SDL_WasInit(SDL_INIT_VIDEO)) {
        return false;
    }
    int num_keys = 0;
    const bool* keys = SDL_GetKeyboardState(&num_keys);
    const SDL_MouseButtonFlags mb = SDL_GetMouseState(nullptr, nullptr);

    bool any_clear_down = false;
    std::string pressed;
    if (keys && num_keys > 0) {
        if ((SDL_SCANCODE_ESCAPE < num_keys && keys[SDL_SCANCODE_ESCAPE]) ||
            (SDL_SCANCODE_BACKSPACE < num_keys && keys[SDL_SCANCODE_BACKSPACE]) ||
            (SDL_SCANCODE_DELETE < num_keys && keys[SDL_SCANCODE_DELETE])) {
            any_clear_down = true;
        }
        const std::string god_key = BbSettings::GetKeyBinding(BbSettings::KeyGodMenu);
        const std::string god_tok = god_key.empty() ? std::string("Insert") : god_key;
        for (int sc = 4; sc < std::min(num_keys, int(SDL_SCANCODE_COUNT)); ++sc) {
            if (!keys[sc] || sc == SDL_SCANCODE_ESCAPE || sc == SDL_SCANCODE_BACKSPACE ||
                sc == SDL_SCANCODE_DELETE || sc == SDL_SCANCODE_INSERT) {
                continue;
            }
            const char* raw_name = SDL_GetScancodeName(SDL_Scancode(sc));
            if (!raw_name || !*raw_name) continue;
            std::string name = raw_name;
            if (name == "Return") name = "Enter";
            if (name == god_tok) continue;
            pressed = std::move(name);
            break;
        }
    }
    if (pressed.empty()) {
        if (mb & SDL_BUTTON_MMASK)      pressed = "Mouse Middle";
        else if (mb & SDL_BUTTON_X1MASK) pressed = "Mouse 4";
        else if (mb & SDL_BUTTON_X2MASK) pressed = "Mouse 5";
    }

    // Wait until all captureable keys are released once after clicking the button.
    if (!g_capture_armed.load(std::memory_order_relaxed)) {
        if (!any_clear_down && pressed.empty()) {
            g_capture_armed.store(true, std::memory_order_relaxed);
        }
        return false;
    }

    if (any_clear_down) {
        BbSettings::SetFlyHotkey("");
        BbSettings::Save();
        g_capturing_fly_hotkey.store(false, std::memory_order_release);
        g_capture_armed.store(false, std::memory_order_relaxed);
        out_cleared = true;
        return true;
    }
    if (!pressed.empty()) {
        BbSettings::SetFlyHotkey(pressed);
        BbSettings::Save();
        g_capturing_fly_hotkey.store(false, std::memory_order_release);
        g_capture_armed.store(false, std::memory_order_relaxed);
        return true;
    }
    return false;
}

void RequestStatusRefresh() noexcept {
    g_want_refresh.store(true, std::memory_order_release);
}

void TickOnGameThread() noexcept {
    const u64 base = g_image_base.load(std::memory_order_acquire);
    if (base == 0 || !g_hooks_ready.load(std::memory_order_acquire)) {
        g_needs_tick.store(false, std::memory_order_relaxed);
        g_want_refresh.store(false, std::memory_order_relaxed);
        BbSettings::Get().dbg_freeze_world_ab.store(false, std::memory_order_relaxed);
        g_world_freeze_ab_live.store(false, std::memory_order_release);
        return;
    }

    const bool online_blocked = IsOnlineBlocked();
    const LivePointers lp = ReadLivePointers(base);

    ToggleState desired{};
    std::optional<s32> req_insight;
    bool req_recover = false;
    float req_kill_radius = 0.0f;
    std::optional<s32> req_warp_bonfire;
    std::optional<PendingTeleportRequest> req_teleport;

    {
        std::scoped_lock lock{g_mutex};
        if (online_blocked) {
            // Hard safety lock: automatically clear all cheat toggles if Online Co-op starts.
            if (g_desired.AnyActive()) {
                SetLastMessage("Cheats automatically disabled because Online Co-op is active.",
                               "Читы автоматически отключены: активен сетевой кооп.", false);
            }
            g_desired = ToggleState{};
            g_pending_insight.reset();
            g_pending_full_recover = false;
            g_pending_kill_radius = 0.0f;
            g_pending_warp_bonfire.reset();
            g_pending_teleport.reset();
            g_pending_same_map_pin.reset();
            g_pending_arrival_tp.reset();
        }
        desired = g_desired;
        req_insight = g_pending_insight;
        g_pending_insight.reset();
        req_recover = g_pending_full_recover;
        g_pending_full_recover = false;
        req_kill_radius = g_pending_kill_radius;
        g_pending_kill_radius = 0.0f;
        req_warp_bonfire = g_pending_warp_bonfire;
        g_pending_warp_bonfire.reset();
        req_teleport = g_pending_teleport;
        g_pending_teleport.reset();
    }

    if (online_blocked || !lp.in_world) {
        // Auto-clear Dev A/B World Freeze on main menu, loading screen, map transition, or co-op.
        BbSettings::Get().dbg_freeze_world_ab.store(false, std::memory_order_relaxed);
        g_world_freeze_ab_live.store(false, std::memory_order_release);
        RevertAll(base, lp);
        {
            std::scoped_lock lock{g_mutex};
            if (!online_blocked && g_pending_arrival_tp.has_value()) {
                auto& arr = *g_pending_arrival_tp;
                arr.saw_loading = true;
                arr.settled = false;
                arr.applied_once = false;
                arr.pin_ticks = 0;
                arr.verified_ticks = 0;
                const auto elapsed =
                    std::chrono::steady_clock::now() - arr.armed_at;
                if (elapsed > std::chrono::seconds{45}) {
                    g_pending_arrival_tp.reset();
                }
            }
            UpdateNeedsTickFlagLocked();
        }
        if (g_want_refresh.exchange(false, std::memory_order_acq_rel) || online_blocked) {
            PublishStatus(base, lp, ToggleState{}, online_blocked);
        }
        return;
    }

    const bool freeze_world_live =
        BbSettings::Get().dbg_freeze_world_ab.load(std::memory_order_relaxed);
    g_world_freeze_ab_live.store(freeze_world_live, std::memory_order_release);

    // Apply per-character ChrDataModule (+0x200) flags to LocalPlayer ONLY.
    // While WorldFreeze is active (and not flying), also hold NoAttack + NoMove so
    // PadManipulator::Update (0x15279ff / 0x1527afd) suppresses WASD twitch and LMB aim pitch.
    u16 desired_chr_flags = ComputeDesiredChrFlags(desired);
    if (freeze_world_live && !desired.fly) {
        desired_chr_flags |= static_cast<u16>(Vma::ChrFlagNoAttack | Vma::ChrFlagNoMove);
    }
    SyncChrFlags(lp.chr_data, desired_chr_flags);

    // Apply native DisableMapHit ([+0x58]+0x114 bit 4) strictly while flying, and always
    // restore solid map collision BEFORE re-enabling gravity so turning Fly OFF never
    // leaves the player falling through floors into the void.
    SyncNoMapHitFlag(lp.chr_ctrl, ShouldEnableNoMapHit(desired));
    SyncNoGravityFlag(lp.local_player, desired.fly);
    g_fly_active.store(desired.fly, std::memory_order_relaxed);
    if (desired.fly) {
        StepFlightMovement(lp);
    } else {
        g_last_fly_step = {};
    }

    // Apply WorldChrManDbg static flags cleanly (owned bits only).
    SyncDbgBool(base, lp.dbg_ready, Vma::DbgPlayerNoDead, DbgBitPlayerNoDead, desired.god_mode);
    SyncDbgBool(base, lp.dbg_ready, Vma::DbgPlayerExterminate, DbgBitPlayerExterminate,
                desired.one_shot_kill);
    SyncDbgBool(base, lp.dbg_ready, Vma::DbgAllNoArrowConsume, DbgBitNoArrow,
                desired.inf_consumables);
    SyncDbgBool(base, lp.dbg_ready, Vma::DbgAllNoMagicQty, DbgBitNoMagicQty,
                desired.inf_consumables);
    // If Infinite Bullets & Consumables is active while the player holds 0 bullets/vials,
    // top up held Quicksilver Bullets and Blood Vials to 20 so firearms & tools immediately fire.
    if (desired.inf_consumables) {
        EnsureMinimumBulletsAndVials(base, lp);
    }
    SyncDbgBool(base, lp.dbg_ready, Vma::DbgPlayerHide, DbgBitPlayerHide, desired.stealth);
    SyncDbgBool(base, lp.dbg_ready, Vma::DbgPlayerSilence, DbgBitPlayerSilence, desired.stealth);

    SyncDbgBool(base, lp.dbg_ready, Vma::DbgAllNoAttack, DbgBitAllNoAttack,
                desired.no_enemy_attack);
    SyncDbgBool(base, lp.dbg_ready, Vma::DbgAllNoMove, DbgBitAllNoMove, freeze_world_live);
    SyncDbgBool(base, lp.dbg_ready, Vma::DbgAllNoUpdateAi, DbgBitAllNoUpdateAi,
                desired.freeze_ai || freeze_world_live);

    // Read-only headstone lamp unlock: spoof the 44 lamp flags + 5 headstone flags ONLY while
    // offline inside Hunter's Dream (m21_00_00_00), leaving save-file EventFlags completely untouched.
    const bool unlock_lamps_now = desired.unlock_all_lamps &&
                                  g_lamp_hook_ready.load(std::memory_order_relaxed) &&
                                  (ReadCurrentPackedMap(base) == Vma::HuntersDreamPackedMap);
    g_unlock_all_lamps_live.store(unlock_lamps_now, std::memory_order_release);

    // Freeze Blood Echoes: allow increases, prevent decreases.
    if (desired.freeze_echoes) {
        s32 cur_echoes = 0;
        if (SafeReadAt(lp.player_game_data, Vma::PgdEchoesOff, cur_echoes)) {
            if (!g_frozen_echoes.has_value() || cur_echoes > *g_frozen_echoes) {
                g_frozen_echoes = cur_echoes;
            } else if (cur_echoes < *g_frozen_echoes) {
                (void)SafeWriteAt(lp.player_game_data, Vma::PgdEchoesOff, *g_frozen_echoes);
            }
        }
    } else {
        g_frozen_echoes.reset();
    }

    // One-shot actions.
    if (req_insight.has_value()) {
        const s32 clamped = std::clamp(*req_insight, 0, 99);
        if (SafeWriteAt(lp.player_game_data, Vma::PgdInsightOff, clamped)) {
            char en[96], ru[96];
            std::snprintf(en, sizeof(en), "Insight set to %d.", clamped);
            std::snprintf(ru, sizeof(ru), "Озарение установлено на %d.", clamped);
            SetLastMessage(en, ru, false);
        }
    }

    if (req_recover) {
        const u8 one = 1;
        (void)SafeWriteAt(lp.game_data_man, Vma::RequestFullRecoverOff, one);
        s32 max_hp = 0, max_stam = 0;
        if (SafeReadAt(lp.chr_data, Vma::ChrMaxHpOff, max_hp) && max_hp > 0) {
            (void)SafeWriteAt(lp.chr_data, Vma::ChrHpOff, max_hp);
        }
        if (SafeReadAt(lp.chr_data, Vma::ChrMaxStaminaOff, max_stam) && max_stam > 0) {
            (void)SafeWriteAt(lp.chr_data, Vma::ChrStaminaOff, max_stam);
        }
        SetLastMessage("Full HP, Stamina, and status cured.",
                       "Здоровье, выносливость и эффекты полностью восстановлены.", false);
    }

    if (req_kill_radius > 0.0f) {
        ExecuteKillNearbyEnemies(base, lp, req_kill_radius);
    }

    if (req_warp_bonfire.has_value()) {
        {
            std::scoped_lock lock{g_mutex};
            g_pending_same_map_pin.reset();
            g_pending_arrival_tp.reset();
        }
        ExecuteInstantWarpToLamp(base, lp, *req_warp_bonfire);
        desired.fly = false;
        desired.no_map_hit = false;
    }

    bool teleport_applied = false;
    if (req_teleport.has_value()) {
        const auto& tp = *req_teleport;
        const u32 cur_map = ReadCurrentPackedMap(base) & 0xFFFF0000u;
        const u32 dst_map = tp.target_packed_map & 0xFFFF0000u;
        if (dst_map == 0u || dst_map == cur_map) {
            {
                std::scoped_lock lock{g_mutex};
                g_pending_arrival_tp.reset();
                g_pending_same_map_pin = PendingSameMapPin{
                    .x = tp.x,
                    .y = tp.y,
                    .z = tp.z,
                    .set_char_rot = tp.set_char_rot,
                    .char_rot_deg = tp.char_rot_deg,
                    .ticks_left = 2,
                };
            }
            if (lp.chr_physics >= 0x10000ull) {
                const float new_pos[3] = {tp.x, tp.y, tp.z};
                ApplyPlayerPosition(lp.chr_physics, new_pos, tp.set_char_rot, tp.char_rot_deg);
                BbGuestHooks::SnapCameraPivot();
                if (tp.set_camera) {
                    BbGuestHooks::SnapCameraAnglesDeg(tp.cam_yaw_deg, tp.cam_pitch_deg);
                }
                const u32 area = (cur_map >> 24) & 0xFFu;
                const u32 blk = (cur_map >> 16) & 0xFFu;
                std::fprintf(
                    stderr,
                    "[bb-travel] Coordinate teleport -> m%02u_%02u Pos=(%.2f, %.2f, %.2f) "
                    "Cam=%s(yaw=%.2f, pitch=%+.2f) Rot=%s(%.2f)\n",
                    area, blk, tp.x, tp.y, tp.z, tp.set_camera ? "on" : "off", tp.cam_yaw_deg,
                    tp.cam_pitch_deg, tp.set_char_rot ? "on" : "off", tp.char_rot_deg);
                teleport_applied = true;
                char en[160], ru[160];
                if (tp.set_camera) {
                    std::snprintf(en, sizeof(en),
                                  "Teleported to (%.2f, %.2f, %.2f) Cam=(yaw=%.2f, pitch=%+.2f).",
                                  tp.x, tp.y, tp.z, tp.cam_yaw_deg, tp.cam_pitch_deg);
                    std::snprintf(ru, sizeof(ru),
                                  "Телепорт в (%.2f, %.2f, %.2f) Cam=(yaw=%.2f, pitch=%+.2f).",
                                  tp.x, tp.y, tp.z, tp.cam_yaw_deg, tp.cam_pitch_deg);
                } else {
                    std::snprintf(en, sizeof(en), "Teleported to (%.2f, %.2f, %.2f).", tp.x, tp.y,
                                  tp.z);
                    std::snprintf(ru, sizeof(ru), "Телепорт в (%.2f, %.2f, %.2f).", tp.x, tp.y,
                                  tp.z);
                }
                SetLastMessage(en, ru, false);
            }
        } else {
            s32 dest_bonfire = tp.preferred_bonfire_id;
            if (!IsValidWarpDestinationId(dest_bonfire)) {
                dest_bonfire = FindDefaultBonfireForPackedMap(dst_map, tp.x, tp.y, tp.z);
            }
            if (IsValidWarpDestinationId(dest_bonfire)) {
                {
                    std::scoped_lock lock{g_mutex};
                    g_pending_same_map_pin.reset();
                    g_pending_arrival_tp = PendingArrivalTeleport{
                        .x = tp.x,
                        .y = tp.y,
                        .z = tp.z,
                        .src_packed_map = cur_map,
                        .target_packed_map = dst_map,
                        .src_chr_physics = lp.chr_physics,
                        .set_camera = tp.set_camera,
                        .cam_yaw_deg = tp.cam_yaw_deg,
                        .cam_pitch_deg = tp.cam_pitch_deg,
                        .set_char_rot = tp.set_char_rot,
                        .char_rot_deg = tp.char_rot_deg,
                        .saw_loading = false,
                        .settled = false,
                        .applied_once = false,
                        .pin_ticks = 0,
                        .verified_ticks = 0,
                        .reapplies = 0,
                        .armed_at = std::chrono::steady_clock::now(),
                    };
                }
                ExecuteInstantWarpToLamp(base, lp, dest_bonfire);
                desired.fly = false;
                desired.no_map_hit = false;
                teleport_applied = true;
                const u32 src_area = (cur_map >> 24) & 0xFFu;
                const u32 src_blk = (cur_map >> 16) & 0xFFu;
                const u32 area = (dst_map >> 24) & 0xFFu;
                const u32 blk = (dst_map >> 16) & 0xFFu;
                std::fprintf(
                    stderr,
                    "[bb-travel] Cross-map coordinate teleport armed: m%02u_%02u -> m%02u_%02u "
                    "Pos=(%.2f, %.2f, %.2f) (bonfire=%d)\n",
                    src_area, src_blk, area, blk, tp.x, tp.y, tp.z, dest_bonfire);
                char en[160], ru[160];
                std::snprintf(en, sizeof(en),
                              "Warping to m%02u_%02u -> auto-teleport (%.2f, %.2f, %.2f)...",
                              area, blk, tp.x, tp.y, tp.z);
                std::snprintf(ru, sizeof(ru),
                              "Переход в m%02u_%02u -> авто-телепорт (%.2f, %.2f, %.2f)...",
                              area, blk, tp.x, tp.y, tp.z);
                SetLastMessage(en, ru, false);
            } else {
                const u32 area = (dst_map >> 24) & 0xFFu;
                const u32 blk = (dst_map >> 16) & 0xFFu;
                char en[160], ru[160];
                std::snprintf(en, sizeof(en),
                              "Cannot auto-warp to map m%02u_%02u (enter that map first, then teleport).",
                              area, blk);
                std::snprintf(ru, sizeof(ru),
                              "Нет лампы для m%02u_%02u (зайдите на эту карту и телепортируйтесь по координатам).",
                              area, blk);
                SetLastMessage(en, ru, true);
            }
        }
    } else {
        // Hold same-map coordinate pin for 2 extra ticks so Havok character proxy settles to 0.00 cm
        // even when teleporting mid-stride or onto stairs/slopes.
        std::optional<PendingSameMapPin> pin;
        {
            std::scoped_lock lock{g_mutex};
            if (g_pending_same_map_pin.has_value()) {
                pin = g_pending_same_map_pin;
                if (--g_pending_same_map_pin->ticks_left <= 0) {
                    g_pending_same_map_pin.reset();
                }
            }
        }
        if (pin.has_value() && lp.chr_physics >= 0x10000ull) {
            const float new_pos[3] = {pin->x, pin->y, pin->z};
            ApplyPlayerPosition(lp.chr_physics, new_pos, pin->set_char_rot, pin->char_rot_deg);
            teleport_applied = true;
        }
    }

    // Complete pending cross-map coordinate teleport once NowLoading closes completely,
    // wait wall-clock settle (FPS-independent), apply position, and actively verify that
    // Bloodborne's post-warp lamp spawn finalizer does not snap the player back to the lamp.
    {
        bool arrived_done = false;
        u32 done_map = 0u;
        float done_x = 0.0f, done_y = 0.0f, done_z = 0.0f;
        bool done_set_cam = false, done_set_rot = false;
        float done_yaw = 0.0f, done_pitch = 0.0f, done_rot = 0.0f;
        int done_reapplies = 0;

        {
            std::scoped_lock lock{g_mutex};
            if (g_pending_arrival_tp.has_value()) {
                auto& arr = *g_pending_arrival_tp;
                const auto now = std::chrono::steady_clock::now();
                const auto elapsed = now - arr.armed_at;
                const u32 cur_map = ReadCurrentPackedMap(base) & 0xFFFF0000u;
                const bool loading_screen_open = IsNowLoadingScreenOpen(base);

                if (elapsed > std::chrono::seconds{45}) {
                    std::fprintf(stderr,
                                 "[bb-travel] Cross-map arrival teleport timed out (cur=0x%08x dst=0x%08x loading=%d)\n",
                                 cur_map, arr.target_packed_map, loading_screen_open ? 1 : 0);
                    g_pending_arrival_tp.reset();
                } else if (loading_screen_open) {
                    // Wait until NowLoading is 100% closed (GlobalState+0x08 clears early while
                    // FastLoad runs NowLoading at 300+ FPS!).
                    arr.saw_loading = true;
                    arr.settled = false;
                    arr.applied_once = false;
                    arr.pin_ticks = 0;
                    arr.verified_ticks = 0;
                } else if (cur_map == arr.target_packed_map && lp.chr_physics >= 0x10000ull &&
                           (arr.saw_loading || lp.chr_physics != arr.src_chr_physics ||
                            elapsed >= std::chrono::milliseconds{350})) {
                    if (!arr.settled) {
                        arr.settled = true;
                        arr.arrived_at = now;
                    }
                    // FPS-independent wall-clock settle after NowLoading closes so the lamp
                    // spawn/fade-in initializes Havok before our first placement.
                    if (now - arr.arrived_at >= std::chrono::milliseconds{220}) {
                        const float new_pos[3] = {arr.x, arr.y, arr.z};
                        float live_pos[3] = {0.0f, 0.0f, 0.0f};
                        const bool have_live =
                            SafeReadAt(lp.chr_physics, Vma::ChrPosOff, live_pos);
                        float d2 = 1e9f;
                        if (have_live) {
                            const float dx = live_pos[0] - arr.x;
                            const float dy = live_pos[1] - arr.y;
                            const float dz = live_pos[2] - arr.z;
                            d2 = dx * dx + dy * dy + dz * dz;
                        }
                        const bool snapback = arr.applied_once && arr.pin_ticks >= 3 &&
                                              d2 > (1.5f * 1.5f);
                        if (!arr.applied_once || arr.pin_ticks < 3 ||
                            (snapback && arr.reapplies < 20)) {
                            ApplyPlayerPosition(lp.chr_physics, new_pos, arr.set_char_rot,
                                                arr.char_rot_deg);
                            BbGuestHooks::SnapCameraPivot();
                            if (arr.set_camera) {
                                BbGuestHooks::SnapCameraAnglesDeg(arr.cam_yaw_deg,
                                                                  arr.cam_pitch_deg);
                            }
                            if (!arr.applied_once) {
                                arr.applied_once = true;
                                arr.verified_since = now;
                                arr.verified_ticks = 0;
                            } else if (snapback) {
                                ++arr.reapplies;
                                arr.pin_ticks = 0;
                                arr.verified_since = now;
                                arr.verified_ticks = 0;
                            }
                            ++arr.pin_ticks;
                        } else {
                            ++arr.verified_ticks;
                            if (arr.verified_ticks >= 4 &&
                                (now - arr.verified_since >= std::chrono::milliseconds{550} ||
                                 arr.reapplies >= 20)) {
                                arrived_done = true;
                                done_map = cur_map;
                                done_x = arr.x;
                                done_y = arr.y;
                                done_z = arr.z;
                                done_set_cam = arr.set_camera;
                                done_yaw = arr.cam_yaw_deg;
                                done_pitch = arr.cam_pitch_deg;
                                done_set_rot = arr.set_char_rot;
                                done_rot = arr.char_rot_deg;
                                done_reapplies = arr.reapplies;
                                g_pending_arrival_tp.reset();
                            }
                        }
                    }
                }
            }
        }

        if (arrived_done) {
            teleport_applied = true;
            const u32 area = (done_map >> 24) & 0xFFu;
            const u32 blk = (done_map >> 16) & 0xFFu;
            std::fprintf(
                stderr,
                "[bb-travel] Arrived & teleported -> m%02u_%02u Pos=(%.2f, %.2f, %.2f) "
                "Cam=%s(yaw=%.2f, pitch=%+.2f) Rot=%s(%.2f) (reapplies=%d)\n",
                area, blk, done_x, done_y, done_z, done_set_cam ? "on" : "off", done_yaw,
                done_pitch, done_set_rot ? "on" : "off", done_rot, done_reapplies);
            char en[160], ru[160];
            if (done_set_cam) {
                std::snprintf(
                    en, sizeof(en),
                    "Arrived & teleported to (%.2f, %.2f, %.2f) Cam=(yaw=%.2f, pitch=%+.2f).",
                    done_x, done_y, done_z, done_yaw, done_pitch);
                std::snprintf(
                    ru, sizeof(ru),
                    "Прибытие: телепорт в (%.2f, %.2f, %.2f) Cam=(yaw=%.2f, pitch=%+.2f).",
                    done_x, done_y, done_z, done_yaw, done_pitch);
            } else {
                std::snprintf(en, sizeof(en), "Arrived & teleported to (%.2f, %.2f, %.2f).",
                              done_x, done_y, done_z);
                std::snprintf(ru, sizeof(ru), "Прибытие: телепорт в (%.2f, %.2f, %.2f).",
                              done_x, done_y, done_z);
            }
            SetLastMessage(en, ru, false);
        }
    }

    {
        std::scoped_lock lock{g_mutex};
        UpdateNeedsTickFlagLocked();
    }

    if (g_want_refresh.exchange(false, std::memory_order_acq_rel) || req_insight.has_value() ||
        req_recover || req_kill_radius > 0.0f || req_warp_bonfire.has_value() ||
        teleport_applied) {
        PublishStatus(base, lp, desired, false);
    }
}

void SetToggles(const ToggleState& desired) {
    if (IsOnlineBlocked()) {
        {
            std::scoped_lock lock{g_mutex};
            g_desired = ToggleState{};
            g_needs_tick.store(true, std::memory_order_release);
        }
        g_want_refresh.store(true, std::memory_order_release);
        SetLastMessage("Cheats are disabled while Online Co-op is active.",
                       "Читы отключены во время сетевого коопа.", true);
        return;
    }
    {
        std::scoped_lock lock{g_mutex};
        g_desired = desired;
        g_needs_tick.store(true, std::memory_order_release);
    }
    const u32 saved_mask = ToggleStateToSavedMask(desired);
    if (BbSettings::Get().saved_cheat_toggles_mask.exchange(
            saved_mask, std::memory_order_relaxed) != saved_mask) {
        BbSettings::Save();
    }
    g_want_refresh.store(true, std::memory_order_release);
}

void DisableAll() {
    {
        std::scoped_lock lock{g_mutex};
        g_desired = ToggleState{};
        g_pending_insight.reset();
        g_pending_full_recover = false;
        g_pending_kill_radius = 0.0f;
        g_pending_warp_bonfire.reset();
        g_pending_teleport.reset();
        g_pending_same_map_pin.reset();
        g_pending_arrival_tp.reset();
        g_needs_tick.store(true, std::memory_order_release);
    }
    if (!IsOnlineBlocked() &&
        BbSettings::Get().saved_cheat_toggles_mask.exchange(0u, std::memory_order_relaxed) != 0u) {
        BbSettings::Save();
    }
    g_want_refresh.store(true, std::memory_order_release);
    SetLastMessage("All cheats disabled and native flags restored.",
                   "Все читы выключены, флаги движка сброшены.", false);
}

u32 ToggleStateToSavedMask(const ToggleState& t) noexcept {
    using namespace BbSettings::CheatToggleBit;
    u32 mask = 0u;
    if (t.god_mode)         mask |= GodMode;
    if (t.no_damage)        mask |= NoDamage;
    if (t.no_hit)           mask |= NoHit;
    if (t.inf_stamina)      mask |= InfStamina;
    if (t.inf_consumables)  mask |= InfConsumables;
    if (t.one_shot_kill)    mask |= OneShotKill;
    if (t.freeze_echoes)    mask |= FreezeEchoes;
    if (t.stealth)          mask |= Stealth;
    if (t.freeze_ai)        mask |= FreezeAi;
    if (t.no_enemy_attack)  mask |= NoEnemyAttack;
    if (t.unlock_all_lamps) mask |= UnlockAllLamps;
    // Intentionally omit `fly` and `no_map_hit` so restarts never spawn mid-air or clipping floors.
    return mask;
}

ToggleState ToggleStateFromSavedMask(u32 mask) noexcept {
    using namespace BbSettings::CheatToggleBit;
    ToggleState t{};
    t.god_mode         = (mask & GodMode) != 0u;
    t.no_damage        = (mask & NoDamage) != 0u;
    t.no_hit           = (mask & NoHit) != 0u;
    t.inf_stamina      = (mask & InfStamina) != 0u;
    t.inf_consumables  = (mask & InfConsumables) != 0u;
    t.one_shot_kill    = (mask & OneShotKill) != 0u;
    t.freeze_echoes    = (mask & FreezeEchoes) != 0u;
    t.stealth          = (mask & Stealth) != 0u;
    t.freeze_ai        = (mask & FreezeAi) != 0u;
    t.no_enemy_attack  = (mask & NoEnemyAttack) != 0u;
    t.unlock_all_lamps = (mask & UnlockAllLamps) != 0u;
    return t;
}

bool QueueSetInsight(s32 target_insight) {
    if (IsOnlineBlocked()) {
        SetLastMessage("Cheats are disabled while Online Co-op is active.",
                       "Читы отключены во время сетевого коопа.", true);
        return false;
    }
    {
        std::scoped_lock lock{g_mutex};
        g_pending_insight = std::clamp(target_insight, 0, 99);
        g_needs_tick.store(true, std::memory_order_release);
    }
    g_want_refresh.store(true, std::memory_order_release);
    return true;
}

bool QueueFullRecover() {
    if (IsOnlineBlocked()) {
        SetLastMessage("Cheats are disabled while Online Co-op is active.",
                       "Читы отключены во время сетевого коопа.", true);
        return false;
    }
    {
        std::scoped_lock lock{g_mutex};
        g_pending_full_recover = true;
        g_needs_tick.store(true, std::memory_order_release);
    }
    g_want_refresh.store(true, std::memory_order_release);
    return true;
}

bool QueueKillNearbyEnemies(float radius_meters) {
    if (IsOnlineBlocked()) {
        SetLastMessage("Cheats are disabled while Online Co-op is active.",
                       "Читы отключены во время сетевого коопа.", true);
        return false;
    }
    {
        std::scoped_lock lock{g_mutex};
        g_pending_kill_radius = std::clamp(radius_meters, 5.0f, 100.0f);
        g_needs_tick.store(true, std::memory_order_release);
    }
    g_want_refresh.store(true, std::memory_order_release);
    return true;
}

bool QueueWarpToLamp(s32 bonfire_id) {
    if (IsOnlineBlocked()) {
        SetLastMessage("Fast Travel is disabled while Online Co-op is active.",
                       "Быстрое перемещение отключено во время сетевого коопа.", true);
        return false;
    }
    if (!IsValidWarpDestinationId(bonfire_id)) {
        return false;
    }
    {
        std::scoped_lock lock{g_mutex};
        g_pending_warp_bonfire = bonfire_id;
        g_pending_teleport.reset();
        g_pending_same_map_pin.reset();
        g_pending_arrival_tp.reset();
        g_needs_tick.store(true, std::memory_order_release);
    }
    g_want_refresh.store(true, std::memory_order_release);
    return true;
}

bool QueueTeleportToPosition(float x, float y, float z, std::uint32_t target_packed_map,
                             std::int32_t preferred_bonfire_id, bool set_camera, float cam_yaw_deg,
                             float cam_pitch_deg, bool set_char_rot, float char_rot_deg) {
    if (IsOnlineBlocked()) {
        SetLastMessage("Coordinate Teleport is disabled while Online Co-op is active.",
                       "Телепорт по координатам отключён во время сетевого коопа.", true);
        return false;
    }
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
        (set_camera && (!std::isfinite(cam_yaw_deg) || !std::isfinite(cam_pitch_deg))) ||
        (set_char_rot && !std::isfinite(char_rot_deg))) {
        SetLastMessage("Invalid teleport coordinates.",
                       "Некорректные координаты телепорта.", true);
        return false;
    }
    {
        std::scoped_lock lock{g_mutex};
        g_pending_teleport = PendingTeleportRequest{
            .x = x,
            .y = y,
            .z = z,
            .target_packed_map = target_packed_map & 0xFFFF0000u,
            .preferred_bonfire_id = preferred_bonfire_id,
            .set_camera = set_camera,
            .cam_yaw_deg = cam_yaw_deg,
            .cam_pitch_deg = cam_pitch_deg,
            .set_char_rot = set_char_rot,
            .char_rot_deg = char_rot_deg,
        };
        g_needs_tick.store(true, std::memory_order_release);
    }
    g_want_refresh.store(true, std::memory_order_release);
    return true;
}

std::uint32_t ParseMapCodeString(const char* text) noexcept {
    if (!text) {
        return 0u;
    }
    for (const char* p = text; *p != '\0'; ++p) {
        if ((*p == 'm' || *p == 'M') &&
            std::isdigit(static_cast<unsigned char>(p[1])) &&
            std::isdigit(static_cast<unsigned char>(p[2])) &&
            p[3] == '_' &&
            std::isdigit(static_cast<unsigned char>(p[4])) &&
            std::isdigit(static_cast<unsigned char>(p[5]))) {
            // Ensure preceding char isn't an ASCII letter (avoid matching words like "room22_00").
            if (p > text && std::isalpha(static_cast<unsigned char>(p[-1]))) {
                continue;
            }
            const u32 area = static_cast<u32>((p[1] - '0') * 10 + (p[2] - '0'));
            const u32 block = static_cast<u32>((p[4] - '0') * 10 + (p[5] - '0'));
            if (area >= 20u && area <= 39u && block <= 9u) {
                return (area << 24) | (block << 16);
            }
        }
    }
    return 0u;
}

bool ParseTeleportInput(const char* text, TeleportTarget& out) noexcept {
    out = TeleportTarget{};
    if (!text || *text == '\0') {
        return false;
    }
    const u32 parsed_map = ParseMapCodeString(text);
    if (parsed_map != 0u) {
        out.packed_map = parsed_map;
        out.has_map = true;
    }

    // Prefer coordinates immediately after "Pos=" / "pos=" (ignores numbers in map/location text).
    const char* scan = text;
    for (const char* p = text; *p != '\0'; ++p) {
        if ((p[0] == 'P' || p[0] == 'p') && (p[1] == 'o' || p[1] == 'O') &&
            (p[2] == 's' || p[2] == 'S') && (p[3] == '=' || p[3] == ':' || p[3] == '(')) {
            scan = p + 3;
            break;
        }
    }
    // If no explicit Pos= prefix was present, skip past the map code token (e.g. "[m22_00] -329.8 ...").
    if (scan == text && parsed_map != 0u) {
        for (const char* p = text; *p != '\0'; ++p) {
            if ((*p == 'm' || *p == 'M') &&
                std::isdigit(static_cast<unsigned char>(p[1])) &&
                std::isdigit(static_cast<unsigned char>(p[2])) &&
                p[3] == '_' &&
                std::isdigit(static_cast<unsigned char>(p[4])) &&
                std::isdigit(static_cast<unsigned char>(p[5]))) {
                scan = p + 6;
                break;
            }
        }
    }

    float vals[3] = {};
    int found = 0;
    const char* p = scan;
    while (*p != '\0' && found < 3) {
        // Stop before "Cam=" so malformed 2-value strings don't swallow camera yaw.
        if ((p[0] == 'C' || p[0] == 'c') && (p[1] == 'a' || p[1] == 'A') &&
            (p[2] == 'm' || p[2] == 'M') && (p[3] == '=' || p[3] == ':')) {
            break;
        }
        const unsigned char c = static_cast<unsigned char>(*p);
        const bool is_num_start =
            std::isdigit(c) ||
            ((*p == '-' || *p == '+' || *p == '.') &&
             (std::isdigit(static_cast<unsigned char>(p[1])) ||
              (p[1] == '.' && std::isdigit(static_cast<unsigned char>(p[2])))));
        if (is_num_start) {
            char* endp = nullptr;
            const float v = std::strtof(p, &endp);
            if (endp != p && std::isfinite(v)) {
                vals[found++] = v;
                p = endp;
                continue;
            }
        }
        ++p;
    }
    if (found != 3) {
        return false;
    }
    out.x = vals[0];
    out.y = vals[1];
    out.z = vals[2];

    // Optional camera angle parsing: `Cam=(yaw=65.8, pitch=+24.9)` or standalone `yaw=... pitch=...`
    auto parse_named_angle = [&](const char* key, std::size_t key_len, float& out_val) -> bool {
        for (const char* q = text; *q != '\0'; ++q) {
            if (q > text && std::isalpha(static_cast<unsigned char>(q[-1]))) {
                continue;
            }
            bool match = true;
            for (std::size_t i = 0; i < key_len; ++i) {
                if (std::tolower(static_cast<unsigned char>(q[i])) != key[i]) {
                    match = false;
                    break;
                }
            }
            if (!match) {
                continue;
            }
            const char* r = q + key_len;
            while (*r == ' ' || *r == '\t') {
                ++r;
            }
            if (*r != '=' && *r != ':') {
                continue;
            }
            ++r;
            while (*r == ' ' || *r == '\t') {
                ++r;
            }
            char* endp = nullptr;
            const float v = std::strtof(r, &endp);
            if (endp != r && std::isfinite(v)) {
                out_val = v;
                return true;
            }
        }
        return false;
    };
    float parsed_yaw = 0.0f;
    float parsed_pitch = 0.0f;
    if (parse_named_angle("yaw", 3, parsed_yaw) && parse_named_angle("pitch", 5, parsed_pitch)) {
        out.cam_yaw_deg = parsed_yaw;
        out.cam_pitch_deg = parsed_pitch;
        out.has_cam = true;
    }
    float parsed_rot = 0.0f;
    if (parse_named_angle("rot", 3, parsed_rot)) {
        out.char_rot_deg = parsed_rot;
        out.has_char_rot = true;
    }
    return true;
}

std::int32_t FindDefaultBonfireForPackedMap(std::uint32_t packed_map, float x, float y,
                                            float z) noexcept {
    const u32 key = packed_map & 0xFFFF0000u;
    if (key == Vma::HuntersDreamPackedMap) {
        return BbLampBonfire::kDreamDefaultBonfireId;
    }
    const u32 area = (key >> 24) & 0xFFu;
    const u32 block = (key >> 16) & 0xFFu;
    if (area < 21u || area > 39u || block > 9u) {
        return 0;
    }
    // Special sub-area selection for m32_00 (Byrgenwerth / Lecture Building / Moonside Lake)
    // so the right map drawgroup loads when teleporting to Lecture Building or Moonside Lake.
    if (key == 0x20000000u) {
        if (y < -230.0f) {
            return 3202952; // Moonside Lake
        }
        if (z > 480.0f) {
            return (y > -181.0f) ? 3202953 : 3202951; // Lecture Building 2F / 1F
        }
        return 3202950; // Byrgenwerth
    }
    // Special sub-area selection for m22_00 (Hemwick vs Witch's Abode)
    if (key == 0x16000000u && z > 610.0f) {
        return 2202951; // Witch's Abode
    }
    const u32 target_map_id = area * 10u + block;
    (void)x;
    for (const auto& l : BbLampBonfire::kLamps) {
        if (static_cast<u32>(l.map_id) == target_map_id) {
            return l.bonfire_id;
        }
    }
    return 0;
}

Status GetStatus() {
    std::scoped_lock lock{g_status_mutex};
    Status s = g_status;
    s.hooks_ready = g_hooks_ready.load(std::memory_order_acquire);
    s.online_blocked = IsOnlineBlocked();
    {
        std::scoped_lock tlock{g_mutex};
        s.toggles = s.online_blocked ? ToggleState{} : g_desired;
    }
    return s;
}

} // namespace BbCheats

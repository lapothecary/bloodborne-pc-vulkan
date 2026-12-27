// SPDX-License-Identifier: GPL-2.0-or-later
// Built-in optional "Rest at Lamps (Bonfire Mode)" runtime for Bloodborne 1.09 (CUSA03173).
// OFF by default (lamp_bonfire_mode=0). Zero modifications to dvdroot_ps4 game files.
//
// Phase 2 (Seamless Rest + In-Place Area Reset + Travel):
//  - Intercepts SetEventFlag (0x013CFCC0) strictly on already-lit lamp trigger flags
//    (70000100 + map_id*10000 + idx, including Chalice 72900100..72900109), leaving
//    unlit first-light flags (70000200 + ...) 100% untouched.
//  - Auto-confirms the redundant lit-lamp YES/NO dialog (OpenGenericDialog 0x016BEBF0,
//    text_id 10010713) so resting at an already-lit lamp takes a single button press.
//  - Seamless Rest (zero loading screen, zero static teleport, zero zone banner,
//    uninterrupted ambient audio): simultaneous rest anim (101270) + smooth 0.8s black
//    fade out -> live PlayerIns::FullRecover (0x018FD460) + ClearBloodBullets +
//    StorageAutoRefill + automatic in-place destructibles (WorldObjMan) & regular
//    enemies (WorldChrMan) reset -> smooth fade in -> native Scaleform lamp menu
//    (Travel across 5 Headstones, 1-click Return to Hunter's Dream, Leave with smooth
//    stand-up 101272 via ForcePlayAnimLoop 0x013CBFD0 + Idle_wild safety unlock).
#include "bbport_lamp_bonfire.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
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

#include "../bbcoop_api.h"
#include "bbport_cheats.h"
#include "bbport_game_menu.h"
#include "bbport_guest_code_hooks.h"
#include "bbport_settings.h"

extern "C" {
int runtime_memory_is_mapped(std::uintptr_t address, std::uint64_t size);
}

#define BB_GAME_ABI __attribute__((sysv_abi))

namespace BbLampBonfire {
namespace {

using u8  = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;
using Clock = std::chrono::steady_clock;

// Exact first 8 bytes of EventFlagMan::SetEventFlag (0x013CFCC0):
//   41 89 d0    mov r8d, edx
//   8b 4f 1c    mov ecx, dword ptr [rdi+0x1c]
//   31 d2       xor edx, edx
constexpr std::array<u8, 8> kPrologueSetEventFlag = {
    0x41, 0x89, 0xD0, 0x8B, 0x4F, 0x1C, 0x31, 0xD2};

// Exact first 8 bytes of GenericDialog::Open (0x016BEBF0):
//   55          push rbp
//   48 89 e5    mov rbp, rsp
//   41 57       push r15
//   41 56       push r14
constexpr std::array<u8, 8> kPrologueOpenGenericDialog = {
    0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56};

// Exact first 8 bytes of EventMan::PushSpEffectAttackHit (0x013D5310):
//   55          push rbp
//   48 89 e5    mov rbp, rsp
//   41 57       push r15
//   41 56       push r14
constexpr std::array<u8, 8> kProloguePushSpEffectAttackHit = {
    0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x56};

// Main menu TalkList slot IDs.
namespace MainSlot {
constexpr s32 Travel         = 1;
constexpr s32 LevelUp        = 2;
constexpr s32 Workshop       = 3;
constexpr s32 MemoryAltar    = 4;
constexpr s32 Storage        = 5;
constexpr s32 ReturnToDream  = 6;
constexpr s32 Leave          = 99;
} // namespace MainSlot

// Workshop submenu TalkList slot IDs (Fortify, Repair, Blood Gems, Arcane Haze; max 5 rows w/ Back).
namespace WorkshopSlot {
constexpr s32 Fortify        = 20;
constexpr s32 Repair         = 21;
constexpr s32 BloodGem       = 22;
constexpr s32 ArcaneHaze     = 24;
constexpr s32 Back           = 99;
} // namespace WorkshopSlot

// Headstone picker TalkList slot IDs (10..14 -> headstone 0..4).
namespace HeadstoneSlot {
constexpr s32 Base = 10;
constexpr s32 Back = 99;
} // namespace HeadstoneSlot

enum class ModalMenuKind : u8 {
    None = 0,
    LevelUp,
    FortifyWeapon,
    RepairWeapons,
    BloodGemEquip,
    MemoryAltar,
    ArcaneHaze,
    Storage,
};

// Smooth Lies-of-P-style seamless rest timings (milliseconds, FPS-independent).
// Rest animation (101270) starts at t=0 simultaneously with the 1.1s smooth fade-out;
// at peak black we reset the area & snap to the settled 101271 loop, then open the
// native commandlist.gfx Main Lamp Menu (with Bloodborne's own backdrop dim behind
// Scaleform) immediately as the 0.75s fade-in begins.
constexpr double kFadeOutMs       = 1100.0;
constexpr double kHoldBlackSnapMs = 60.0;  // Wait ~3 fully-black presented frames before moving Hunter
constexpr double kHoldBlackMs     = 520.0; // Allow follow-camera spring to finish settling behind full black
constexpr double kFadeInMs        = 750.0;
constexpr double kStandUpUnlockMs = 620.0; // Matches m21 EV 12100112 (19 frames @ 30fps)
constexpr double kWarpSfxDelayMs  = 1000.0; // Exact common EV 7200 / m29 EV 12907020 line [04] (1.0s before SFX 100320)
constexpr double kWarpDepartureMs = 4000.0; // Exact vanilla EV 7200 (1.0s + 3.0s) & m21 EV 12107000 (4.0s) parity

// Smooth turn toward lamp during fade-out (ms) and fixed horizontal stand-off distance (meters)
// applied behind the black screen before fade-in so the Hunter always faces the lamp squarely
// at a consistent distance regardless of approach angle or distance.
constexpr double kLampAlignMs            = 850.0;
constexpr float  kLampRestDistanceMeters = 1.05f;

// ChrDataModule (+0x200 u16) flags held from t=0 throughout an active lamp rest session:
//   0x0001 = NoDead, 0x0008 = NoDamage, 0x0010 = NoHit (instant full invulnerability & zero stagger),
//   0x0020 = NoAttack, 0x0040 = NoMove (prevents WASD/stick walking or swinging while menu open).
constexpr std::uint16_t kLampPlayerLockMask = 0x0079u;

enum class Phase : u8 {
    Idle = 0,
    SeamlessFadeOut,
    SeamlessHoldBlack,
    OpenMainMenu,
    WaitMainMenu,
    OpenWorkshopMenu,
    WaitWorkshopMenu,
    OpenModalMenu,
    WaitModalMenu,
    OpenHeadstoneMenu,
    WaitHeadstoneMenu,
    OpenWarpMenu,
    WaitWarpMenu,
    WarpDeparture,
    StandUpUnlock,
};

// Exact 48-byte (0x30) PS4 std::function layout passed to OpenModalMenuCommon (0x01C4A520).
struct alignas(16) GuestStdFunction {
    u64   vtable     = 0;
    u64   payload    = 0;
    u64   pad10      = 0;
    u64   pad18      = 0;
    void* active_ptr = nullptr;
    u64   pad28      = 0;
};
static_assert(sizeof(GuestStdFunction) == 0x30);

// Guest function signatures (strict PS4 SysV ABI).
using IsEventFlagFn          = u8 (BB_GAME_ABI*)(void*, s32);
using GetEventFlagRangeFn    = u32 (BB_GAME_ABI*)(void*, s32, s32);
using EquipInvGetItemCountFn = s32 (BB_GAME_ABI*)(void*, u32, s32);
using FindObjByEntityIdFn    = void* (BB_GAME_ABI*)(s32);
using CreateOneShotSfxFn     = void (BB_GAME_ABI*)(void*, s32, s32, s32);
using SetObjectEnableFn      = u8 (BB_GAME_ABI*)(s32, s32);
using WarpByReturnPointFn    = void (BB_GAME_ABI*)(s32);
using VoidGuestFn            = void (BB_GAME_ABI*)();
using PlayerRecoverFn        = void (BB_GAME_ABI*)(void*);
using ForcePlayAnimFn        = void (BB_GAME_ABI*)(s32, s32, s32, s32);
using ChrResetAnimFn         = void (BB_GAME_ABI*)(void*, s32);
using ObjRestoreFn           = void (BB_GAME_ABI*)(void*);
using ChrSetDisableFn        = void (BB_GAME_ABI*)(void*, u8);
using EnemyRespawnFn         = u8 (BB_GAME_ABI*)(void*, const float*, const float*, u8);
using RequestBonfireResetFn  = void (BB_GAME_ABI*)(void*);
using ChrWetClearBloodFn     = void (BB_GAME_ABI*)(void*);
using PaintTargetClearFn     = void (BB_GAME_ABI*)(void*, u32);
using WorldDecalBlockClearFn = void (BB_GAME_ABI*)(void*);
using PtrFromPtrGuestFn      = u64 (BB_GAME_ABI*)(void*);
using GetActiveMenuMaskFn    = u32 (BB_GAME_ABI*)();
using IsMenuSystemReadyFn    = u8 (BB_GAME_ABI*)();
using TalkListPushEntryFn    = u8 (BB_GAME_ABI*)(void*, const TalkListEntry*);
using LoadLocalizedStringFn  = void (BB_GAME_ABI*)(DlBasicString*, s32, s32);
using OpenModalMenuCommonFn  = MenuHandle* (BB_GAME_ABI*)(MenuHandle*, const GuestStdFunction*, const GuestStdFunction*);
using OpenTalkListMenuFn     = MenuHandle* (BB_GAME_ABI*)(MenuHandle*);
using OpenWarpMenuInternalFn = MenuHandle* (BB_GAME_ABI*)(MenuHandle*, void*, const DlBasicString*, const void*);
using AllocatorFreeFn        = void (BB_GAME_ABI*)(void*, void*);

struct DisabledEnemySlot {
    s32 block_idx = -1;
    s32 slot_idx  = -1;
};

struct SeamlessResetReport {
    int  destructibles     = 0;
    int  traps             = 0;
    int  decal_blocks      = 0;
    bool hunter_blood      = false;
    int  paint_targets     = 0;
    int  emevd_boss_eids   = 0;
    int  boss_protected    = 0;
    int  chalice_unskipped = 0;
    bool native_pending    = false;
    bool native_done       = false;
    Clock::time_point started{};
};

std::atomic<u64>  g_image_base{0};
std::atomic<u64>  g_image_size{0};
std::atomic<bool> g_hook_ready{false};
std::atomic<bool>  g_needs_tick{false};
std::atomic<bool>  g_session_active{false};
std::atomic<float> g_fade_alpha{0.0f};

// Skip flags consumed by Core::InstallGuestCodeHook on main-thread calls.
u8 g_skip_set_event_flag = 0;
u8 g_skip_open_generic_dialog = 0;

// Game-thread state machine (accessed exclusively on Bloodborne's main simulation thread).
Phase            g_phase = Phase::Idle;
const LampEntry* g_active_lamp = nullptr;
s32              g_active_lamp_obj_eid = -1;
s32              g_active_return_point_id = -1;
s32              g_active_dream_dest = kDreamDefaultBonfireId;
s32              g_pending_warp_dest = -1;
bool             g_warp_anim_started = false;
bool             g_warp_sfx_fired = false;
s32              g_selected_headstone = 0;
ModalMenuKind    g_pending_modal_kind = ModalMenuKind::None;
Phase            g_modal_return_phase = Phase::OpenMainMenu;
bool             g_kneeling_started = false;
bool             g_hold_actions_done = false;
bool             g_pending_fade_in = false;
bool             g_fade_in_active = false;
Clock::time_point g_fade_in_start{};
bool             g_player_locked = false;
std::uint16_t    g_lamp_owned_chr_flags = 0u;
bool             g_saved_pose_valid = false;
alignas(16) float g_start_pos[4]{};
alignas(16) float g_start_rot[4]{};
alignas(16) float g_saved_pos[4]{};
alignas(16) float g_saved_rot[4]{};
float            g_align_delta_yaw = 0.0f;
bool             g_align_has_lamp_target = false;
bool             g_pose_snapped_to_target = false;
MenuHandle       g_menu_handle{};
bool             g_menu_seen_open = false;
Clock::time_point g_phase_start{};
SeamlessResetReport g_reset_report{};
bool             g_paint_rate_boosted = false;
s32              g_saved_paint_rate = 1;
std::array<DisabledEnemySlot, 512> g_disabled_enemy_slots{};
std::size_t      g_disabled_enemy_count = 0;
std::array<PerInstanceNpcParamOverride, 256> g_boss_param_overrides{};
std::size_t      g_boss_param_override_count = 0;

// ---- Safe guest memory helpers ----

bool IsOnlineBlocked() noexcept {
    return bbcoop_active() != 0 && !BbGameMenu::IsOfflineMode();
}

template <typename T>
bool SafeRead(u64 addr, T& out) noexcept {
    if (addr < 0x10000ull || (addr >> 48) != 0ull) {
        return false;
    }
    const u64 base = g_image_base.load(std::memory_order_acquire);
    const u64 size = g_image_size.load(std::memory_order_acquire);
    const bool in_image =
        (base != 0 && size != 0 && addr >= base && (addr - base) + sizeof(T) <= size);
    if (in_image || runtime_memory_is_mapped(static_cast<std::uintptr_t>(addr), sizeof(T)) != 0) {
        std::memcpy(&out, reinterpret_cast<const void*>(addr), sizeof(T));
        return true;
    }
#ifdef _WIN32
    SIZE_T done = 0;
    return ::ReadProcessMemory(::GetCurrentProcess(), reinterpret_cast<LPCVOID>(addr), &out,
                               sizeof(T), &done) &&
           done == sizeof(T);
#else
    struct iovec local_iov{&out, sizeof(T)};
    struct iovec remote_iov{reinterpret_cast<void*>(addr), sizeof(T)};
    return ::process_vm_readv(::getpid(), &local_iov, 1, &remote_iov, 1, 0) ==
           static_cast<ssize_t>(sizeof(T));
#endif
}

template <typename T>
bool SafeReadAt(u64 base, u64 offset, T& out) noexcept {
    return base >= 0x10000ull && SafeRead(base + offset, out);
}

template <typename T>
bool SafeWrite(u64 addr, const T& val) noexcept {
    T probe{};
    if (!SafeRead(addr, probe)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(addr), &val, sizeof(T));
    return true;
}

template <typename T>
bool SafeWriteAt(u64 base, u64 offset, const T& val) noexcept {
    return base >= 0x10000ull && SafeWrite(base + offset, val);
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

bool IsNowLoadingActive(u64 base) noexcept {
    // Matches bbport_fast_load.cpp exactly: MenuMan +0x804 transitions 1 (open) -> 2 (shown) ->
    // 3 (exited/closed) and stays at 3 until the next loading screen.
    u8 open_flag = 0;
    const bool have_flag = SafeRead(base + Vma::NowLoadingOpenFlag, open_flag);
    u64 menu_man = 0;
    u32 load_state = 0;
    if (SafeRead(base + Vma::MenuManPtr, menu_man) && menu_man >= 0x10000ull &&
        SafeReadAt(menu_man, Vma::MenuManLoadingStateOff, load_state)) {
        return load_state == 1u || load_state == 2u ||
               (have_flag && open_flag != 0u && load_state != 3u);
    }
    return have_flag && open_flag != 0u;
}

void RequestRecoverAndRefill(u64 base) noexcept {
    // 1. Set GameDataMan +0x70 = 1 so OnStageLoadComplete (0x19395cf) runs PlayerIns::FullRecover
    //    (full HP, Stamina, Regain, status buildup reset, and debuff cure).
    auto req_recover = reinterpret_cast<VoidGuestFn>(base + Vma::RequestFullRecover);
    req_recover();
    // 2. Run Bloodborne's exact storage auto-refill sequence (0x19398d9 / 0x19398de):
    //    clear temporary +5 Blood Bullets, then transfer Blood Vials & Quicksilver Bullets
    //    from Storage Box (+0x5B0) into active inventory up to carry cap.
    auto clear_blood_bullets = reinterpret_cast<VoidGuestFn>(base + Vma::ClearBloodBullets);
    clear_blood_bullets();
    auto refill_storage = reinterpret_cast<VoidGuestFn>(base + Vma::StorageAutoRefill);
    refill_storage();
}

bool ExecuteImmediateRecoverAndCure(u64 base, s32* out_hp_before = nullptr,
                                    s32* out_hp_after = nullptr) noexcept {
    u64 world_chr_man = 0;
    u64 local_player = 0;
    s32 hp_before = -1;
    s32 hp_after = -1;
    if (!SafeRead(base + Vma::WorldChrManPtr, world_chr_man) || world_chr_man < 0x10000ull ||
        !SafeReadAt(world_chr_man, 0x60u, local_player) || local_player < 0x10000ull) {
        return false;
    }
    u64 modules = 0;
    u64 chr_data = 0;
    if (SafeReadAt(local_player, 0x3B0u, modules) && modules >= 0x10000ull &&
        SafeReadAt(modules, 0x20u, chr_data) && chr_data >= 0x10000ull) {
        SafeReadAt(chr_data, 0xF8u, hp_before);
    }
    // Live in-place PlayerIns::FullRecover (0x018FD460): restores full HP/Stamina, resets
    // Regain & all 5 resistance gauges, and zeroes every active status-ailment SpEffect
    // (Slow Poison stateInfo=2, Rapid Poison=6, Frenzy=0x88, Beasthood=0x75, etc.).
    auto full_recover = reinterpret_cast<PlayerRecoverFn>(base + Vma::PlayerFullRecover);
    full_recover(reinterpret_cast<void*>(local_player));
    if (chr_data >= 0x10000ull) {
        SafeReadAt(chr_data, 0xF8u, hp_after);
    }
    if (out_hp_before) *out_hp_before = hp_before;
    if (out_hp_after) *out_hp_after = hp_after;
    return true;
}

void ExecuteLiveRecoverAndRefill(u64 base) noexcept {
    s32 hp_before = -1;
    s32 hp_after = -1;
    ExecuteImmediateRecoverAndCure(base, &hp_before, &hp_after);
    auto clear_blood_bullets = reinterpret_cast<VoidGuestFn>(base + Vma::ClearBloodBullets);
    clear_blood_bullets();
    auto refill_storage = reinterpret_cast<VoidGuestFn>(base + Vma::StorageAutoRefill);
    refill_storage();
    std::fprintf(stderr, "[bb-lamp] Seamless live recover & storage refill done (HP %d -> %d)\n",
                 hp_before, hp_after);
}

int ResetBrokenDestructiblesInPlace(u64 base) noexcept {
    u64 world_obj_man = 0;
    if (!SafeRead(base + Vma::WorldObjManPtr, world_obj_man) || world_obj_man < 0x10000ull) {
        return 0;
    }
    s32 block_count = 0;
    u64 blocks = 0;
    if (!SafeReadAt(world_obj_man, 0x20u, block_count) || block_count <= 0 || block_count > 256 ||
        !SafeReadAt(world_obj_man, 0x28u, blocks) || blocks < 0x10000ull) {
        return 0;
    }
    auto restore_fn = reinterpret_cast<ObjRestoreFn>(base + Vma::ObjRestoreObject);
    int reconstructed = 0;
    for (s32 b = 0; b < block_count; ++b) {
        const u64 block = blocks + static_cast<u64>(b) * 0x1F8u;
        s32 obj_count = 0;
        u64 objs = 0;
        if (!SafeReadAt(block, 0xC8u, obj_count) || obj_count <= 0 || obj_count > 65536 ||
            !SafeReadAt(block, 0xD0u, objs) || objs < 0x10000ull) {
            continue;
        }
        // Build fast lookup of EMEVD-scripted object indices in this block (block +0xF0/+0xF8,
        // verified from FindObjByEntityId 0x013C99E0) so one-time story/shortcut breakables
        // (e.g. Upper Cathedral Ward window, Vicar chandelier) are NEVER restored.
        s32 eid_count = 0;
        u64 eid_table = 0;
        std::array<u32, 512> scripted_indices{};
        std::size_t scripted_len = 0;
        if (SafeReadAt(block, 0xF0u, eid_count) && eid_count > 0 && eid_count <= 4096 &&
            SafeReadAt(block, 0xF8u, eid_table) && eid_table >= 0x10000ull) {
            for (s32 e = 0; e < eid_count && scripted_len < scripted_indices.size(); ++e) {
                s32 handle = -1;
                if (SafeRead(eid_table + static_cast<u64>(e) * 8u + 4u, handle) && handle >= 0) {
                    const u32 idx = static_cast<u32>(handle) & 0xFFFFFu;
                    if (idx < static_cast<u32>(obj_count)) {
                        scripted_indices[scripted_len++] = idx;
                    }
                }
            }
        }
        for (s32 i = 0; i < obj_count; ++i) {
            const u64 obj = objs + static_cast<u64>(i) * 0x2E0u;
            // Strictly restore loaded destructibles whose ObjectParam::hp (+0x00) > 0, active
            // model/Havok (+0x270) is live, and current ObjIns::hp (+0x1FA) < max_hp.
            // Indestructible props (doors, gates, levers, lamps) have ObjectParam::hp <= 0.
            u64 obj_param = 0;
            std::int16_t max_hp = 0;
            std::int16_t cur_hp = 0;
            u64 obj_entry = 0;
            u64 obj_model = 0;
            if (!SafeReadAt(obj, 0x38u, obj_param) || obj_param < 0x10000ull ||
                !SafeRead(obj_param, max_hp) || max_hp <= 0 ||
                !SafeReadAt(obj, 0x1FAu, cur_hp) || cur_hp >= max_hp ||
                !SafeReadAt(obj, 0x270u, obj_model) || obj_model < 0x10000ull ||
                !SafeReadAt(obj, 0x10u, obj_entry) || obj_entry < 0x10000ull) {
                continue;
            }
            const u32 ui = static_cast<u32>(i);
            bool is_scripted = false;
            for (std::size_t k = 0; k < scripted_len; ++k) {
                if (scripted_indices[k] == ui) {
                    is_scripted = true;
                    break;
                }
            }
            if (is_scripted) {
                continue;
            }
            u64 msb_part = 0;
            if (SafeReadAt(obj, 0x28u, msb_part) && msb_part != 0) {
                u64 map_blk = 0;
                u64 blk_hdr = 0;
                if (!SafeReadAt(obj, 0x20u, map_blk) || map_blk < 0x10000ull ||
                    !SafeReadAt(map_blk, 0x88u, blk_hdr) || blk_hdr < 0x10000ull) {
                    continue;
                }
            }
            restore_fn(reinterpret_cast<void*>(obj));
            ++reconstructed;
        }
    }
    return reconstructed;
}

void ResetEnemyAiThink(u64 chr) noexcept {
    // Exact mirror of ResetThink (0x01318870) operating directly on an EnemyIns*.
    // Verified via EnemyIns::vtable[+0x160] (0x018E8D90): EnemyIns AiIns* lives at +0x3B8.
    u64 ai = 0;
    if (SafeReadAt(chr, 0x3B8u, ai) && ai >= 0x10000ull) {
        u64 ai_sub = 0;
        if (SafeReadAt(ai, 0xB0u, ai_sub) && ai_sub >= 0x10000ull) {
            const u8 one = 1u;
            SafeWriteAt(ai_sub, 0x208u, one);
            u64 owner = 0;
            u64 owner_vtbl = 0;
            u64 get_inner_addr = 0;
            if (SafeRead(ai_sub, owner) && owner >= 0x10000ull &&
                SafeRead(owner, owner_vtbl) && owner_vtbl >= 0x10000ull &&
                SafeReadAt(owner_vtbl, 0x30u, get_inner_addr) && get_inner_addr >= 0x10000ull) {
                auto get_inner = reinterpret_cast<PtrFromPtrGuestFn>(get_inner_addr);
                const u64 inner = get_inner(reinterpret_cast<void*>(owner));
                u64 inner_data = 0;
                if (inner >= 0x10000ull && SafeReadAt(inner, 0x20u, inner_data) &&
                    inner_data >= 0x10000ull) {
                    SafeWriteAt(inner_data, 0x3Au, one);
                }
            }
        }
    }
}

struct EnemyResetStats {
    int alive = 0;
    int revived = 0;
    int skip_vtbl = 0;
    int skip_disabled = 0;
    int skip_boss = 0;
    int skip_param = 0;
    int skip_chain = 0;
};

void CollectLoadedEmevdBossEntityIds(u64 base, std::array<s32, 256>& out_ids,
                                     std::size_t& out_count) noexcept;
s32 ReadWorldChrSlotEntityId(u64 block, s32 slot_idx) noexcept;

void ResetRegularEnemiesInPlace(u64 base, EnemyResetStats& st) noexcept {
    st = {};

    u64 world_chr_man = 0;
    if (!SafeRead(base + Vma::WorldChrManPtr, world_chr_man) || world_chr_man < 0x10000ull) {
        return;
    }
    u64 local_player = 0;
    SafeReadAt(world_chr_man, 0x60u, local_player);

    // Collect active Boss Gauge ChrIns handles (MenuMan + 0x165C + slot*0x14, 3 slots).
    std::array<s32, 3> boss_handles = {-1, -1, -1};
    u64 menu_man = 0;
    if (SafeRead(base + Vma::MenuManPtr, menu_man) && menu_man >= 0x10000ull) {
        for (std::size_t s = 0; s < boss_handles.size(); ++s) {
            SafeReadAt(menu_man, Vma::MenuManBossGaugeOff + s * 0x14u, boss_handles[s]);
        }
    }

    std::array<s32, 256> emevd_boss_ids{};
    std::size_t emevd_boss_count = 0;
    CollectLoadedEmevdBossEntityIds(base, emevd_boss_ids, emevd_boss_count);

    s32 block_count = 0;
    u64 blocks = 0;
    if (!SafeReadAt(world_chr_man, 0x20u, block_count) || block_count <= 0 || block_count > 256 ||
        !SafeReadAt(world_chr_man, 0x28u, blocks) || blocks < 0x10000ull) {
        return;
    }

    u64 drop_mgr = 0;
    if (!SafeRead(base + Vma::WorldDropManPtr, drop_mgr) || drop_mgr < 0x10000ull) {
        return;
    }

    const u64 enemy_vtbl = base + Vma::EnemyInsVtable;
    auto respawn_fn      = reinterpret_cast<EnemyRespawnFn>(base + Vma::EnemyInsRespawn);
    const bool is_chalice = (ReadCurrentPackedMap(base) & 0xFF000000u) == Vma::PackedMapChaliceArea;

    for (s32 b = 0; b < block_count; ++b) {
        const u64 block = blocks + static_cast<u64>(b) * 0x160u;
        s32 chr_count = 0;
        u64 entries = 0;
        if (!SafeReadAt(block, 0xB8u, chr_count) || chr_count <= 0 || chr_count > 16384 ||
            !SafeReadAt(block, 0xC0u, entries) || entries < 0x10000ull) {
            continue;
        }
        for (s32 i = 0; i < chr_count; ++i) {
            u64 chr = 0;
            if (!SafeRead(entries + static_cast<u64>(i) * 0x38u, chr) || chr < 0x10000ull ||
                chr == local_player) {
                continue;
            }
            // 1. Strictly EnemyIns instances (vtable 0x0538EBC0; excludes PlayerIns 0x0538F310/0x0538FA80).
            u64 vtbl = 0;
            if (!SafeRead(chr, vtbl) || vtbl != enemy_vtbl) {
                ++st.skip_vtbl;
                continue;
            }
            // 2. Skip EMEVD-disabled characters (defeated event bosses/enemies, unspawned triggers).
            u64 entry_ptr = 0;
            u8 entry_flags = 0;
            if (!SafeReadAt(chr, 0x18u, entry_ptr) || entry_ptr < 0x10000ull ||
                !SafeReadAt(entry_ptr, 0x20u, entry_flags) || (entry_flags & 0x01u) != 0u) {
                ++st.skip_disabled;
                continue;
            }
            // 3. Skip active boss gauge handles.
            s32 handle = -1;
            if (SafeReadAt(chr, 0x08u, handle) && handle != -1) {
                if (handle == boss_handles[0] || handle == boss_handles[1] ||
                    handle == boss_handles[2]) {
                    ++st.skip_boss;
                    continue;
                }
            }
            // 4. Inspect EnemyIns NpcParamHolder (+0x3C8, verified via vtable[+0x168] 0x018E8DA0)
            //    -> npc_param_id (+0x00) & NpcParam* (+0x08).
            u64 npc_holder = 0;
            s32 npc_param_id = -1;
            u64 npc_param = 0;
            u8 npc_type = 0xFFu;
            u8 npc_team = 0u;
            s32 chr_team = -1;
            if (!SafeReadAt(chr, 0x3C8u, npc_holder) || npc_holder < 0x10000ull ||
                !SafeReadAt(npc_holder, 0x00u, npc_param_id) ||
                !SafeReadAt(npc_holder, 0x08u, npc_param) || npc_param < 0x10000ull ||
                !SafeReadAt(npc_param, 0x12Eu, npc_type) ||
                !SafeReadAt(npc_param, 0x12Fu, npc_team) ||
                !SafeReadAt(chr, 0x88u, chr_team)) {
                ++st.skip_param;
                continue;
            }
            const s32 entity_id = ReadWorldChrSlotEntityId(block, i);
            bool is_emevd_boss = false;
            if (entity_id > 0) {
                for (std::size_t k = 0; k < emevd_boss_count; ++k) {
                    if (emevd_boss_ids[k] == entity_id) {
                        is_emevd_boss = true;
                        break;
                    }
                }
            }
            if (ShouldProtectEnemyFromBonfireReset(npc_param_id, npc_type, npc_team, chr_team,
                                                   false, is_emevd_boss, is_chalice)) {
                ++st.skip_param;
                continue;
            }

            // 5. Validate every internal pointer dereferenced by EnemyIns::Respawn (0x018E7900)
            //    and ChrIns::Respawn (0x018CC080).
            u64 modules = 0;
            u64 chr_data = 0;
            u64 beh_mod = 0;
            s32 cur_hp = 0;
            s32 max_hp = 0;
            u64 chr_sub20 = 0;
            u64 chr_ctrl = 0;
            u64 ctrl_owner = 0;
            u64 ctrl_sub = 0;
            u64 owner_mods = 0;
            u64 owner_phys = 0;
            u64 sp_fx = 0;
            if (!SafeReadAt(chr, 0x3B0u, modules) || modules < 0x10000ull ||
                !SafeReadAt(modules, 0x20u, chr_data) || chr_data < 0x10000ull ||
                !SafeReadAt(modules, 0x30u, beh_mod) || beh_mod < 0x10000ull ||
                !SafeReadAt(chr_data, 0xF8u, cur_hp) || !SafeReadAt(chr_data, 0xFCu, max_hp) ||
                max_hp <= 0 ||
                !SafeReadAt(chr, 0x20u, chr_sub20) || chr_sub20 < 0x10000ull ||
                !SafeReadAt(chr, 0x1C8u, sp_fx) || sp_fx < 0x10000ull ||
                !SafeReadAt(chr, 0x58u, chr_ctrl) || chr_ctrl < 0x10000ull ||
                !SafeReadAt(chr_ctrl, 0x08u, ctrl_owner) || ctrl_owner < 0x10000ull ||
                !SafeReadAt(chr_ctrl, 0x38u, ctrl_sub) || ctrl_sub < 0x10000ull ||
                !SafeReadAt(ctrl_owner, 0x3B0u, owner_mods) || owner_mods < 0x10000ull ||
                !SafeReadAt(owner_mods, 0x68u, owner_phys) || owner_phys < 0x10000ull) {
                ++st.skip_chain;
                continue;
            }
            u64 model_wrap = 0;
            if (SafeReadAt(chr, 0x48u, model_wrap) && model_wrap != 0) {
                u64 model_inner = 0;
                if (model_wrap < 0x10000ull ||
                    !SafeReadAt(model_wrap, 0x10u, model_inner) || model_inner < 0x10000ull) {
                    ++st.skip_chain;
                    continue;
                }
            }

            u64 beh_10 = 0;
            if (SafeReadAt(beh_mod, 0x10u, beh_10) && beh_10 != 0) {
                u64 b18 = 0, b80 = 0, bc0 = 0;
                if (beh_10 < 0x10000ull ||
                    !SafeReadAt(beh_10, 0x18u, b18) || b18 < 0x10000ull ||
                    !SafeReadAt(b18, 0x80u, b80) || b80 < 0x10000ull ||
                    !SafeReadAt(b80, 0xC0u, bc0) || bc0 < 0x10000ull) {
                    ++st.skip_chain;
                    continue;
                }
            }

            // Read MSB initial spawn pose (ChrIns +0xB0 pos, +0xD0 rot — written once at spawn).
            alignas(16) float init_pos[4]{};
            alignas(16) float init_rot[4]{};
            if (!SafeReadAt(chr, 0xB0u, init_pos) || !SafeReadAt(chr, 0xD0u, init_rot) ||
                !std::isfinite(init_pos[0]) || !std::isfinite(init_pos[1]) ||
                !std::isfinite(init_pos[2]) || !std::isfinite(init_rot[0]) ||
                !std::isfinite(init_rot[1]) || !std::isfinite(init_rot[2]) ||
                std::fabs(init_pos[0]) > 1e5f || std::fabs(init_pos[1]) > 1e5f ||
                std::fabs(init_pos[2]) > 1e5f) {
                ++st.skip_chain;
                continue;
            }

            std::uint16_t ctrl_flags = 0;
            SafeReadAt(chr_ctrl, 0x114u, ctrl_flags);
            const bool was_dead = (cur_hp <= 0) || ((ctrl_flags & 0x0001u) != 0u);

            // Clear hidden/sleep bits before native respawn so model visibility wakes cleanly.
            u8 flags_1e1 = 0;
            if (SafeReadAt(chr, 0x1E1u, flags_1e1) && (flags_1e1 & 0x40u) != 0u) {
                const u8 visible = static_cast<u8>(flags_1e1 & ~0x40u);
                SafeWriteAt(chr, 0x1E1u, visible);
            }
            u8 flags_1e4 = 0;
            if (SafeReadAt(chr, 0x1E4u, flags_1e4) && (flags_1e4 & 0x02u) != 0u) {
                const u8 awake = static_cast<u8>(flags_1e4 & ~0x02u);
                SafeWriteAt(chr, 0x1E4u, awake);
            }
            const float zero_f = 0.0f;
            SafeWriteAt(chr, 0x210u, zero_f);

            // Invoke Bloodborne's native EnemyIns::Respawn (vtable[+0x4B8] = 0x018E7900):
            // detaches & removes the dead corpse ragdoll (0x009442F0), resets cloth/SpEffects,
            // resets AI (0x012907D0), warps to exact MSB spawn pose, restores full HP/Stamina/
            // opacity, resets ChrBehaviorModule + Idle_wild, re-syncs Havok collision layers
            // (0x01516520), cleans the corpse/drop manager, and re-enables model display.
            respawn_fn(reinterpret_cast<void*>(chr), init_pos, init_rot, 1u);

            // Also pulse ResetThink so non-dead patrolling/aggro enemies drop target cleanly.
            ResetEnemyAiThink(chr);

            if (was_dead) {
                ++st.revived;
            } else {
                ++st.alive;
            }
        }
    }
}

void BoostPaintDecalDrainRate(u64 base) noexcept {
    if (base == 0 || g_paint_rate_boosted) {
        return;
    }
    s32 cur = 0;
    if (SafeRead(base + Vma::PaintDecalPerFramePtr, cur) && cur >= 1 && cur < 16) {
        g_saved_paint_rate = cur;
        const s32 boosted = 16;
        if (SafeWrite(base + Vma::PaintDecalPerFramePtr, boosted)) {
            g_paint_rate_boosted = true;
        }
    }
}

void RestorePaintDecalDrainRate(u64 base) noexcept {
    if (!g_paint_rate_boosted) {
        return;
    }
    if (base != 0) {
        SafeWrite(base + Vma::PaintDecalPerFramePtr, g_saved_paint_rate);
    }
    g_paint_rate_boosted = false;
}

bool ClearLocalPlayerBlood(u64 base, int& out_paint_targets) noexcept {
    out_paint_targets = 0;
    u64 world_chr_man = 0;
    u64 local_player = 0;
    if (!SafeRead(base + Vma::WorldChrManPtr, world_chr_man) || world_chr_man < 0x10000ull ||
        !SafeReadAt(world_chr_man, 0x60u, local_player) || local_player < 0x10000ull) {
        return false;
    }

    // 1. Clear temporary wetness/blood overlay nodes linked on ChrIns +0x2A8 via
    //    ChrWetAspectModule::ClearBlood (0x01A52CC0).
    bool wet_cleared = false;
    u64 modules = 0;
    u64 wet_mod = 0;
    if (SafeReadAt(local_player, 0x3B0u, modules) && modules >= 0x10000ull &&
        SafeReadAt(modules, 0xB0u, wet_mod) && wet_mod >= 0x10000ull) {
        u8 pending_flags = 0;
        if (SafeReadAt(wet_mod, 0x26u, pending_flags) && (pending_flags & 0x01u) != 0u) {
            const u8 cleared = static_cast<u8>(pending_flags & ~0x01u);
            SafeWriteAt(wet_mod, 0x26u, cleared);
        }
        u64 owner_chr = 0;
        if (SafeReadAt(wet_mod, 0x08u, owner_chr) && owner_chr == local_player) {
            auto clear_fn = reinterpret_cast<ChrWetClearBloodFn>(base + Vma::ChrWetClearBlood);
            clear_fn(reinterpret_cast<void*>(wet_mod));
            wet_cleared = true;
        }
    }

    // 2. Clear Bloodborne's persistent UV-space blood splatters (GXPaintDecalTarget) on the
    //    Hunter's primary ChrModelIns (+0x48) AND all 24 EquipModelHolder slots (+0x4D0:
    //    hat/head, face, hair, coat/chest, gloves, boots, right/left trick weapons).
    //    Exact same call path as EnemyIns::Respawn (0x018E7BBC) and EquipModelHolder (0x01C9DC2C):
    //      GXFlverModel* flver = [model + 0x10]
    //      GXPaintDecalTarget* pt = [flver + 0x480]
    //      GXPaintDecalTarget::Clear(pt, 0xFFFF)
    std::array<u64, 32> paint_targets{};
    std::size_t paint_count = 0;
    auto collect_model_paint_target = [&](u64 model_ins) noexcept {
        if (model_ins < 0x10000ull || paint_count >= paint_targets.size()) {
            return;
        }
        u64 flver = 0;
        u64 pt = 0;
        u64 mgr = 0;
        u64 q_begin = 0;
        u64 q_end = 0;
        if (!SafeReadAt(model_ins, 0x10u, flver) || flver < 0x10000ull ||
            !SafeReadAt(flver, 0x480u, pt) || pt < 0x10000ull ||
            !SafeReadAt(pt, 0x18u, mgr) || mgr < 0x10000ull ||
            !SafeReadAt(mgr, 0x20u, q_begin) || !SafeReadAt(mgr, 0x28u, q_end)) {
            return;
        }
        for (std::size_t i = 0; i < paint_count; ++i) {
            if (paint_targets[i] == pt) {
                return;
            }
        }
        paint_targets[paint_count++] = pt;
    };

    u64 primary_model = 0;
    if (SafeReadAt(local_player, 0x48u, primary_model)) {
        collect_model_paint_target(primary_model);
    }
    u64 equip_holder = 0;
    if (SafeReadAt(local_player, Vma::PlayerEquipHolderOff, equip_holder) &&
        equip_holder >= 0x10000ull) {
        u64 holder_primary = 0;
        if (SafeReadAt(equip_holder, 0x08u, holder_primary)) {
            collect_model_paint_target(holder_primary);
        }
        for (std::size_t slot = 0; slot < Vma::PlayerEquipSlotCount; ++slot) {
            u64 slot_model = 0;
            if (SafeReadAt(equip_holder, 0x28u + slot * sizeof(u64), slot_model)) {
                collect_model_paint_target(slot_model);
            }
        }
    }

    if (paint_count > 0) {
        // Temporarily bump g_GXPaintDecalCountPerFrame (default=1 -> 16) while the black screen
        // is up so every Hunter armor/face/weapon paint-clear executes in 1-2 frames behind black.
        BoostPaintDecalDrainRate(base);
        auto clear_paint_fn = reinterpret_cast<PaintTargetClearFn>(base + Vma::PaintTargetClear);
        for (std::size_t i = 0; i < paint_count; ++i) {
            clear_paint_fn(reinterpret_cast<void*>(paint_targets[i]), 0xFFFFu);
        }
        out_paint_targets = static_cast<int>(paint_count);
    }

    return wet_cleared || paint_count > 0;
}

int ClearAllWorldDecals(u64 base) noexcept {
    u64 decal_man = 0;
    if (!SafeRead(base + Vma::WorldDecalManPtr, decal_man) || decal_man < 0x10000ull) {
        return 0;
    }
    s32 block_count = 0;
    u64 blocks = 0;
    if (!SafeReadAt(decal_man, 0x10u, block_count) || block_count <= 0 || block_count > 128 ||
        !SafeReadAt(decal_man, 0x18u, blocks) || blocks < 0x10000ull) {
        return 0;
    }
    auto clear_block_fn = reinterpret_cast<WorldDecalBlockClearFn>(base + Vma::WorldDecalBlockClear);
    int cleared = 0;
    for (s32 i = 0; i < block_count; ++i) {
        const u64 block = blocks + static_cast<u64>(i) * 0x6E40u;
        // Validate the two active doubly-linked decal list sentinels (+0x6D80 / +0x6DB8) and
        // free list (+0x6DF0) are mapped before invoking WorldDecalBlock::ClearAllDecals.
        u64 list_a = 0, list_b = 0, free_tail = 0;
        if (!SafeReadAt(block, 0x6D80u, list_a) || list_a < 0x10000ull ||
            !SafeReadAt(block, 0x6DC0u, list_b) || list_b < 0x10000ull ||
            !SafeReadAt(block, 0x6DF8u, free_tail) || free_tail < 0x10000ull) {
            continue;
        }
        clear_block_fn(reinterpret_cast<void*>(block));
        ++cleared;
    }
    return cleared;
}

template <std::size_t N>
void AppendUniqueS32(std::array<s32, N>& arr, std::size_t& count, s32 val) noexcept {
    if (val <= 0 || count >= N) {
        return;
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (arr[i] == val) {
            return;
        }
    }
    arr[count++] = val;
}

template <std::size_t N>
bool ContainsS32(const std::array<s32, N>& arr, std::size_t count, s32 val) noexcept {
    for (std::size_t i = 0; i < count; ++i) {
        if (arr[i] == val) {
            return true;
        }
    }
    return false;
}

// Collects all loaded EVD\0 buffers from SprjEmkSystem's map RB-tree (+0x48).
// Capacity 128 easily covers multi-layer Chalice Dungeons (up to ~40 modular room EMEVDs + m29 + common).
std::size_t CollectLoadedEvdBuffers(u64 emk_sys, std::array<u64, 128>& out_caps,
                                    std::array<u64, 128>& out_bufs,
                                    std::array<u32, 128>& out_sizes) noexcept {
    u64 tree_hdr = 0;
    if (emk_sys < 0x10000ull || !SafeReadAt(emk_sys, 0x48u, tree_hdr) || tree_hdr < 0x10000ull) {
        return 0;
    }
    std::size_t evd_count = 0;
    u64 node = 0;
    if (SafeReadAt(tree_hdr, 0x00u, node)) {
        for (int step = 0; step < 256 && node != 0 && node != tree_hdr; ++step) {
            u8 is_nil = 1;
            if (!SafeReadAt(node, 0x19u, is_nil) || is_nil != 0u) {
                break;
            }
            u64 cap = 0;
            u64 buf = 0;
            u32 magic = 0;
            u32 file_sz = 0;
            if (SafeReadAt(node, 0x28u, cap) && cap >= 0x10000ull &&
                SafeReadAt(cap, 0x08u, buf) && buf >= 0x10000ull &&
                SafeRead(buf, magic) && magic == 0x00445645u &&
                SafeReadAt(buf, 0x0Cu, file_sz) && file_sz >= 0x90u &&
                file_sz <= 16u * 1024u * 1024u &&
                runtime_memory_is_mapped(static_cast<std::uintptr_t>(buf), file_sz) &&
                evd_count < out_caps.size()) {
                out_caps[evd_count] = cap;
                out_bufs[evd_count] = buf;
                out_sizes[evd_count] = file_sz;
                ++evd_count;
            }
            // In-order RB-tree successor (exact mirror of 0x012F15A2..0x012F15E5).
            u64 right = 0;
            u8 right_nil = 1;
            if (SafeReadAt(node, 0x10u, right) && right >= 0x10000ull &&
                SafeReadAt(right, 0x19u, right_nil) && right_nil == 0u) {
                node = right;
                for (int down = 0; down < 64; ++down) {
                    u64 left = 0;
                    u8 left_nil = 1;
                    if (!SafeReadAt(node, 0x00u, left) || left < 0x10000ull ||
                        !SafeReadAt(left, 0x19u, left_nil) || left_nil != 0u) {
                        break;
                    }
                    node = left;
                }
            } else {
                u64 parent = 0;
                for (int up = 0; up < 64; ++up) {
                    u8 p_nil = 1;
                    u64 p_right = 0;
                    if (!SafeReadAt(node, 0x08u, parent) || parent < 0x10000ull ||
                        !SafeReadAt(parent, 0x19u, p_nil) || p_nil != 0u) {
                        node = parent;
                        break;
                    }
                    if (!SafeReadAt(parent, 0x10u, p_right) || p_right != node) {
                        node = parent;
                        break;
                    }
                    node = parent;
                }
            }
        }
    }
    return evd_count;
}

// Reads the exact MSB entity_id for WorldChrMan block enemy slot `slot_idx`.
// Exact mirror of map-load entity registration at 0x0190D515..0x0190D64C.
s32 ReadWorldChrSlotEntityId(u64 block, s32 slot_idx) noexcept {
    if (block < 0x10000ull || slot_idx < 0) {
        return -1;
    }
    u64 map_block = 0;
    u64 msb_res = 0;
    s32 part_cnt = 0;
    u64 parts = 0;
    u64 msb_hdr = 0;
    u32 msb_ver = 0;
    if (!SafeReadAt(block, Vma::WorldChrBlockMapPtrOff, map_block) || map_block < 0x10000ull ||
        !SafeReadAt(map_block, Vma::MapBlockMsbResOff, msb_res) || msb_res < 0x10000ull ||
        !SafeReadAt(msb_res, Vma::MsbResEnemyPartCntOff, part_cnt) || slot_idx >= part_cnt ||
        !SafeReadAt(msb_res, Vma::MsbResEnemyPartsOff, parts) || parts < 0x10000ull ||
        !SafeReadAt(msb_res, Vma::MsbResHeaderOff, msb_hdr) || msb_hdr < 0x10000ull ||
        !SafeRead(msb_hdr, msb_ver)) {
        return -1;
    }
    u64 msb_part = 0;
    if (!SafeRead(parts + static_cast<u64>(slot_idx) * sizeof(u64), msb_part) ||
        msb_part < 0x10000ull) {
        return -1;
    }
    const u64 ent_off = (msb_ver >= 3u) ? Vma::MsbPartEntityDataOffV3 : Vma::MsbPartEntityDataOffV2;
    u64 ent_data = 0;
    s32 entity_id = -1;
    if (!SafeReadAt(msb_part, ent_off, ent_data) || ent_data < 0x10000ull ||
        !SafeRead(ent_data, entity_id) || entity_id <= 0) {
        return -1;
    }
    return entity_id;
}

void CollectLoadedEmevdBossEntityIds(u64 base, std::array<s32, 256>& out_ids,
                                     std::size_t& out_count) noexcept {
    out_count = 0;
    u64 emk_sys = 0;
    if (!SafeRead(base + Vma::SprjEmkSystemPtr, emk_sys) || emk_sys < 0x10000ull) {
        return;
    }
    std::array<u64, 128> evd_caps{};
    std::array<u64, 128> evd_bufs{};
    std::array<u32, 128> evd_sizes{};
    const std::size_t evd_count = CollectLoadedEvdBuffers(emk_sys, evd_caps, evd_bufs, evd_sizes);
    if (evd_count == 0) {
        return;
    }

    std::array<EmevdBufferView, 128> views{};
    for (std::size_t i = 0; i < evd_count; ++i) {
        views[i] = {reinterpret_cast<const u8*>(evd_bufs[i]), static_cast<std::size_t>(evd_sizes[i])};
    }

    std::array<EmevdArgInstanceView, 256> live_args{};
    std::size_t live_arg_count = 0;
    u64 active_ev = 0;
    if (SafeReadAt(emk_sys, 0x00u, active_ev)) {
        for (int step = 0; step < 512 && active_ev >= 0x10000ull; ++step) {
            if (live_arg_count < live_args.size()) {
                u32 ev_id = 0, asz = 0;
                u64 abuf = 0;
                if (SafeReadAt(active_ev, 0x28u, ev_id) &&
                    SafeReadAt(active_ev, 0x90u, asz) &&
                    SafeReadAt(active_ev, 0x98u, abuf) &&
                    abuf >= 0x10000ull && asz >= 4u && asz <= 256u &&
                    runtime_memory_is_mapped(static_cast<std::uintptr_t>(abuf), asz)) {
                    live_args[live_arg_count++] = {ev_id, reinterpret_cast<const u8*>(abuf), asz};
                }
            }
            u64 next = 0;
            if (!SafeReadAt(active_ev, 0x70u, next)) {
                break;
            }
            active_ev = next;
        }
    }

    out_count = ExtractBossEntityIdsFromEmevdBuffers(
        views.data(), evd_count, live_args.data(), live_arg_count,
        out_ids.data(), out_ids.size());
}

void RestoreProtectedBossNpcParams() noexcept {
    const u64 base = g_image_base.load(std::memory_order_acquire);
    u64 world_chr_man = 0;
    s32 block_count = 0;
    u64 blocks = 0;
    const bool have_wcm =
        (base != 0u) &&
        SafeRead(base + Vma::WorldChrManPtr, world_chr_man) && world_chr_man >= 0x10000ull &&
        SafeReadAt(world_chr_man, 0x20u, block_count) && block_count > 0 && block_count <= 256 &&
        SafeReadAt(world_chr_man, 0x28u, blocks) && blocks >= 0x10000ull;

    for (std::size_t k = 0; k < g_boss_param_override_count; ++k) {
        const auto& ov = g_boss_param_overrides[k];
        if (ov.npc_holder_addr < 0x10000ull || ov.orig_row_addr < 0x10000ull) {
            continue;
        }
        // Verify the exact owning EnemyIns slot is still live with the same npc_holder pointer
        // before writing back (ResetEnemySet destroys & recreates unskipped Chalice Hunters with
        // fresh stock SoloParamRepository rows, so we must never touch freed npc_holder memory).
        if (ov.chr_addr >= 0x10000ull && ov.block_idx >= 0 && ov.slot_idx >= 0) {
            if (!have_wcm || ov.block_idx >= block_count) {
                continue;
            }
            const u64 block = blocks + static_cast<u64>(ov.block_idx) * 0x160u;
            s32 chr_count = 0;
            u64 entries = 0;
            u64 cur_chr = 0;
            u64 cur_holder = 0;
            if (!SafeReadAt(block, 0xB8u, chr_count) || ov.slot_idx >= chr_count ||
                !SafeReadAt(block, 0xC0u, entries) || entries < 0x10000ull ||
                !SafeRead(entries + static_cast<u64>(ov.slot_idx) * 0x38u, cur_chr) ||
                cur_chr != ov.chr_addr ||
                ov.npc_holder_off == 0u ||
                !SafeReadAt(cur_chr, ov.npc_holder_off, cur_holder) ||
                cur_holder != ov.npc_holder_addr) {
                continue;
            }
        }
        const u64 cloned_addr = reinterpret_cast<u64>(ov.cloned_row.data());
        u64 cur_row = 0;
        // Only restore if npc_holder->row still points to our cloned row (guards against map unload).
        if (SafeReadAt(ov.npc_holder_addr, 0x08u, cur_row) && cur_row == cloned_addr) {
            SafeWriteAt(ov.npc_holder_addr, 0x08u, ov.orig_row_addr);
        }
    }
    g_boss_param_override_count = 0;
}

// Generic in-RAM scan of SprjEmkSystem's loaded EVD\0 buffers (RB-tree at +0x48, active events
// at +0x00, RestartRecords at +0x18) to restore repeatable rest_behavior==1 trap objects (e.g.
// Central Yharnam flaming boulder 2411220/2411221, Church Workshop boulder 2421300/2421301,
// Old Hunters flaming boulder 3401401, Forbidden Woods / Research Hall / Fishing Hamlet traps)
// BEFORE WorldChrMan +0xA6C restarts their rest_behavior==1 EMEVD scripts.
// Strictly excludes any object referenced by rest_behavior==0 permanent events (doors/shortcuts/walls).
int ResetRepeatableEmevdTrapObjects(u64 base) noexcept {
    u64 emk_sys = 0;
    if (!SafeRead(base + Vma::SprjEmkSystemPtr, emk_sys) || emk_sys < 0x10000ull) {
        return 0;
    }
    u64 tree_hdr = 0;
    if (!SafeReadAt(emk_sys, 0x48u, tree_hdr) || tree_hdr < 0x10000ull) {
        return 0;
    }

    std::array<u64, 128> evd_caps{};
    std::array<u64, 128> evd_bufs{};
    std::array<u32, 128> evd_sizes{};
    const std::size_t evd_count = CollectLoadedEvdBuffers(emk_sys, evd_caps, evd_bufs, evd_sizes);
    if (evd_count == 0) {
        u64 first_node = 0, first_cap = 0, first_buf = 0;
        u8 first_nil = 0xFFu;
        u32 first_magic = 0;
        if (SafeReadAt(tree_hdr, 0x00u, first_node) && first_node >= 0x10000ull) {
            SafeReadAt(first_node, 0x19u, first_nil);
            if (SafeReadAt(first_node, 0x28u, first_cap) && first_cap >= 0x10000ull &&
                SafeReadAt(first_cap, 0x08u, first_buf) && first_buf >= 0x10000ull) {
                SafeRead(first_buf, first_magic);
            }
        }
        std::fprintf(stderr,
                     "[bb-lamp] Trap scan: evds=0 (emk=0x%llx hdr=0x%llx node=0x%llx nil=%u "
                     "cap=0x%llx buf=0x%llx magic=0x%08x)\n",
                     static_cast<unsigned long long>(emk_sys),
                     static_cast<unsigned long long>(tree_hdr),
                     static_cast<unsigned long long>(first_node),
                     static_cast<unsigned>(first_nil),
                     static_cast<unsigned long long>(first_cap),
                     static_cast<unsigned long long>(first_buf), first_magic);
        return 0;
    }

    // Also gather parameterized event instances (event_id, evd_cap, arg_buf, arg_size) from
    // SprjEmkSystem's finished RestartRecord list (+0x18) and active event list (+0x00).
    struct EventArgInst {
        u64 evd_cap  = 0;
        u32 ev_id    = 0;
        u32 arg_size = 0;
        u64 arg_buf  = 0;
    };
    std::array<EventArgInst, 256> arg_insts{};
    std::size_t arg_inst_count = 0;

    u64 rec_head = 0;
    if (SafeReadAt(emk_sys, 0x18u, rec_head) && rec_head >= 0x10000ull) {
        u64 cur = 0;
        if (SafeRead(rec_head, cur)) {
            for (int step = 0; step < 512 && cur >= 0x10000ull && cur != rec_head; ++step) {
                u64 rec = 0;
                if (SafeReadAt(cur, 0x10u, rec) && rec >= 0x10000ull &&
                    arg_inst_count < arg_insts.size()) {
                    u32 ev_id = 0, asz = 0;
                    u64 abuf = 0, cap = 0;
                    if (SafeReadAt(rec, 0x00u, ev_id) && SafeReadAt(rec, 0x10u, abuf) &&
                        SafeReadAt(rec, 0x18u, asz) && SafeReadAt(rec, 0x20u, cap) &&
                        abuf >= 0x10000ull && asz >= 4u && asz <= 256u) {
                        arg_insts[arg_inst_count++] = {cap, ev_id, asz, abuf};
                    }
                }
                u64 next = 0;
                if (!SafeRead(cur, next)) {
                    break;
                }
                cur = next;
            }
        }
    }
    u64 active_ev = 0;
    if (SafeReadAt(emk_sys, 0x00u, active_ev)) {
        for (int step = 0; step < 512 && active_ev >= 0x10000ull; ++step) {
            if (arg_inst_count < arg_insts.size()) {
                u32 ev_id = 0, asz = 0;
                u64 abuf = 0, cap = 0;
                if (SafeReadAt(active_ev, 0x28u, ev_id) && SafeReadAt(active_ev, 0x80u, cap) &&
                    SafeReadAt(active_ev, 0x90u, asz) && SafeReadAt(active_ev, 0x98u, abuf) &&
                    abuf >= 0x10000ull && asz >= 4u && asz <= 256u) {
                    arg_insts[arg_inst_count++] = {cap, ev_id, asz, abuf};
                }
            }
            u64 next = 0;
            if (!SafeReadAt(active_ev, 0x70u, next)) {
                break;
            }
            active_ev = next;
        }
    }

    std::array<s32, 256> perm_objs{};
    std::size_t perm_count = 0;
    std::array<s32, 128> trap_objs{};
    std::size_t trap_count = 0;

    for (std::size_t f = 0; f < evd_count; ++f) {
        const u64 buf = evd_bufs[f];
        const u64 cap = evd_caps[f];
        u32 file_sz = 0;
        u64 ev_cnt = 0, ev_off = 0, ins_off = 0, param_off = 0, arg_off = 0;
        if (!SafeReadAt(buf, 0x0Cu, file_sz) || file_sz < 0x90u || file_sz > 16u * 1024u * 1024u ||
            !SafeReadAt(buf, 0x10u, ev_cnt) || ev_cnt == 0 || ev_cnt > 4096u ||
            !SafeReadAt(buf, 0x18u, ev_off) || !SafeReadAt(buf, 0x28u, ins_off) ||
            !SafeReadAt(buf, 0x58u, param_off) || !SafeReadAt(buf, 0x78u, arg_off)) {
            continue;
        }

        for (u64 e = 0; e < ev_cnt; ++e) {
            const u64 eo = ev_off + e * 0x30u;
            if (eo + 0x30u > file_sz) {
                break;
            }
            u64 ev_id = 0, icnt = 0, iboff = 0, pcnt = 0, pboff = 0;
            u32 rb = 0;
            if (!SafeReadAt(buf, eo + 0x00u, ev_id) || !SafeReadAt(buf, eo + 0x08u, icnt) ||
                !SafeReadAt(buf, eo + 0x10u, iboff) || !SafeReadAt(buf, eo + 0x18u, pcnt) ||
                !SafeReadAt(buf, eo + 0x20u, pboff) || !SafeReadAt(buf, eo + 0x28u, rb) ||
                icnt == 0 || icnt > 4096u) {
                continue;
            }

            bool has_break = false;
            bool has_enable_on = false;
            bool has_enable_off = false;
            std::array<s32, 32> ev_objs{};
            std::size_t ev_obj_count = 0;

            for (u64 j = 0; j < icnt; ++j) {
                const u64 io = ins_off + iboff + j * 0x20u;
                if (io + 0x20u > file_sz) {
                    break;
                }
                u32 bank = 0, iid = 0;
                u64 asz = 0, aoff = 0;
                if (!SafeReadAt(buf, io + 0x00u, bank) || !SafeReadAt(buf, io + 0x04u, iid) ||
                    bank != 2005u || (iid != 1u && iid != 3u)) {
                    continue;
                }
                if (!SafeReadAt(buf, io + 0x08u, asz) || !SafeReadAt(buf, io + 0x10u, aoff) ||
                    asz < 4u || aoff == ~0ull || arg_off + aoff + 4u > file_sz) {
                    continue;
                }
                s32 eid = 0;
                SafeReadAt(buf, arg_off + aoff, eid);
                if (iid == 1u) {
                    has_break = true;
                } else if (iid == 3u && asz >= 5u && arg_off + aoff + 5u <= file_sz) {
                    u8 en = 0;
                    SafeReadAt(buf, arg_off + aoff + 4u, en);
                    if (en != 0u) {
                        has_enable_on = true;
                    } else {
                        has_enable_off = true;
                    }
                }
                if (eid > 0) {
                    AppendUniqueS32(ev_objs, ev_obj_count, eid);
                } else if (eid == 0 && pcnt > 0 && pcnt <= 256u) {
                    // Resolve parameterized entity_id from EVD param table (32-byte stride:
                    // +0x00 ins_idx, +0x08 tgt_off, +0x10 src_off, +0x18 len) & active/restart args.
                    for (u64 p = 0; p < pcnt; ++p) {
                        const u64 po = param_off + pboff + p * 0x20u;
                        if (po + 0x20u > file_sz) {
                            break;
                        }
                        u64 p_ins = 0, p_tgt = 0, p_src = 0;
                        u32 p_len = 0;
                        if (!SafeReadAt(buf, po + 0x00u, p_ins) || p_ins != j ||
                            !SafeReadAt(buf, po + 0x08u, p_tgt) || p_tgt != 0u ||
                            !SafeReadAt(buf, po + 0x10u, p_src) ||
                            !SafeReadAt(buf, po + 0x18u, p_len) || p_len != 4u) {
                            continue;
                        }
                        for (std::size_t ai = 0; ai < arg_inst_count; ++ai) {
                            if (arg_insts[ai].evd_cap == cap &&
                                arg_insts[ai].ev_id == static_cast<u32>(ev_id) &&
                                p_src + 4u <= arg_insts[ai].arg_size) {
                                s32 sub_eid = 0;
                                if (SafeReadAt(arg_insts[ai].arg_buf, p_src, sub_eid) && sub_eid > 0) {
                                    AppendUniqueS32(ev_objs, ev_obj_count, sub_eid);
                                }
                            }
                        }
                    }
                }
            }

            if (ev_obj_count == 0) {
                continue;
            }
            if (rb == 0u) {
                for (std::size_t k = 0; k < ev_obj_count; ++k) {
                    AppendUniqueS32(perm_objs, perm_count, ev_objs[k]);
                }
            } else if (rb == 1u && (has_break || (has_enable_on && has_enable_off))) {
                for (std::size_t k = 0; k < ev_obj_count; ++k) {
                    AppendUniqueS32(trap_objs, trap_count, ev_objs[k]);
                }
            }
        }
    }

    auto find_obj_fn = reinterpret_cast<FindObjByEntityIdFn>(base + Vma::FindObjByEntityId);
    auto restore_fn  = reinterpret_cast<ObjRestoreFn>(base + Vma::ObjRestoreObject);
    auto set_mdl_fn  = reinterpret_cast<SetObjectEnableFn>(base + Vma::SetObjectModelEnable);
    auto set_hit_fn  = reinterpret_cast<SetObjectEnableFn>(base + Vma::SetObjectHitEnable);

    int restored_traps = 0;
    int skipped_perm = 0;
    int skipped_not_found = 0;
    int skipped_bad_entry = 0;
    for (std::size_t i = 0; i < trap_count; ++i) {
        const s32 eid = trap_objs[i];
        if (ContainsS32(perm_objs, perm_count, eid)) {
            ++skipped_perm;
            continue;
        }
        void* obj_ptr = find_obj_fn(eid);
        const u64 obj = reinterpret_cast<u64>(obj_ptr);
        if (obj < 0x10000ull) {
            ++skipped_not_found;
            continue;
        }
        // Validate only pointers unconditionally dereferenced by ObjRestoreObject (0x015A11C0)
        // and SetObjectModelEnable (0x015A6F60): obj+0x10 (entry) and optional obj+0x28 ->
        // obj+0x20 -> +0x88. Do NOT require obj+0x270 (Havok/model sub-object), which can be
        // nullptr on disabled/destroyed/dummy trap objects (e.g. 2411220/2411221) and is
        // explicitly null-checked inside 0x015A13DB.
        u64 obj_entry = 0;
        if (!SafeReadAt(obj, 0x10u, obj_entry) || obj_entry < 0x10000ull) {
            ++skipped_bad_entry;
            continue;
        }
        u64 msb_part = 0;
        if (SafeReadAt(obj, 0x28u, msb_part) && msb_part != 0) {
            u64 map_blk = 0;
            u64 blk_hdr = 0;
            if (!SafeReadAt(obj, 0x20u, map_blk) || map_blk < 0x10000ull ||
                !SafeReadAt(map_blk, 0x88u, blk_hdr) || blk_hdr < 0x10000ull) {
                ++skipped_bad_entry;
                continue;
            }
        }
        restore_fn(obj_ptr);
        set_mdl_fn(eid, 1);
        set_hit_fn(eid, 1);
        ++restored_traps;
    }
    std::fprintf(stderr,
                 "[bb-lamp] Trap scan: evds=%zu, args=%zu, perm=%zu, cands=%zu, "
                 "restored=%d (skip_perm=%d, not_found=%d, bad_entry=%d)\n",
                 evd_count, arg_inst_count, perm_count, trap_count, restored_traps,
                 skipped_perm, skipped_not_found, skipped_bad_entry);
    return restored_traps;
}

bool PrepareAndRequestNativeBonfireReset(u64 base, int& out_boss_protected,
                                         int& out_emevd_boss_eids,
                                         int& out_chalice_unskipped) noexcept {
    out_boss_protected = 0;
    out_emevd_boss_eids = 0;
    out_chalice_unskipped = 0;
    g_disabled_enemy_count = 0;
    RestoreProtectedBossNpcParams();

    u64 world_chr_man = 0;
    u64 chr_task_man = 0;
    if (!SafeRead(base + Vma::WorldChrManPtr, world_chr_man) || world_chr_man < 0x10000ull ||
        !SafeRead(base + Vma::WorldChrTaskManPtr, chr_task_man) || chr_task_man < 0x10000ull) {
        return false;
    }
    // Native state machine must be idle (0) before requesting a new bonfire reset.
    s32 cur_state = -1;
    if (!SafeReadAt(world_chr_man, Vma::WorldChrBonfireOff, cur_state) || cur_state != 0) {
        return false;
    }

    u64 local_player = 0;
    SafeReadAt(world_chr_man, 0x60u, local_player);

    std::array<s32, 3> boss_handles = {-1, -1, -1};
    u64 menu_man = 0;
    if (SafeRead(base + Vma::MenuManPtr, menu_man) && menu_man >= 0x10000ull) {
        for (std::size_t s = 0; s < boss_handles.size(); ++s) {
            SafeReadAt(menu_man, Vma::MenuManBossGaugeOff + s * 0x14u, boss_handles[s]);
        }
    }

    // Collect every Story, DLC, and Chalice boss entity_id from loaded EMEVD buffers (including
    // EV 0 calls into m29.emevd) so Chalice bosses with npcType==0 & isSkipBonfireReset==0
    // (105 NpcParams: Watchers, Watchdog, Keeper, Brainsucker, etc.) are protected both before
    // entering the boss room AND after death without mutating shared SoloParamRepository rows.
    std::array<s32, 256> emevd_boss_ids{};
    std::size_t emevd_boss_count = 0;
    CollectLoadedEmevdBossEntityIds(base, emevd_boss_ids, emevd_boss_count);
    out_emevd_boss_eids = static_cast<int>(emevd_boss_count);

    s32 block_count = 0;
    u64 blocks = 0;
    if (!SafeReadAt(world_chr_man, 0x20u, block_count) || block_count <= 0 || block_count > 256 ||
        !SafeReadAt(world_chr_man, 0x28u, blocks) || blocks < 0x10000ull) {
        return false;
    }

    const u64 enemy_vtbl   = base + Vma::EnemyInsVtable;
    const u64 player_vtbl0 = base + Vma::PlayerInsVtable0;
    const u64 player_vtbl1 = base + Vma::PlayerInsVtable1;
    const bool is_chalice = (ReadCurrentPackedMap(base) & 0xFF000000u) == Vma::PackedMapChaliceArea;
    for (s32 b = 0; b < block_count; ++b) {
        const u64 block = blocks + static_cast<u64>(b) * 0x160u;
        s32 chr_count = 0;
        u64 entries = 0;
        if (!SafeReadAt(block, 0xB8u, chr_count) || chr_count <= 0 || chr_count > 16384 ||
            !SafeReadAt(block, 0xC0u, entries) || entries < 0x10000ull) {
            continue;
        }
        for (s32 i = 0; i < chr_count; ++i) {
            u64 chr = 0;
            if (!SafeRead(entries + static_cast<u64>(i) * 0x38u, chr) || chr < 0x10000ull ||
                chr == local_player) {
                continue;
            }
            u64 vtbl = 0;
            if (!SafeRead(chr, vtbl)) {
                continue;
            }
            const u64 npc_holder_off = ResolveBonfireNpcHolderOffset(
                vtbl, enemy_vtbl, player_vtbl0, player_vtbl1, is_chalice, chr == local_player);
            if (npc_holder_off == 0u) {
                continue;
            }
            s32 handle = -1;
            const bool is_boss_gauge =
                SafeReadAt(chr, 0x08u, handle) && handle != -1 &&
                (handle == boss_handles[0] || handle == boss_handles[1] || handle == boss_handles[2]);
            const s32 entity_id = ReadWorldChrSlotEntityId(block, i);
            const bool is_emevd_boss =
                entity_id > 0 && ContainsS32(emevd_boss_ids, emevd_boss_count, entity_id);

            u64 npc_holder = 0;
            s32 npc_param_id = -1;
            u64 npc_param = 0;
            u8 npc_type = 0xFFu;
            u8 npc_team = 0u;
            s32 chr_team = -1;
            if (SafeReadAt(chr, npc_holder_off, npc_holder) && npc_holder >= 0x10000ull &&
                SafeReadAt(npc_holder, 0x00u, npc_param_id) &&
                SafeReadAt(npc_holder, 0x08u, npc_param) && npc_param >= 0x10000ull &&
                SafeReadAt(npc_param, Vma::NpcParamTypeOff, npc_type) &&
                SafeReadAt(npc_param, Vma::NpcParamTeamOff, npc_team) &&
                SafeReadAt(chr, 0x88u, chr_team)) {
                if (ShouldProtectEnemyFromBonfireReset(npc_param_id, npc_type, npc_team, chr_team,
                                                       is_boss_gauge, is_emevd_boss, is_chalice)) {
                    // Apply FromSoftware's native isSkipBonfireReset bit (0x02000000 @ NpcParam +0x145)
                    // strictly per-instance on [chr + npc_holder_off]->row during the ~50 ms bonfire reset,
                    // then restore the original row pointer in RestoreProtectedBossNpcParams().
                    // Never mutates shared SoloParamRepository NpcParam rows (so regular Chalice mobs
                    // sharing the same NpcParam ID as a boss continue to respawn normally).
                    u32 flags_145 = 0;
                    if (SafeReadAt(npc_param, Vma::NpcParamBonfireFlagsOff, flags_145) &&
                        (flags_145 & Vma::NpcParamSkipBonfireResetBit) == 0u &&
                        g_boss_param_override_count < g_boss_param_overrides.size() &&
                        runtime_memory_is_mapped(static_cast<std::uintptr_t>(npc_param),
                                                 Vma::NpcParamRowSize)) {
                        auto& ov = g_boss_param_overrides[g_boss_param_override_count];
                        ov.chr_addr = chr;
                        ov.npc_holder_addr = npc_holder;
                        ov.npc_holder_off = npc_holder_off;
                        ov.orig_row_addr = npc_param;
                        ov.block_idx = b;
                        ov.slot_idx = i;
                        ov.PrepareClonedRowFrom(reinterpret_cast<const u8*>(npc_param), true);
                        const u64 cloned_addr = reinterpret_cast<u64>(ov.cloned_row.data());
                        if (SafeWriteAt(npc_holder, 0x08u, cloned_addr)) {
                            ++g_boss_param_override_count;
                            ++out_boss_protected;
                        }
                    }
                    continue;
                } else if (IsChaliceRespawnableSkipEnemy(npc_param_id, npc_type, npc_team, chr_team,
                                                         is_boss_gauge, is_emevd_boss, is_chalice)) {
                    // Non-boss hostile Chalice Hunters (7000..7210 / X00007000..X00007210, e.g.
                    // c0000 PlayerIns Bone Ash Hunter 7040 in cummmfpk at +0x440) and Pthumerian
                    // twin-blade/staff mobs (X10305005/X10305015) ship with isSkipBonfireReset=1 in
                    // stock NpcParam.param. Temporarily clear bit 25 on a per-instance row clone so
                    // native ResetEnemySet respawns them identically to a map reload / Bold Hunter's Mark.
                    u32 flags_145 = 0;
                    if (SafeReadAt(npc_param, Vma::NpcParamBonfireFlagsOff, flags_145) &&
                        (flags_145 & Vma::NpcParamSkipBonfireResetBit) != 0u &&
                        g_boss_param_override_count < g_boss_param_overrides.size() &&
                        runtime_memory_is_mapped(static_cast<std::uintptr_t>(npc_param),
                                                 Vma::NpcParamRowSize)) {
                        auto& ov = g_boss_param_overrides[g_boss_param_override_count];
                        ov.chr_addr = chr;
                        ov.npc_holder_addr = npc_holder;
                        ov.npc_holder_off = npc_holder_off;
                        ov.orig_row_addr = npc_param;
                        ov.block_idx = b;
                        ov.slot_idx = i;
                        ov.PrepareClonedRowFrom(reinterpret_cast<const u8*>(npc_param), false);
                        const u64 cloned_addr = reinterpret_cast<u64>(ov.cloned_row.data());
                        if (SafeWriteAt(npc_holder, 0x08u, cloned_addr)) {
                            ++g_boss_param_override_count;
                            ++out_chalice_unskipped;
                        }
                    }
                }
            }

            // Snapshot regular enemies already disabled before rest (e.g. Blood Moon / Event 0
            // world-phase enemies) so they remain disabled after ResetEnemySet recreates slots.
            u64 entry_ptr = 0;
            u8 entry_flags = 0;
            if (SafeReadAt(chr, 0x18u, entry_ptr) && entry_ptr >= 0x10000ull &&
                SafeReadAt(entry_ptr, 0x20u, entry_flags) && (entry_flags & 0x01u) != 0u &&
                g_disabled_enemy_count < g_disabled_enemy_slots.size()) {
                g_disabled_enemy_slots[g_disabled_enemy_count++] = {b, i};
            }
        }
    }

    // Trigger Bloodborne's complete built-in 5-stage Dark Souls bonfire reset engine:
    //   State 1 (WorldChrMan::Update 0x01915320): quiesces regular enemies, cleans WorldDropMan,
    //     destroys & recreates every regular EnemyIns spotless from MSB (0x018DAD90), resets spawners.
    //   State 3 (SprjEmkSystem::Update 0x012F0F90): clears event SFX & transient rest flags
    //     (SprjEventFlagMan::OnRest 0x013BD470), restarts ALL rest_behavior==1 EMEVD scripts!
    //   State 4 -> 5 -> 0: unfreezes enemies and returns to idle (~3 frames / ~50 ms).
    auto req_fn = reinterpret_cast<RequestBonfireResetFn>(base + Vma::RequestBonfireReset);
    req_fn(reinterpret_cast<void*>(world_chr_man));
    return true;
}

int RestorePreRestDisabledEnemies(u64 base) noexcept {
    if (g_disabled_enemy_count == 0) {
        return 0;
    }
    u64 world_chr_man = 0;
    s32 block_count = 0;
    u64 blocks = 0;
    if (!SafeRead(base + Vma::WorldChrManPtr, world_chr_man) || world_chr_man < 0x10000ull ||
        !SafeReadAt(world_chr_man, 0x20u, block_count) || block_count <= 0 || block_count > 256 ||
        !SafeReadAt(world_chr_man, 0x28u, blocks) || blocks < 0x10000ull) {
        g_disabled_enemy_count = 0;
        return 0;
    }
    const u64 enemy_vtbl   = base + Vma::EnemyInsVtable;
    const u64 player_vtbl0 = base + Vma::PlayerInsVtable0;
    const u64 player_vtbl1 = base + Vma::PlayerInsVtable1;
    const bool is_chalice = (ReadCurrentPackedMap(base) & 0xFF000000u) == Vma::PackedMapChaliceArea;
    u64 local_player = 0;
    SafeReadAt(world_chr_man, 0x60u, local_player);
    auto set_disable_fn = reinterpret_cast<ChrSetDisableFn>(base + Vma::ChrInsSetDisable);
    int re_disabled = 0;
    for (std::size_t k = 0; k < g_disabled_enemy_count; ++k) {
        const auto [b, i] = g_disabled_enemy_slots[k];
        if (b < 0 || b >= block_count || i < 0) {
            continue;
        }
        const u64 block = blocks + static_cast<u64>(b) * 0x160u;
        s32 chr_count = 0;
        u64 entries = 0;
        if (!SafeReadAt(block, 0xB8u, chr_count) || i >= chr_count ||
            !SafeReadAt(block, 0xC0u, entries) || entries < 0x10000ull) {
            continue;
        }
        u64 chr = 0;
        u64 vtbl = 0;
        u64 entry_ptr = 0;
        u8 entry_flags = 0;
        if (!SafeRead(entries + static_cast<u64>(i) * 0x38u, chr) || chr < 0x10000ull ||
            !SafeRead(chr, vtbl) ||
            ResolveBonfireNpcHolderOffset(vtbl, enemy_vtbl, player_vtbl0, player_vtbl1,
                                          is_chalice, chr == local_player) == 0u ||
            !SafeReadAt(chr, 0x18u, entry_ptr) || entry_ptr < 0x10000ull ||
            !SafeReadAt(entry_ptr, 0x20u, entry_flags) || (entry_flags & 0x01u) != 0u) {
            continue;
        }
        set_disable_fn(reinterpret_cast<void*>(chr), 1u);
        ++re_disabled;
    }
    g_disabled_enemy_count = 0;
    return re_disabled;
}

s32 ReadNativeBonfireResetState(u64 base) noexcept {
    u64 world_chr_man = 0;
    s32 state = 0;
    if (!SafeRead(base + Vma::WorldChrManPtr, world_chr_man) || world_chr_man < 0x10000ull ||
        !SafeReadAt(world_chr_man, Vma::WorldChrBonfireOff, state)) {
        return 0;
    }
    return state;
}

void ExecuteSeamlessAreaReset(u64 base) noexcept {
    g_reset_report = {};
    g_reset_report.started = Clock::now();
    ExecuteLiveRecoverAndRefill(base);
    g_reset_report.hunter_blood  = ClearLocalPlayerBlood(base, g_reset_report.paint_targets);
    g_reset_report.decal_blocks  = ClearAllWorldDecals(base);
    g_reset_report.destructibles = ResetBrokenDestructiblesInPlace(base);
    g_reset_report.traps         = ResetRepeatableEmevdTrapObjects(base);

    if (PrepareAndRequestNativeBonfireReset(base, g_reset_report.boss_protected,
                                            g_reset_report.emevd_boss_eids,
                                            g_reset_report.chalice_unskipped)) {
        g_reset_report.native_pending = true;
        g_reset_report.native_done = false;
        return;
    }

    // Fallback if WorldChrMan's native state machine is unavailable or busy.
    EnemyResetStats st{};
    ResetRegularEnemiesInPlace(base, st);
    g_reset_report.native_pending = false;
    g_reset_report.native_done = true;
    std::fprintf(stderr,
                 "[bb-lamp] Fallback in-place area reset: destructibles=%d, traps=%d, decals=%d, "
                 "hunter_blood=%d (paint=%d), enemies=%d (alive=%d, revived=%d)\n",
                 g_reset_report.destructibles, g_reset_report.traps, g_reset_report.decal_blocks,
                 g_reset_report.hunter_blood ? 1 : 0, g_reset_report.paint_targets,
                 st.alive + st.revived, st.alive, st.revived);
}

float SmoothCosine01(double t) noexcept {
    const double clamped = std::clamp(t, 0.0, 1.0);
    return static_cast<float>(0.5 - 0.5 * std::cos(clamped * 3.14159265358979323846));
}

bool IsLoading(u64 base) noexcept {
    return IsNowLoadingActive(base);
}

bool ReadLocalPlayerPos(u64 base, float out_pos[3]) noexcept {
    out_pos[0] = out_pos[1] = out_pos[2] = 0.0f;
    u64 world_chr_man = 0;
    u64 local_player = 0;
    u64 modules = 0;
    u64 phys_mod = 0;
    if (!SafeRead(base + Vma::WorldChrManPtr, world_chr_man) || world_chr_man < 0x10000ull ||
        !SafeReadAt(world_chr_man, 0x60u, local_player) || local_player < 0x10000ull ||
        !SafeReadAt(local_player, 0x3B0u, modules) || modules < 0x10000ull ||
        !SafeReadAt(modules, 0x68u, phys_mod) || phys_mod < 0x10000ull) {
        return false;
    }
    return SafeReadAt(phys_mod, 0x1E0u, out_pos[0]) &&
           SafeReadAt(phys_mod, 0x1E4u, out_pos[1]) &&
           SafeReadAt(phys_mod, 0x1E8u, out_pos[2]);
}

bool HasLiveLocalPlayer(u64 base) noexcept {
    u64 world_chr_man = 0;
    u64 local_player = 0;
    if (!SafeRead(base + Vma::WorldChrManPtr, world_chr_man) || world_chr_man < 0x10000ull ||
        !SafeReadAt(world_chr_man, 0x60u, local_player) || local_player < 0x10000ull) {
        return false;
    }
    u64 modules = 0;
    u64 chr_data = 0;
    s32 hp = 0;
    if (!SafeReadAt(local_player, 0x3B0u, modules) || modules < 0x10000ull ||
        !SafeReadAt(modules, 0x20u, chr_data) || chr_data < 0x10000ull ||
        !SafeReadAt(chr_data, 0xF8u, hp)) {
        return false;
    }
    return hp > 0;
}

bool QueryEventFlag(u64 base, s32 flag_id) noexcept {
    auto fn = reinterpret_cast<IsEventFlagFn>(base + Vma::IsEventFlag);
    return fn(nullptr, flag_id) != 0;
}

u32 QueryMoonPhaseBits(u64 base) noexcept {
    u64 efm = 0;
    if (!SafeRead(base + Vma::EventFlagManPtr, efm) || efm < 0x10000ull) {
        return 0u;
    }
    auto fn = reinterpret_cast<GetEventFlagRangeFn>(base + Vma::GetEventFlagRange);
    return fn(reinterpret_cast<void*>(efm), Vma::MoonPhaseFlagBase, 3);
}

bool IsLampUnlocked(u64 base, const LampEntry& lamp) noexcept {
    if (BbCheats::IsUnlockAllLampsRequested()) {
        return true;
    }
    return QueryEventFlag(base, lamp.unlock_flag);
}

bool HasAnyUnlockedLampInHeadstone(u64 base, std::uint8_t headstone) noexcept {
    for (const auto& lamp : kLamps) {
        if (lamp.headstone == headstone && IsLampUnlocked(base, lamp)) {
            return true;
        }
    }
    return false;
}

bool HasOwnedGoods(u64 base, s32 goods_id) noexcept {
    u64 game_data_man = 0;
    u64 pgd = 0;
    if (!SafeRead(base + Vma::GameDataManPtr, game_data_man) || game_data_man < 0x10000ull ||
        !SafeReadAt(game_data_man, Vma::PgdPtrOff, pgd) || pgd < 0x10000ull) {
        return false;
    }
    auto get_count = reinterpret_cast<EquipInvGetItemCountFn>(base + Vma::EquipInvGetItemCount);
    return get_count(reinterpret_cast<void*>(pgd + Vma::PgdInventoryDataOff),
                     Vma::CategoryGoodsBits, goods_id) > 0;
}

bool IsLevelUpUnlocked(u64 base) noexcept {
    if (QueryEventFlag(base, ProgFlag::DollAwakenedGlobal) ||
        QueryEventFlag(base, ProgFlag::DollAwakenedDream)) {
        return true;
    }
    u64 game_data_man = 0;
    u64 pgd = 0;
    s32 insight = 0;
    if (SafeRead(base + Vma::GameDataManPtr, game_data_man) && game_data_man >= 0x10000ull &&
        SafeReadAt(game_data_man, Vma::PgdPtrOff, pgd) && pgd >= 0x10000ull &&
        SafeReadAt(pgd, Vma::PgdInsightOff, insight)) {
        return insight >= 1;
    }
    return false;
}

const char* ModalMenuKindName(ModalMenuKind kind) noexcept {
    switch (kind) {
    case ModalMenuKind::LevelUp:       return "LevelUp";
    case ModalMenuKind::FortifyWeapon: return "FortifyWeapon";
    case ModalMenuKind::RepairWeapons: return "RepairWeapons";
    case ModalMenuKind::BloodGemEquip: return "BloodGemEquip";
    case ModalMenuKind::MemoryAltar:   return "MemoryAltar";
    case ModalMenuKind::ArcaneHaze:    return "ArcaneHaze";
    case ModalMenuKind::Storage:       return "Storage";
    default:                           return "None";
    }
}

u32 QueryActiveMenuMask(u64 base) noexcept {
    auto fn = reinterpret_cast<GetActiveMenuMaskFn>(base + Vma::GetActiveMenuMask);
    return fn();
}

bool OpenModalMenuDialog(u64 base, ModalMenuKind kind, MenuHandle& out_handle) noexcept {
    out_handle = {};
    if ((QueryActiveMenuMask(base) & Vma::ActiveMenuBlockMask) != 0u) {
        return false;
    }
    auto ready_fn = reinterpret_cast<IsMenuSystemReadyFn>(base + Vma::IsMenuSystemReady);
    if (!ready_fn()) {
        return false;
    }
    GuestStdFunction fn1{};
    GuestStdFunction fn2{};
    switch (kind) {
    case ModalMenuKind::LevelUp:
        fn1.vtable = base + Vma::ModalFnPtrCreateVtbl;
        fn1.payload = base + Vma::FactoryLevelUp;
        fn1.active_ptr = &fn1;
        fn2.vtable = base + Vma::ModalFnPtrFallbackVtbl;
        fn2.payload = base + Vma::FallbackLevelUp;
        fn2.active_ptr = &fn2;
        break;
    case ModalMenuKind::FortifyWeapon:
        fn1.vtable = base + Vma::ModalFnPtrCreateVtbl;
        fn1.payload = base + Vma::FactoryFortifyWeapon;
        fn1.active_ptr = &fn1;
        fn2.vtable = base + Vma::ModalFnPtrFallbackVtbl;
        fn2.payload = base + Vma::FallbackFortifyWeapon;
        fn2.active_ptr = &fn2;
        break;
    case ModalMenuKind::RepairWeapons:
        fn1.vtable = base + Vma::ModalFnPtrCreateVtbl;
        fn1.payload = base + Vma::FactoryRepairWeapons;
        fn1.active_ptr = &fn1;
        fn2.vtable = base + Vma::ModalFnPtrFallbackVtbl;
        fn2.payload = base + Vma::FallbackRepairWeapons;
        fn2.active_ptr = &fn2;
        break;
    case ModalMenuKind::BloodGemEquip:
        fn1.vtable = base + Vma::ModalGemCreateVtbl;
        fn1.payload = 0u;
        fn1.active_ptr = &fn1;
        fn2.vtable = base + Vma::ModalGemFallbackVtbl;
        fn2.payload = 0u;
        fn2.active_ptr = &fn2;
        break;
    case ModalMenuKind::MemoryAltar:
        fn1.vtable = base + Vma::ModalGemCreateVtbl;
        fn1.payload = 1u;
        fn1.active_ptr = &fn1;
        fn2.vtable = base + Vma::ModalGemFallbackVtbl;
        fn2.payload = 1u;
        fn2.active_ptr = &fn2;
        break;
    case ModalMenuKind::ArcaneHaze:
        fn1.vtable = base + Vma::ModalFnPtrCreateVtbl;
        fn1.payload = base + Vma::FactoryArcaneHaze;
        fn1.active_ptr = &fn1;
        fn2.active_ptr = nullptr; // Exact CMD 1:87 parity (no fallback functor)
        break;
    case ModalMenuKind::Storage:
        fn1.vtable = base + Vma::ModalFnPtrCreateVtbl;
        fn1.payload = base + Vma::FactoryStorage;
        fn1.active_ptr = &fn1;
        fn2.vtable = base + Vma::ModalFnPtrFallbackVtbl;
        fn2.payload = base + Vma::FallbackStorage;
        fn2.active_ptr = &fn2;
        break;
    default:
        return false;
    }

    auto open_fn = reinterpret_cast<OpenModalMenuCommonFn>(base + Vma::OpenModalMenuCommon);
    open_fn(&out_handle, &fn1, &fn2);
    return out_handle.dlg_ptr != 0;
}

// ---- Native TalkList & Scaleform Menu Helpers ----

const void* ResolveGuestSsoStringPtr(u64 base, u64 sso_vma) noexcept {
    const u64 addr = base + sso_vma;
    u64 cap = 0;
    if (SafeReadAt(addr, 0x18u, cap) && cap >= 0x10u) {
        u64 heap_ptr = 0;
        if (SafeRead(addr, heap_ptr) && heap_ptr >= 0x10000ull) {
            return reinterpret_cast<const void*>(heap_ptr);
        }
    }
    return reinterpret_cast<const void*>(addr);
}

bool IsMenuHandleOpen(u64 base, const MenuHandle& h) noexcept {
    if (h.dlg_ptr == 0) {
        return false;
    }
    auto ready_fn = reinterpret_cast<IsMenuSystemReadyFn>(base + Vma::IsMenuSystemReady);
    if (!ready_fn()) {
        return false;
    }
    u64 menu_sys = 0;
    if (!SafeRead(base + Vma::MenuSystemPtr, menu_sys) || menu_sys < 0x10000ull) {
        return false;
    }
    u64 active_dlg = 0;
    if (!SafeReadAt(menu_sys, Vma::MenuSysActiveDlgOff, active_dlg) || active_dlg != h.dlg_ptr) {
        return false;
    }
    if (h.dlg_id != 0) {
        u64 active_id = 0;
        if (!SafeReadAt(menu_sys, Vma::MenuSysActiveIdOff, active_id) || active_id != h.dlg_id) {
            return false;
        }
    }
    return true;
}

bool ClearTalkList(u64 base) noexcept {
    u64 menu_man = 0;
    if (!SafeRead(base + Vma::MenuManPtr, menu_man) || menu_man < 0x10000ull) {
        return false;
    }
    // Reset selected result to -1 and TalkEntity ID to -1.
    const s32 neg1 = -1;
    SafeWriteAt(menu_man, Vma::MenuManTalkResultOff, neg1);
    SafeWriteAt(menu_man, Vma::MenuManTalkEntityOff, neg1);

    u64 vec = 0;
    if (SafeReadAt(menu_man, Vma::MenuManTalkListPtrOff, vec) && vec >= 0x10000ull) {
        u64 begin_ptr = 0;
        if (SafeReadAt(vec, 0x08u, begin_ptr)) {
            SafeWriteAt(vec, 0x10u, begin_ptr); // end = begin (exact CMD 1:20 clear without allocator churn)
        }
    }
    return true;
}

bool PushTalkListEntry(u64 base, s32 slot_id, s32 fmg30_id, s32 warp_tex_id) noexcept {
    u64 menu_man = 0;
    if (!SafeRead(base + Vma::MenuManPtr, menu_man) || menu_man < 0x10000ull) {
        return false;
    }
    TalkListEntry entry{};
    entry.fmg_id = fmg30_id;
    entry.slot_id = slot_id;
    entry.param_14 = 1000;
    entry.param_18 = 500;
    entry.sso_ptr_0 = ResolveGuestSsoStringPtr(base, Vma::TalkListSsoStr0);
    entry.sso_ptr_1 = ResolveGuestSsoStringPtr(base, Vma::TalkListSsoStr1);
    entry.sso_ptr_2 = ResolveGuestSsoStringPtr(base, Vma::TalkListSsoStr2);
    entry.warp_tex_id = warp_tex_id;

    auto push_fn = reinterpret_cast<TalkListPushEntryFn>(base + Vma::TalkListPushEntry);
    return push_fn(reinterpret_cast<void*>(menu_man + Vma::MenuManTalkListOff), &entry) != 0;
}

s32 ReadTalkListResult(u64 base) noexcept {
    u64 menu_man = 0;
    s32 result = -1;
    if (!SafeRead(base + Vma::MenuManPtr, menu_man) || menu_man < 0x10000ull ||
        !SafeReadAt(menu_man, Vma::MenuManTalkResultOff, result)) {
        return -1;
    }
    return result;
}

void FreeDlBasicString(DlBasicString& s) noexcept {
    if (s.capacity < 8u || !s.allocator || !s.storage.heap_ptr) {
        return;
    }
    u64 vtbl = 0;
    u64 free_addr = 0;
    if (SafeRead(reinterpret_cast<u64>(s.allocator), vtbl) && vtbl >= 0x10000ull &&
        SafeReadAt(vtbl, 0x70u, free_addr) && free_addr >= 0x10000ull) {
        auto free_fn = reinterpret_cast<AllocatorFreeFn>(free_addr);
        free_fn(s.allocator, s.storage.heap_ptr);
    }
    s.storage.heap_ptr = nullptr;
    s.capacity = 7u;
}

bool OpenCommandListDialog(u64 base, int row_count, MenuHandle& out_handle) noexcept {
    out_handle = {};
    if ((QueryActiveMenuMask(base) & Vma::ActiveMenuBlockMask) != 0u) {
        return false;
    }
    // Use virtual dynamically-sized BbLampList1..9.gfx synthesized in-memory from commandlist.gfx
    // by src/runtime_file.c + runtime_option_layout.c so the gothic frame expands/shrinks cleanly
    // to match the exact number of unlocked rows with full-screen dim and ZERO scrollbar.
    u64 menu_man = 0;
    u64 alloc_ptr = 0;
    if (row_count >= 1 && row_count <= 9 &&
        SafeRead(base + Vma::MenuManPtr, menu_man) && menu_man >= 0x10000ull &&
        SafeRead(base + Vma::DlDefaultAllocatorPtr, alloc_ptr) && alloc_ptr >= 0x10000ull) {
        static constexpr char16_t kLampListTags[9][12] = {
            u"BbLampList1", u"BbLampList2", u"BbLampList3",
            u"BbLampList4", u"BbLampList5", u"BbLampList6",
            u"BbLampList7", u"BbLampList8", u"BbLampList9",
        };
        DlBasicString empty_title{};
        empty_title.c_str_ptr = reinterpret_cast<const void*>(base + Vma::DlBasicStringEmptyPtr);
        empty_title.storage.inline_buf[0] = u'\0';
        empty_title.length = 0u;
        empty_title.capacity = 7u;
        empty_title.allocator = reinterpret_cast<void*>(alloc_ptr);
        empty_title.flag = 1u;

        auto open_internal =
            reinterpret_cast<OpenWarpMenuInternalFn>(base + Vma::OpenWarpMenuInternal);
        open_internal(&out_handle, reinterpret_cast<void*>(menu_man + Vma::MenuManTalkListOff),
                      &empty_title, kLampListTags[row_count - 1]);
        FreeDlBasicString(empty_title);
        if (out_handle.dlg_ptr != 0) {
            return true;
        }
    }
    auto open_fn = reinterpret_cast<OpenTalkListMenuFn>(base + Vma::OpenTalkListMenu);
    open_fn(&out_handle);
    return out_handle.dlg_ptr != 0;
}

bool OpenWarpMenuDialog(u64 base, MenuHandle& out_handle) noexcept {
    out_handle = {};
    if ((QueryActiveMenuMask(base) & Vma::ActiveMenuBlockMask) != 0u) {
        return false;
    }
    u64 menu_man = 0;
    if (!SafeRead(base + Vma::MenuManPtr, menu_man) || menu_man < 0x10000ull) {
        return false;
    }
    DlBasicString title{};
    auto load_str = reinterpret_cast<LoadLocalizedStringFn>(base + Vma::LoadLocalizedString);
    load_str(&title, Vma::WarpTitleFmgId, Vma::WarpTitleTextId);

    auto open_warp = reinterpret_cast<OpenWarpMenuInternalFn>(base + Vma::OpenWarpMenuInternal);
    open_warp(&out_handle, reinterpret_cast<void*>(menu_man + Vma::MenuManTalkListOff), &title,
              reinterpret_cast<const void*>(base + Vma::WarpMenuTagUtf16));
    FreeDlBasicString(title);
    return out_handle.dlg_ptr != 0;
}

void PlayPlayerAnimationForce(u64 base, s32 anim_id, s32 loop_bit = 0) noexcept {
    // Use ForcePlayAnimLoop (0x013CBFD0 = EMEVD 2003[18]) which bypasses ForcePlayAnimation's
    // forced-anim lock check (0x13CBF40), matching m21 EV 12100112's exact 101270 -> 101272 exit.
    auto fn = reinterpret_cast<ForcePlayAnimFn>(base + Vma::ForcePlayAnimLoop);
    fn(Vma::LocalPlayerEntityId, anim_id, 0, loop_bit);
}

float WrapAngleRad(float a) noexcept {
    constexpr float kPi = 3.14159265358979323846f;
    constexpr float kTwoPi = 6.28318530717958647692f;
    while (a > kPi) a -= kTwoPi;
    while (a <= -kPi) a += kTwoPi;
    return a;
}

s32 LampObjectEntityIdFromTrigger(s32 trig_flag) noexcept {
    // Verified across all 44 story/DLC lamps (common EV 7200) and all 9 Chalice lamps
    // (m29 EV 12907020): trig_flag = 70000100 + map_id*10000 + idx -> lamp ObjIns entity_id
    // = map_id*10000 + 1950 + idx.
    if (trig_flag < 70000100) {
        return -1;
    }
    return (trig_flag - 70000100) + 1950;
}

bool ReadObjWorldPos(u64 base, s32 entity_id, float out_pos[3]) noexcept {
    out_pos[0] = out_pos[1] = out_pos[2] = 0.0f;
    if (entity_id <= 0) {
        return false;
    }
    auto find_obj_fn = reinterpret_cast<FindObjByEntityIdFn>(base + Vma::FindObjByEntityId);
    const u64 obj = reinterpret_cast<u64>(find_obj_fn(entity_id));
    if (obj < 0x10000ull) {
        return false;
    }
    // ObjIns world position floats live at +0x24C (x), +0x25C (y), +0x26C (z)
    // (verified from RotateToFaceEntity 0x013E0E1F and 0x01314D78).
    return SafeReadAt(obj, 0x24Cu, out_pos[0]) && SafeReadAt(obj, 0x25Cu, out_pos[1]) &&
           SafeReadAt(obj, 0x26Cu, out_pos[2]) && std::isfinite(out_pos[0]) &&
           std::isfinite(out_pos[1]) && std::isfinite(out_pos[2]);
}

bool CaptureLocalPlayerPose(u64 base, s32 lamp_obj_eid = -1) noexcept {
    u64 world_chr_man = 0;
    u64 local_player = 0;
    u64 modules = 0;
    u64 phys_mod = 0;
    if (!SafeRead(base + Vma::WorldChrManPtr, world_chr_man) || world_chr_man < 0x10000ull ||
        !SafeReadAt(world_chr_man, 0x60u, local_player) || local_player < 0x10000ull ||
        !SafeReadAt(local_player, 0x3B0u, modules) || modules < 0x10000ull ||
        !SafeReadAt(modules, 0x68u, phys_mod) || phys_mod < 0x10000ull) {
        return false;
    }
    alignas(16) float pos[4]{};
    alignas(16) float rot[4]{};
    if (!SafeReadAt(phys_mod, 0x1E0u, pos) || !SafeReadAt(phys_mod, 0x1D0u, rot) ||
        !std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2])) {
        return false;
    }
    pos[3] = 1.0f;
    std::memcpy(g_start_pos, pos, sizeof(g_start_pos));
    std::memcpy(g_start_rot, rot, sizeof(g_start_rot));
    std::memcpy(g_saved_pos, pos, sizeof(g_saved_pos));
    std::memcpy(g_saved_rot, rot, sizeof(g_saved_rot));
    g_align_delta_yaw = 0.0f;
    g_align_has_lamp_target = false;
    g_pose_snapped_to_target = false;

    float lamp_pos[3]{};
    if (ReadObjWorldPos(base, lamp_obj_eid, lamp_pos)) {
        const float vx = pos[0] - lamp_pos[0];
        const float vz = pos[2] - lamp_pos[2];
        const float dist = std::hypot(vx, vz);
        if (dist > 0.05f && dist < 8.0f) {
            const float ux = vx / dist;
            const float uz = vz / dist;
            const float to_lamp_x = -ux;
            const float to_lamp_z = -uz;

            // Place the settled rest pose at exact fixed horizontal distance along the Hunter's
            // approach ray from the lamp, keeping the Hunter's ground height untouched.
            g_saved_pos[0] = lamp_pos[0] + ux * kLampRestDistanceMeters;
            g_saved_pos[1] = pos[1];
            g_saved_pos[2] = lamp_pos[2] + uz * kLampRestDistanceMeters;
            g_saved_pos[3] = 1.0f;

            // Exact Bloodborne character forward convention verified from hkRotation (0x00429B00),
            // ChrIns::GetWorldMatrix3x4 (0x018C1B50), and RotateToFaceEntity (0x013E0EB8):
            //   chr_forward(yaw) = (-sin(yaw), 0, -cos(yaw))
            // -> yaw to face (to_lamp_x, to_lamp_z) = atan2(-to_lamp_x, -to_lamp_z).
            const float target_yaw = std::atan2(-to_lamp_x, -to_lamp_z);
            g_align_delta_yaw = WrapAngleRad(target_yaw - rot[1]);
            g_saved_rot[1] = target_yaw;
            g_align_has_lamp_target = true;

            float m02 = 0.0f, m22 = 0.0f;
            u64 chr_ctrl = 0;
            if (SafeReadAt(local_player, 0x58u, chr_ctrl) && chr_ctrl >= 0x10000ull) {
                SafeReadAt(chr_ctrl, 0x98u, m02);
                SafeReadAt(chr_ctrl, 0xB8u, m22);
            }
            std::fprintf(stderr,
                         "[bb-lamp] Lamp align eid=%d dist=%.2f->%.2fm yaw=%.2f->%.2f (dyaw=%.2f, "
                         "cur_fwd=(%.2f,%.2f), to_lamp=(%.2f,%.2f))\n",
                         lamp_obj_eid, dist, kLampRestDistanceMeters, rot[1], target_yaw,
                         g_align_delta_yaw, -m02, -m22, to_lamp_x, to_lamp_z);
        }
    }

    g_saved_pose_valid = true;
    return true;
}

void WriteLocalPlayerPose(u64 base, const float pos[4], const float rot[4]) noexcept {
    u64 world_chr_man = 0;
    u64 local_player = 0;
    u64 modules = 0;
    u64 phys_mod = 0;
    if (!SafeRead(base + Vma::WorldChrManPtr, world_chr_man) || world_chr_man < 0x10000ull ||
        !SafeReadAt(world_chr_man, 0x60u, local_player) || local_player < 0x10000ull ||
        !SafeReadAt(local_player, 0x3B0u, modules) || modules < 0x10000ull ||
        !SafeReadAt(modules, 0x68u, phys_mod) || phys_mod < 0x10000ull) {
        return;
    }
    // Exact ChrIns::SetPosition (0x018C1820) + facing lock so 101270/101272 root motion causes
    // 0.000 m drift across repeated Rest/Leave cycles and the lamp prompt stays in exact reach.
    SafeWriteAt(phys_mod, 0x1D0u, *reinterpret_cast<const float (*)[4]>(rot));
    SafeWriteAt(phys_mod, 0x1E0u, *reinterpret_cast<const float (*)[4]>(pos));
    SafeWriteAt(phys_mod, 0x1F0u, *reinterpret_cast<const float (*)[4]>(pos));
    const std::uint16_t warp_flags = 0x0101u;
    const u8 one = 1u;
    const u8 zero = 0u;
    SafeWriteAt(phys_mod, 0x210u, warp_flags);
    SafeWriteAt(phys_mod, 0x32Au, one);
    u64 holder = 0;
    u64 proxy = 0;
    if (SafeReadAt(phys_mod, 0x218u, holder) && holder >= 0x10000ull &&
        SafeReadAt(holder, 0x38u, proxy) && proxy >= 0x10000ull) {
        SafeWriteAt(proxy, 0x70u, *reinterpret_cast<const float (*)[4]>(pos));
    }
    SafeWriteAt(phys_mod, 0x211u, zero);
}

void PinLocalPlayerPose(u64 base) noexcept {
    if (!g_saved_pose_valid && !CaptureLocalPlayerPose(base)) {
        return;
    }
    // While visible during SeamlessFadeOut — and during the first ~60 ms of SeamlessHoldBlack
    // before fully-opaque black has reached the swapchain — hold the starting ground position
    // (zero foot-sliding) while smoothly rotating yaw toward the lamp over kLampAlignMs.
    // Only after g_pose_snapped_to_target is set behind full black do we move to the exact fixed
    // rest distance (kLampRestDistanceMeters), holding it locked through fade-in, menu, warp, and stand-up.
    if (!g_pose_snapped_to_target && g_align_has_lamp_target) {
        float t = 1.0f;
        if (g_phase == Phase::SeamlessFadeOut) {
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        Clock::now() - g_phase_start)
                                        .count();
            t = SmoothCosine01(static_cast<double>(elapsed_ms) / kLampAlignMs);
        }
        alignas(16) float cur_rot[4]{};
        std::memcpy(cur_rot, g_start_rot, sizeof(cur_rot));
        cur_rot[1] = WrapAngleRad(g_start_rot[1] + g_align_delta_yaw * t);
        WriteLocalPlayerPose(base, g_start_pos, cur_rot);
        return;
    }
    WriteLocalPlayerPose(base, g_saved_pos, g_saved_rot);
}

void ApplyLocalPlayerRestLock(u64 base) noexcept {
    u64 world_chr_man = 0;
    u64 local_player = 0;
    u64 modules = 0;
    if (!SafeRead(base + Vma::WorldChrManPtr, world_chr_man) || world_chr_man < 0x10000ull ||
        !SafeReadAt(world_chr_man, 0x60u, local_player) || local_player < 0x10000ull ||
        !SafeReadAt(local_player, 0x3B0u, modules) || modules < 0x10000ull) {
        return;
    }
    // 1. Grant instant full invulnerability (NoDead|NoDamage|NoHit) & suppress ground movement
    //    and weapon attacks (NoMove|NoAttack) via ChrDataModule (+0x200). Track only bits we set
    //    in g_lamp_owned_chr_flags so pre-existing user cheat flags (e.g. God Mode) are preserved.
    u64 chr_data = 0;
    std::uint16_t flags = 0;
    if (SafeReadAt(modules, 0x20u, chr_data) && chr_data >= 0x10000ull &&
        SafeReadAt(chr_data, 0x200u, flags)) {
        const std::uint16_t missing = static_cast<std::uint16_t>(kLampPlayerLockMask & ~flags);
        if (missing != 0u) {
            const std::uint16_t locked = static_cast<std::uint16_t>(flags | missing);
            if (SafeWriteAt(chr_data, 0x200u, locked)) {
                g_lamp_owned_chr_flags = static_cast<std::uint16_t>(g_lamp_owned_chr_flags | missing);
            }
        }
        g_player_locked = true;
    }
    // 2. Smoothly turn toward the lamp (fade-out) and pin exact rest pose (fade-in -> stand-up).
    PinLocalPlayerPose(base);
}

void ReleaseLocalPlayerRestLock(u64 base) noexcept {
    if (g_player_locked && g_lamp_owned_chr_flags != 0u && base != 0) {
        u64 world_chr_man = 0;
        u64 local_player = 0;
        u64 modules = 0;
        u64 chr_data = 0;
        std::uint16_t flags = 0;
        if (SafeRead(base + Vma::WorldChrManPtr, world_chr_man) && world_chr_man >= 0x10000ull &&
            SafeReadAt(world_chr_man, 0x60u, local_player) && local_player >= 0x10000ull &&
            SafeReadAt(local_player, 0x3B0u, modules) && modules >= 0x10000ull &&
            SafeReadAt(modules, 0x20u, chr_data) && chr_data >= 0x10000ull &&
            SafeReadAt(chr_data, 0x200u, flags)) {
            const std::uint16_t unlocked = static_cast<std::uint16_t>(flags & ~g_lamp_owned_chr_flags);
            SafeWriteAt(chr_data, 0x200u, unlocked);
        }
    }
    g_lamp_owned_chr_flags = 0u;
    g_player_locked = false;
    g_saved_pose_valid = false;
    g_align_has_lamp_target = false;
    g_pose_snapped_to_target = false;
}

void UpdateConcurrentFadeIn() noexcept {
    if (!g_fade_in_active) {
        return;
    }
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                Clock::now() - g_fade_in_start)
                                .count();
    if (elapsed_ms >= static_cast<long long>(kFadeInMs)) {
        g_fade_alpha.store(0.0f, std::memory_order_release);
        g_fade_in_active = false;
        return;
    }
    const float alpha = 1.0f - SmoothCosine01(static_cast<double>(elapsed_ms) / kFadeInMs);
    g_fade_alpha.store(alpha, std::memory_order_release);
}

void ForceResetLocalPlayerToIdle(u64 base) noexcept {
    u64 world_chr_man = 0;
    u64 local_player = 0;
    if (SafeRead(base + Vma::WorldChrManPtr, world_chr_man) && world_chr_man >= 0x10000ull &&
        SafeReadAt(world_chr_man, 0x60u, local_player) && local_player >= 0x10000ull) {
        u64 modules = 0;
        u64 action_req = 0;
        if (SafeReadAt(local_player, 0x3B0u, modules) && modules >= 0x10000ull &&
            SafeReadAt(modules, 0x58u, action_req) && action_req >= 0x10000ull) {
            const s32 neg1 = -1;
            SafeWriteAt(action_req, 0x20u, neg1);
        }
        u64 chr_sub20 = 0;
        if (SafeReadAt(local_player, 0x20u, chr_sub20) && chr_sub20 >= 0x10000ull) {
            const s32 neg1 = -1;
            SafeWriteAt(chr_sub20, 0x04u, neg1);
        }
    }
    auto reset_anim = reinterpret_cast<ChrResetAnimFn>(base + Vma::ChrResetAnimation);
    reset_anim(nullptr, Vma::LocalPlayerEntityId);
}

void TransitionTo(Phase next) noexcept {
    g_phase = next;
    g_phase_start = Clock::now();
    g_menu_seen_open = false;
    g_hold_actions_done = false;
    const bool active_tick = (next != Phase::Idle);
    const bool session_open = (next != Phase::Idle && next != Phase::StandUpUnlock);
    if (!session_open) {
        g_pending_fade_in = false;
        g_fade_in_active = false;
        g_fade_alpha.store(0.0f, std::memory_order_release);
    }
    g_session_active.store(session_open, std::memory_order_release);
    g_needs_tick.store(active_tick, std::memory_order_release);
}

void AbortToIdle(u64 base, bool stand_up) noexcept {
    RestoreProtectedBossNpcParams();
    RestorePaintDecalDrainRate(base);
    g_pending_fade_in = false;
    g_fade_in_active = false;
    g_fade_alpha.store(0.0f, std::memory_order_release);
    const bool should_stand_up =
        stand_up && g_kneeling_started && base != 0 && !IsLoading(base) && HasLiveLocalPlayer(base);
    if (base != 0) {
        ClearTalkList(base);
    }
    g_active_lamp = nullptr;
    g_active_return_point_id = -1;
    g_active_dream_dest = kDreamDefaultBonfireId;
    g_selected_headstone = 0;
    g_kneeling_started = false;
    g_hold_actions_done = false;
    g_menu_handle = {};
    g_menu_seen_open = false;
    if (should_stand_up) {
        // Keep exact pose & movement lock during 101272 stand-up so lowering-hand root motion
        // cannot push the Hunter backward away from the lamp; lock releases cleanly at unlock end.
        PlayPlayerAnimationForce(base, AnimId::RestKneelStandUp, 0);
        TransitionTo(Phase::StandUpUnlock);
        return;
    }
    ReleaseLocalPlayerRestLock(base);
    TransitionTo(Phase::Idle);
}

void ExecuteWarpToReturnPoint(u64 base, s32 return_point_id) noexcept {
    float pos[3]{};
    ReadLocalPlayerPos(base, pos);
    std::fprintf(stderr, "[bb-lamp] Warping via ReturnPoint %d (from map=0x%08x pos=(%.1f, %.1f, %.1f))\n",
                 return_point_id, ReadCurrentPackedMap(base), pos[0], pos[1], pos[2]);
    g_pending_fade_in = false;
    g_fade_in_active = false;
    RestoreProtectedBossNpcParams();
    RestorePaintDecalDrainRate(base);
    ReleaseLocalPlayerRestLock(base);
    ClearTalkList(base);
    g_kneeling_started = false;
    g_menu_handle = {};
    TransitionTo(Phase::Idle);
    RequestRecoverAndRefill(base);
    auto warp_fn = reinterpret_cast<WarpByReturnPointFn>(base + Vma::WarpByReturnPoint);
    warp_fn(return_point_id);
}

// ---- Guest Hook 1: GenericDialog::Open (0x016BEBF0) ----
// Auto-confirms the redundant lit-lamp YES/NO popup (text_id == 10010713) so resting at
// an already-lit lamp takes a single button press.

void BB_GAME_ABI OnOpenGenericDialog(u64, const Core::GuestRegisterSnapshot* regs) {
    if (!regs || !BbSettings::Get().lamp_bonfire_mode.load(std::memory_order_relaxed)) [[likely]] {
        return;
    }
    if (g_phase != Phase::Idle || IsOnlineBlocked()) {
        return;
    }
    const u64 dlg_data = regs->rdi;
    if (dlg_data < 0x10000ull) {
        return;
    }
    s32 text_id = 0;
    if (!SafeReadAt(dlg_data, Vma::GenericDlgTextIdOff, text_id) ||
        text_id != Fmg30::ReturnToDreamConfirm) [[likely]] {
        return;
    }
    const u64 base = g_image_base.load(std::memory_order_acquire);
    if (base == 0 || IsLoading(base)) {
        return;
    }
    const u32 packed_map = ReadCurrentPackedMap(base);
    if (packed_map == 0u || packed_map == Vma::PackedMapHuntersDream) {
        return;
    }

    // Clear pending flag and latch F22 result = 1 (YES), then skip opening the popup.
    const u8 zero = 0u;
    const s32 yes_result = 1;
    SafeWriteAt(dlg_data, Vma::GenericDlgOpenFlagOff, zero);
    SafeWriteAt(dlg_data, Vma::GenericDlgResultOff, yes_result);
    g_skip_open_generic_dialog = 1u;
}

// ---- Guest Hook 2: EventFlagMan::SetEventFlag (0x013CFCC0) ----

void BB_GAME_ABI OnSetEventFlag(u64, const Core::GuestRegisterSnapshot* regs) {
    if (!regs || !BbSettings::Get().lamp_bonfire_mode.load(std::memory_order_relaxed)) [[likely]] {
        return;
    }
    const u8 val = static_cast<u8>(regs->rdx & 0xFFu);
    if (val == 0u) [[likely]] {
        return;
    }
    const s32 flag_id = static_cast<s32>(regs->rsi);
    if (!IsAnyLitLampTriggerFlag(flag_id)) [[likely]] {
        return;
    }
    if (g_phase != Phase::Idle || IsOnlineBlocked()) {
        return;
    }
    const u64 base = g_image_base.load(std::memory_order_acquire);
    if (base == 0 || IsLoading(base)) {
        return;
    }
    const u32 packed_map = ReadCurrentPackedMap(base);
    if (packed_map == 0u || packed_map == Vma::PackedMapHuntersDream) {
        return;
    }

    const LampEntry* lamp = FindLampByTriggerFlag(flag_id);
    const bool is_chalice = (lamp == nullptr && IsChaliceLampTriggerFlag(flag_id));
    if (!lamp && !is_chalice) {
        return;
    }
    const s32 return_point_id = lamp ? lamp->bonfire_id : ChaliceReturnPointIdFromTrigger(flag_id);

    // Intercept the lit-lamp trigger so common EV 7200 does not warp directly to Hunter's Dream.
    // Start seamless Lies-of-P-style rest (smooth fade -> kneel + live recover/refill -> fade in)
    // with zero loading screen and uninterrupted ambient audio.
    // Match m29 EV 12907020 lines [07]..[28]: in Chalice Dungeons, flags 9020..9026 identify which
    // of the 7 Hunter's Dream Chalice Altars (2102954..2102960) the Hunter entered from.
    s32 dream_dest = lamp ? lamp->dream_dest : kDreamDefaultBonfireId;
    if (is_chalice) {
        dream_dest = 2102954;
        for (s32 altar = 0; altar < 7; ++altar) {
            if (QueryEventFlag(base, 9020 + altar)) {
                dream_dest = 2102954 + altar;
                break;
            }
        }
    }
    const s32 lamp_obj_eid = LampObjectEntityIdFromTrigger(flag_id);
    g_skip_set_event_flag = 1u;
    g_active_lamp = lamp;
    g_active_lamp_obj_eid = lamp_obj_eid;
    g_active_return_point_id = return_point_id;
    g_active_dream_dest = dream_dest;
    g_pending_warp_dest = -1;
    g_warp_anim_started = false;
    g_warp_sfx_fired = false;
    g_kneeling_started = false;
    g_pending_fade_in = false;
    g_fade_in_active = false;
    g_saved_pose_valid = false;
    CaptureLocalPlayerPose(base, lamp_obj_eid);
    g_menu_handle = {};
    TransitionTo(Phase::SeamlessFadeOut);
    // Grant frame-0 full invulnerability (NoDead|NoDamage|NoHit|NoMove|NoAttack) the instant Rest
    // is pressed so no incoming hit or DoT tick can kill, hurt, or stagger the Hunter during the
    // 1.1s fade-out; defer HP/Stamina/status/vials restoration until the screen is 100% black inside
    // Phase::SeamlessHoldBlack -> ExecuteSeamlessAreaReset -> ExecuteLiveRecoverAndRefill.
    ApplyLocalPlayerRestLock(base);

    float pos[3]{};
    ReadLocalPlayerPos(base, pos);
    std::fprintf(stderr,
                 "[bb-lamp] Seamless rest started trig_flag=%d (return_point=%d, chalice=%d, map=0x%08x, pos=(%.1f, %.1f, %.1f))\n",
                 flag_id, return_point_id, is_chalice ? 1 : 0, packed_map, pos[0], pos[1], pos[2]);
}

// ---- Guest Hook 3: EventMan::PushSpEffectAttackHit (0x013D5310) ----
// Thread-safe zero-global-state guard: when hp_delta >= 0 (SpEffect heal such as bonfire reset
// SpEffect 110, NOT poison/frenzy/bleed where hp_delta < 0), clear rsi (victim ChrIns*) to 0 so
// 0x013D5338 (`test r14, r14; je 0x13d538a`) takes its native null-victim early return without
// recording a bogus player attack hit on friendly NPCs (refs #71).
void BB_GAME_ABI OnPushSpEffectAttackHit(u64, const Core::GuestRegisterSnapshot* regs) {
    if (!regs) {
        return;
    }
    const s32 hp_delta = static_cast<s32>(regs->rdx & 0xFFFFFFFFu);
    if (ShouldSuppressSpEffectAttackHit(hp_delta)) {
        const_cast<Core::GuestRegisterSnapshot*>(regs)->rsi = 0u;
    }
}

} // namespace

// ---- Public Runtime API ----

void PatchImage(unsigned char* image, std::uint64_t size) {
    g_image_base.store(reinterpret_cast<u64>(image), std::memory_order_release);
    g_image_size.store(size, std::memory_order_release);
    bool flag_hook_ok = false;
    bool dlg_hook_ok = false;
    bool sp_heal_hook_ok = false;
    if (image && Vma::SetEventFlag + kPrologueSetEventFlag.size() <= size &&
        std::memcmp(image + Vma::SetEventFlag, kPrologueSetEventFlag.data(),
                    kPrologueSetEventFlag.size()) == 0) {
        flag_hook_ok = Core::InstallGuestCodeHook(
            image + Vma::SetEventFlag,
            std::span<const u8>(kPrologueSetEventFlag.data(), kPrologueSetEventFlag.size()),
            Vma::SetEventFlag, &OnSetEventFlag, &g_skip_set_event_flag);
    }
    if (image && Vma::OpenGenericDialog + kPrologueOpenGenericDialog.size() <= size &&
        std::memcmp(image + Vma::OpenGenericDialog, kPrologueOpenGenericDialog.data(),
                    kPrologueOpenGenericDialog.size()) == 0) {
        dlg_hook_ok = Core::InstallGuestCodeHook(
            image + Vma::OpenGenericDialog,
            std::span<const u8>(kPrologueOpenGenericDialog.data(), kPrologueOpenGenericDialog.size()),
            Vma::OpenGenericDialog, &OnOpenGenericDialog, &g_skip_open_generic_dialog);
    }
    if (image && Vma::PushSpEffectAttackHit + kProloguePushSpEffectAttackHit.size() <= size &&
        std::memcmp(image + Vma::PushSpEffectAttackHit, kProloguePushSpEffectAttackHit.data(),
                    kProloguePushSpEffectAttackHit.size()) == 0) {
        sp_heal_hook_ok = Core::InstallGuestCodeHook(
            image + Vma::PushSpEffectAttackHit,
            std::span<const u8>(kProloguePushSpEffectAttackHit.data(),
                                kProloguePushSpEffectAttackHit.size()),
            Vma::PushSpEffectAttackHit, &OnPushSpEffectAttackHit);
    }
    g_hook_ready.store(flag_hook_ok, std::memory_order_release);
    std::fprintf(stderr,
                 "[bb-lamp] 1.09 Rest-at-Lamps hooks: SetEventFlag=%s, AutoConfirm=%s, SpEffectHealGuard=%s (mode=%s)\n",
                 flag_hook_ok ? "ok" : "MISMATCH",
                 dlg_hook_ok ? "ok" : "MISMATCH",
                 sp_heal_hook_ok ? "ok" : "MISMATCH",
                 BbSettings::Get().lamp_bonfire_mode.load(std::memory_order_relaxed) ? "on" : "off");
}

bool NeedsTick() noexcept {
    return g_needs_tick.load(std::memory_order_relaxed);
}

bool IsSessionActive() noexcept {
    return g_session_active.load(std::memory_order_relaxed);
}

void AbortSessionForExternalWarp() noexcept {
    if (g_phase == Phase::Idle) {
        return;
    }
    const u64 base = g_image_base.load(std::memory_order_acquire);
    AbortToIdle(base, false);
}

float GetFadeAlpha() noexcept {
    return g_fade_alpha.load(std::memory_order_relaxed);
}

const char16_t* OverrideLampPromptText(std::uint32_t text_id, const char16_t* original_text,
                                       bool is_russian) noexcept {
    if (!BbSettings::Get().lamp_bonfire_mode.load(std::memory_order_relaxed)) [[likely]] {
        return nullptr;
    }
    // 1. Pre-lookup synthetic IDs for port-added Lamp Command List entries.
    if (!original_text) {
        if (text_id == static_cast<u32>(Fmg30::CustomBack)) {
            return is_russian ? u"Назад" : u"Back";
        }
        return nullptr;
    }

    // 2. Post-lookup relabel of world interact prompt on already-lit lamps.
    if (text_id != static_cast<u32>(Fmg30::ReturnToHuntersDream) &&
        text_id != static_cast<u32>(Fmg30::ReturnToDreamConfirm)) [[likely]] {
        return nullptr;
    }
    // Inside our Lamp Command List menu, preserve the authentic "Return to the Hunter's Dream" label.
    if (g_session_active.load(std::memory_order_relaxed) || IsOnlineBlocked()) {
        return nullptr;
    }
    const u64 base = g_image_base.load(std::memory_order_acquire);
    if (base == 0 || ReadCurrentPackedMap(base) == Vma::PackedMapHuntersDream) {
        return nullptr;
    }
    bool ru = is_russian;
    if (!ru) {
        for (const char16_t* c = original_text; *c; ++c) {
            if (*c >= 0x0400 && *c < 0x0500) {
                ru = true;
                break;
            }
        }
    }
    if (text_id == static_cast<u32>(Fmg30::ReturnToDreamConfirm)) {
        return ru ? u"Отдохнуть у фонаря?" : u"Rest at lamp?";
    }
    return ru ? u"Отдохнуть у фонаря" : u"Rest at lamp";
}

void TickOnGameThread() noexcept {
    if (g_phase == Phase::Idle) {
        g_needs_tick.store(false, std::memory_order_relaxed);
        return;
    }
    const u64 base = g_image_base.load(std::memory_order_acquire);
    if (base == 0 || !g_hook_ready.load(std::memory_order_acquire) ||
        !BbSettings::Get().lamp_bonfire_mode.load(std::memory_order_relaxed) ||
        IsOnlineBlocked()) {
        AbortToIdle(base, true);
        return;
    }

    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                Clock::now() - g_phase_start)
                                .count();

    // Keep movement, turning & exact position locked throughout the active rest session AND
    // stand-up animation (eliminating 101270/101272 root-motion drift), and advance fade-in.
    ApplyLocalPlayerRestLock(base);
    if (g_phase != Phase::StandUpUnlock) {
        UpdateConcurrentFadeIn();
    }

    switch (g_phase) {
    case Phase::Idle:
        return;

    case Phase::SeamlessFadeOut: {
        if (IsLoading(base) || !HasLiveLocalPlayer(base)) {
            AbortToIdle(base, false);
            return;
        }
        // Start rest animation (101270) at t=0 simultaneously with the 0.8s smooth fade-out.
        if (!g_kneeling_started) {
            PlayPlayerAnimationForce(base, AnimId::RestKneelLoopStart, 0);
            g_kneeling_started = true;
        }
        const float alpha = SmoothCosine01(static_cast<double>(elapsed_ms) / kFadeOutMs);
        g_fade_alpha.store(alpha, std::memory_order_release);
        if (elapsed_ms >= static_cast<long long>(kFadeOutMs)) {
            g_fade_alpha.store(1.0f, std::memory_order_release);
            TransitionTo(Phase::SeamlessHoldBlack);
        }
        return;
    }

    case Phase::SeamlessHoldBlack: {
        if (IsLoading(base) || !HasLiveLocalPlayer(base)) {
            AbortToIdle(base, false);
            return;
        }
        g_fade_alpha.store(1.0f, std::memory_order_release);
        // Wait until at least ~3 fully-opaque black frames have been presented before snapping
        // the Hunter to the fixed rest distance and resetting the area; then hold the rest of
        // kHoldBlackMs so Bloodborne's follow-camera spring finishes settling behind full black.
        if (!g_hold_actions_done && elapsed_ms >= static_cast<long long>(kHoldBlackSnapMs)) {
            g_hold_actions_done = true;
            g_pose_snapped_to_target = true;
            PinLocalPlayerPose(base);
            ExecuteSeamlessAreaReset(base);
            // Snap cleanly into the settled holding-hand loop (101271) behind the black screen
            // so the raising-hand intro is 100% finished before fade-in begins.
            PlayPlayerAnimationForce(base, AnimId::RestKneelLoopHold, 1);
            g_kneeling_started = true;
        }
        // Wait for Bloodborne's native 5-stage bonfire reset (WorldChrMan +0xA6C: 1->3->4->5->0)
        // to complete (~3 frames / ~50 ms) behind the black screen before fading in.
        if (g_hold_actions_done && g_reset_report.native_pending && !g_reset_report.native_done) {
            const s32 state = ReadNativeBonfireResetState(base);
            if (state == 0 || elapsed_ms >= 2500) {
                RestoreProtectedBossNpcParams();
                const int kept_disabled = RestorePreRestDisabledEnemies(base);
                const auto reset_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                          Clock::now() - g_reset_report.started)
                                          .count();
                g_reset_report.native_done = true;
                std::fprintf(stderr,
                             "[bb-lamp] Native bonfire reset done in %lld ms (state=%d): "
                             "destructibles=%d, traps=%d, decal_blocks=%d, hunter_blood=%d (paint=%d), "
                             "emevd_boss_eids=%d, boss_protected=%d, chalice_unskipped=%d, kept_disabled=%d\n",
                             static_cast<long long>(reset_ms), state,
                             g_reset_report.destructibles, g_reset_report.traps,
                             g_reset_report.decal_blocks, g_reset_report.hunter_blood ? 1 : 0,
                             g_reset_report.paint_targets, g_reset_report.emevd_boss_eids,
                             g_reset_report.boss_protected, g_reset_report.chalice_unskipped,
                             kept_disabled);
            }
        }
        if (g_hold_actions_done && elapsed_ms >= static_cast<long long>(kHoldBlackMs) &&
            (!g_reset_report.native_pending || g_reset_report.native_done)) {
            RestorePaintDecalDrainRate(base);
            g_pending_fade_in = true;
            TransitionTo(Phase::OpenMainMenu);
        }
        return;
    }

    case Phase::OpenMainMenu: {
        if (IsLoading(base) || !HasLiveLocalPlayer(base)) {
            AbortToIdle(base, false);
            return;
        }
        if ((QueryActiveMenuMask(base) & Vma::ActiveMenuBlockMask) != 0u) {
            if (elapsed_ms > 3000) {
                AbortToIdle(base, true);
            }
            return;
        }
        if (!g_kneeling_started) {
            PlayPlayerAnimationForce(base, AnimId::RestKneelLoopHold, 1);
            g_kneeling_started = true;
        }
        ClearTalkList(base);
        int rows = 0;
        PushTalkListEntry(base, MainSlot::Travel, Fmg30::AwakeningHeadstone, 0);
        ++rows;
        if (IsLevelUpUnlocked(base)) {
            PushTalkListEntry(base, MainSlot::LevelUp, Fmg30::ChannelBloodEchoes, 0);
            ++rows;
        }
        PushTalkListEntry(base, MainSlot::Workshop, Fmg30::Workshop, 0);
        ++rows;
        if (HasOwnedGoods(base, GoodsId::RuneWorkshopTool)) {
            PushTalkListEntry(base, MainSlot::MemoryAltar, Fmg30::MemoryAltar, 0);
            ++rows;
        }
        PushTalkListEntry(base, MainSlot::Storage, Fmg30::Storage, 0);
        ++rows;
        PushTalkListEntry(base, MainSlot::ReturnToDream, Fmg30::ReturnToHuntersDream, 0);
        ++rows;
        PushTalkListEntry(base, MainSlot::Leave, Fmg30::Leave, 0);
        ++rows;

        if (!OpenCommandListDialog(base, rows, g_menu_handle)) {
            std::fprintf(stderr, "[bb-lamp] OpenCommandListDialog(main, rows=%d) failed\n", rows);
            AbortToIdle(base, true);
            return;
        }
        // Start the 0.75s fade-in simultaneously with the newly opened commandlist.gfx menu so
        // world, settled Hunter pose, native dark backdrop, and Scaleform menu reveal together.
        if (g_pending_fade_in) {
            g_pending_fade_in = false;
            g_fade_in_active = true;
            g_fade_in_start = Clock::now();
            g_fade_alpha.store(1.0f, std::memory_order_release);
        }
        std::fprintf(stderr, "[bb-lamp] Main lamp menu opened (dlg=0x%llx, id=0x%llx)\n",
                     static_cast<unsigned long long>(g_menu_handle.dlg_ptr),
                     static_cast<unsigned long long>(g_menu_handle.dlg_id));
        TransitionTo(Phase::WaitMainMenu);
        return;
    }

    case Phase::WaitMainMenu: {
        if (IsLoading(base) || !HasLiveLocalPlayer(base)) {
            AbortToIdle(base, false);
            return;
        }
        const bool open = IsMenuHandleOpen(base, g_menu_handle);
        if (open) {
            g_menu_seen_open = true;
            return;
        }
        if (!g_menu_seen_open) {
            if (elapsed_ms > 1500) {
                std::fprintf(stderr, "[bb-lamp] Main menu handle never became active — aborting\n");
                AbortToIdle(base, true);
            }
            return;
        }
        const s32 choice = ReadTalkListResult(base);
        std::fprintf(stderr, "[bb-lamp] Main menu closed -> slot=%d\n", choice);
        if (choice == MainSlot::Travel) {
            TransitionTo(Phase::OpenHeadstoneMenu);
        } else if (choice == MainSlot::LevelUp) {
            g_pending_modal_kind = ModalMenuKind::LevelUp;
            g_modal_return_phase = Phase::OpenMainMenu;
            TransitionTo(Phase::OpenModalMenu);
        } else if (choice == MainSlot::Workshop) {
            TransitionTo(Phase::OpenWorkshopMenu);
        } else if (choice == MainSlot::MemoryAltar) {
            g_pending_modal_kind = ModalMenuKind::MemoryAltar;
            g_modal_return_phase = Phase::OpenMainMenu;
            TransitionTo(Phase::OpenModalMenu);
        } else if (choice == MainSlot::Storage) {
            g_pending_modal_kind = ModalMenuKind::Storage;
            g_modal_return_phase = Phase::OpenMainMenu;
            TransitionTo(Phase::OpenModalMenu);
        } else if (choice == MainSlot::ReturnToDream) {
            const bool first_visit = QueryEventFlag(base, ProgFlag::FirstDreamVisit);
            g_pending_warp_dest = first_visit ? kDreamFirstVisitBonfireId : g_active_dream_dest;
            g_warp_anim_started = false;
            g_warp_sfx_fired = false;
            TransitionTo(Phase::WarpDeparture);
        } else {
            AbortToIdle(base, true);
        }
        return;
    }

    case Phase::OpenWorkshopMenu: {
        if (IsLoading(base) || !HasLiveLocalPlayer(base)) {
            AbortToIdle(base, false);
            return;
        }
        if ((QueryActiveMenuMask(base) & Vma::ActiveMenuBlockMask) != 0u) {
            if (elapsed_ms > 2000) {
                AbortToIdle(base, true);
            }
            return;
        }
        ClearTalkList(base);
        int rows = 0;
        PushTalkListEntry(base, WorkshopSlot::Fortify, Fmg30::FortifyWeapon, 0);
        ++rows;
        PushTalkListEntry(base, WorkshopSlot::Repair, Fmg30::RepairWeapons, 0);
        ++rows;
        if (HasOwnedGoods(base, GoodsId::BloodGemWorkshopTool)) {
            PushTalkListEntry(base, WorkshopSlot::BloodGem, Fmg30::BloodGemFortification, 0);
            ++rows;
        }
        if (HasOwnedGoods(base, GoodsId::WorkshopHazeExtractor)) {
            PushTalkListEntry(base, WorkshopSlot::ArcaneHaze, Fmg30::ArcaneHaze, 0);
            ++rows;
        }
        PushTalkListEntry(base, WorkshopSlot::Back, Fmg30::CustomBack, 0);
        ++rows;
        if (!OpenCommandListDialog(base, rows, g_menu_handle)) {
            std::fprintf(stderr, "[bb-lamp] OpenCommandListDialog(workshop, rows=%d) failed\n", rows);
            TransitionTo(Phase::OpenMainMenu);
            return;
        }
        TransitionTo(Phase::WaitWorkshopMenu);
        return;
    }

    case Phase::WaitWorkshopMenu: {
        if (IsLoading(base) || !HasLiveLocalPlayer(base)) {
            AbortToIdle(base, false);
            return;
        }
        const bool open = IsMenuHandleOpen(base, g_menu_handle);
        if (open) {
            g_menu_seen_open = true;
            return;
        }
        if (!g_menu_seen_open) {
            if (elapsed_ms > 1500) {
                TransitionTo(Phase::OpenMainMenu);
            }
            return;
        }
        const s32 choice = ReadTalkListResult(base);
        std::fprintf(stderr, "[bb-lamp] Workshop menu closed -> slot=%d\n", choice);
        ModalMenuKind modal = ModalMenuKind::None;
        switch (choice) {
        case WorkshopSlot::Fortify:     modal = ModalMenuKind::FortifyWeapon; break;
        case WorkshopSlot::Repair:      modal = ModalMenuKind::RepairWeapons; break;
        case WorkshopSlot::BloodGem:    modal = ModalMenuKind::BloodGemEquip; break;
        case WorkshopSlot::ArcaneHaze:  modal = ModalMenuKind::ArcaneHaze; break;
        default: break;
        }
        if (modal != ModalMenuKind::None) {
            g_pending_modal_kind = modal;
            g_modal_return_phase = Phase::OpenWorkshopMenu;
            TransitionTo(Phase::OpenModalMenu);
        } else {
            TransitionTo(Phase::OpenMainMenu);
        }
        return;
    }

    case Phase::OpenModalMenu: {
        if (IsLoading(base) || !HasLiveLocalPlayer(base)) {
            AbortToIdle(base, false);
            return;
        }
        if ((QueryActiveMenuMask(base) & Vma::ActiveMenuBlockMask) != 0u) {
            if (elapsed_ms > 2000) {
                TransitionTo(g_modal_return_phase);
            }
            return;
        }
        if (!OpenModalMenuDialog(base, g_pending_modal_kind, g_menu_handle)) {
            std::fprintf(stderr, "[bb-lamp] OpenModalMenuDialog(%s) failed\n",
                         ModalMenuKindName(g_pending_modal_kind));
            TransitionTo(g_modal_return_phase);
            return;
        }
        std::fprintf(stderr, "[bb-lamp] Modal menu opened (%s, dlg=0x%llx, id=0x%llx)\n",
                     ModalMenuKindName(g_pending_modal_kind),
                     static_cast<unsigned long long>(g_menu_handle.dlg_ptr),
                     static_cast<unsigned long long>(g_menu_handle.dlg_id));
        TransitionTo(Phase::WaitModalMenu);
        return;
    }

    case Phase::WaitModalMenu: {
        if (IsLoading(base) || !HasLiveLocalPlayer(base)) {
            AbortToIdle(base, false);
            return;
        }
        const bool open = IsMenuHandleOpen(base, g_menu_handle) ||
                          (QueryActiveMenuMask(base) & Vma::AnyTalkMenuOpenMask) != 0u;
        if (open) {
            g_menu_seen_open = true;
            return;
        }
        if (!g_menu_seen_open) {
            if (elapsed_ms > 1500) {
                TransitionTo(g_modal_return_phase);
            }
            return;
        }
        std::fprintf(stderr, "[bb-lamp] Modal menu closed (%s)\n",
                     ModalMenuKindName(g_pending_modal_kind));
        // If Vitality / Endurance or Max HP / Stamina Caryll Runes were changed while resting,
        // immediately top off HP/Stamina to the new maxima.
        if (g_pending_modal_kind == ModalMenuKind::LevelUp ||
            g_pending_modal_kind == ModalMenuKind::MemoryAltar) {
            ExecuteImmediateRecoverAndCure(base);
        }
        g_pending_modal_kind = ModalMenuKind::None;
        TransitionTo(g_modal_return_phase);
        return;
    }

    case Phase::OpenHeadstoneMenu: {
        if (IsLoading(base) || !HasLiveLocalPlayer(base)) {
            AbortToIdle(base, false);
            return;
        }
        if ((QueryActiveMenuMask(base) & Vma::ActiveMenuBlockMask) != 0u) {
            if (elapsed_ms > 2000) {
                AbortToIdle(base, true);
            }
            return;
        }
        ClearTalkList(base);
        int added = 0;
        for (std::uint8_t h = 0; h < Fmg30::HeadstoneNames.size(); ++h) {
            if (HasAnyUnlockedLampInHeadstone(base, h)) {
                PushTalkListEntry(base, HeadstoneSlot::Base + static_cast<s32>(h),
                                  Fmg30::HeadstoneNames[h], 0);
                ++added;
            }
        }
        int rows = added;
        if (added == 0) {
            PushTalkListEntry(base, HeadstoneSlot::Back, Fmg30::NoPlaceToAwaken, 0);
            rows = 1;
        } else {
            PushTalkListEntry(base, HeadstoneSlot::Back, Fmg30::CustomBack, 0);
            ++rows;
        }
        if (!OpenCommandListDialog(base, rows, g_menu_handle)) {
            std::fprintf(stderr, "[bb-lamp] OpenCommandListDialog(headstone, rows=%d) failed\n", rows);
            AbortToIdle(base, true);
            return;
        }
        TransitionTo(Phase::WaitHeadstoneMenu);
        return;
    }

    case Phase::WaitHeadstoneMenu: {
        if (IsLoading(base) || !HasLiveLocalPlayer(base)) {
            AbortToIdle(base, false);
            return;
        }
        const bool open = IsMenuHandleOpen(base, g_menu_handle);
        if (open) {
            g_menu_seen_open = true;
            return;
        }
        if (!g_menu_seen_open) {
            if (elapsed_ms > 1500) {
                AbortToIdle(base, true);
            }
            return;
        }
        const s32 choice = ReadTalkListResult(base);
        if (choice >= HeadstoneSlot::Base &&
            choice < HeadstoneSlot::Base + static_cast<s32>(Fmg30::HeadstoneNames.size())) {
            g_selected_headstone = choice - HeadstoneSlot::Base;
            TransitionTo(Phase::OpenWarpMenu);
        } else {
            TransitionTo(Phase::OpenMainMenu);
        }
        return;
    }

    case Phase::OpenWarpMenu: {
        if (IsLoading(base) || !HasLiveLocalPlayer(base)) {
            AbortToIdle(base, false);
            return;
        }
        if ((QueryActiveMenuMask(base) & Vma::ActiveMenuBlockMask) != 0u) {
            if (elapsed_ms > 2000) {
                AbortToIdle(base, true);
            }
            return;
        }
        ClearTalkList(base);
        const u32 moon_bits = QueryMoonPhaseBits(base);
        int added = 0;
        for (std::size_t i = 0; i < kLamps.size(); ++i) {
            const auto& lamp = kLamps[i];
            if (lamp.headstone != static_cast<std::uint8_t>(g_selected_headstone)) {
                continue;
            }
            if (!IsLampUnlocked(base, lamp)) {
                continue;
            }
            const s32 slot_id = static_cast<s32>(i) + 1; // 1..44
            const s32 tex_id = ComputeWarpTexId(lamp.fmg30_id, moon_bits);
            PushTalkListEntry(base, slot_id, lamp.fmg30_id, tex_id);
            ++added;
        }
        if (added == 0) {
            TransitionTo(Phase::OpenHeadstoneMenu);
            return;
        }
        if (!OpenWarpMenuDialog(base, g_menu_handle)) {
            std::fprintf(stderr, "[bb-lamp] OpenWarpMenuDialog failed\n");
            TransitionTo(Phase::OpenHeadstoneMenu);
            return;
        }
        TransitionTo(Phase::WaitWarpMenu);
        return;
    }

    case Phase::WaitWarpMenu: {
        if (IsLoading(base) || !HasLiveLocalPlayer(base)) {
            AbortToIdle(base, false);
            return;
        }
        const bool open = IsMenuHandleOpen(base, g_menu_handle);
        if (open) {
            g_menu_seen_open = true;
            return;
        }
        if (!g_menu_seen_open) {
            if (elapsed_ms > 1500) {
                TransitionTo(Phase::OpenHeadstoneMenu);
            }
            return;
        }
        const s32 choice = ReadTalkListResult(base);
        std::fprintf(stderr, "[bb-lamp] WarpMenu closed -> slot=%d\n", choice);
        if (choice >= 1 && choice <= static_cast<s32>(kLamps.size())) {
            g_pending_warp_dest = kLamps[static_cast<std::size_t>(choice - 1)].bonfire_id;
            g_warp_anim_started = false;
            g_warp_sfx_fired = false;
            TransitionTo(Phase::WarpDeparture);
        } else {
            TransitionTo(Phase::OpenHeadstoneMenu);
        }
        return;
    }

    case Phase::WarpDeparture: {
        // Authentic Bloodborne common EV 7200 lamp departure sequence:
        //   t = 0.0 s: play kneel + translucent silver mist dissolve animation (101160)
        //   t = 1.0 s: spawn rising silver light-wisp SFX (100320) on lamp dummy poly 100
        //   t = 3.5 s: execute native WarpByReturnPoint (0x013CD2E0) -> loading screen.
        if (IsLoading(base) || !HasLiveLocalPlayer(base)) {
            ReleaseLocalPlayerRestLock(base);
            TransitionTo(Phase::Idle);
            return;
        }
        if (!g_warp_anim_started) {
            g_warp_anim_started = true;
            PlayPlayerAnimationForce(base, AnimId::WarpKneelDissolve, 0);
            std::fprintf(stderr,
                         "[bb-lamp] Warp departure started (dest=%d, lamp_eid=%d, anim=%d)\n",
                         g_pending_warp_dest, g_active_lamp_obj_eid, AnimId::WarpKneelDissolve);
        }
        if (!g_warp_sfx_fired && elapsed_ms >= static_cast<long long>(kWarpSfxDelayMs)) {
            g_warp_sfx_fired = true;
            if (g_active_lamp_obj_eid > 0) {
                auto spawn_sfx = reinterpret_cast<CreateOneShotSfxFn>(base + Vma::CreateOneShotSfx);
                spawn_sfx(nullptr, g_active_lamp_obj_eid, SfxId::LampWarpDummyPoly,
                          SfxId::LampWarpWisps);
            }
        }
        if (elapsed_ms >= static_cast<long long>(kWarpDepartureMs)) {
            const s32 dest = g_pending_warp_dest;
            g_pending_warp_dest = -1;
            ExecuteWarpToReturnPoint(base, dest);
        }
        return;
    }

    case Phase::StandUpUnlock: {
        if (IsLoading(base) || !HasLiveLocalPlayer(base)) {
            ReleaseLocalPlayerRestLock(base);
            TransitionTo(Phase::Idle);
            return;
        }
        if (elapsed_ms < static_cast<long long>(kStandUpUnlockMs)) {
            return;
        }
        // Final pose pin + Idle_wild transition + unlock so Hunter ends at the exact millimeter
        // of the lamp interact point with 0.000 m drift and immediate locomotion / re-interact.
        PinLocalPlayerPose(base);
        ForceResetLocalPlayerToIdle(base);
        ReleaseLocalPlayerRestLock(base);
        TransitionTo(Phase::Idle);
        return;
    }
    }
}

} // namespace BbLampBonfire

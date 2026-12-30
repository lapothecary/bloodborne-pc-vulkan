// SPDX-License-Identifier: GPL-2.0-or-later
// Native gameplay hotkeys for Bloodborne 1.09 (CUSA03173):
//   - Dedicated Jump Key & Roll-out-of-Sprint (refs #27)
//   - Direct Quick Item Hotkeys (slots 1..6) & Personal Effects Hotkeys (slots 1..6) (refs #24)
//
// Hook sites (verified byte-for-byte against original eboot.bin & c0000.hks):
//   1. PadManipulator::Update @ 0x01527b52: `8b 98 e8 01 00 00` (`mov ebx, DWORD PTR [rax+0x1e8]`)
//      Convergence point right after the 16-button ActionRequest loop (0x01527a70) and the
//      Dash/Roll/Backstep state machine (0x01528810..0x01529455), and immediately BEFORE
//      `[MenuMan + 0x1e8]` is read to dispatch personal-effect / menu item use on the same frame!
//      Live register invariants at 0x01527b52:
//        rax = MenuMan*          (*[0x05562878])
//        r12 = PadManipulator*   (+0x88 = PlayerIns*, +0x18d = roll_pending, +0x190 = jump_window_sec)
//        r14 = ActionRequest*    (+0x10 bit 0x80 = UseGood; +0x12 bit 0x01 = Backstep, 0x02 = Arm_Rolling)
//
//   2. HksEnv_HasSpEffect @ 0x01a14308: `be 01 00 00 00` (`mov esi, 0x1`, 5 B, strictly before loop 0x01a1430d)
//      In Bloodborne's c0000.hks (`Act_Move`, bytecode 0x1e444..0x1e4c0), Arm_DushRolling (bit 18) is
//      unused; Bloodborne triggers `W_Jump` strictly via:
//        if env("ActionRequest", Arm_Rolling [17]) == TRUE and env("HasSpEffect", 390) == TRUE then
//            hkbFireEvent("W_Jump")
//        elseif env("ActionRequest", Arm_Rolling [17]) == TRUE ... then
//            hkbFireEvent("W_Rolling")
//      where SpEffect 390 is Bloodborne's active-sprint flag. Hooking HasSpEffect(390) strictly when
//      Arm_Rolling (bit 17) is active on the local player lets:
//        - Dedicated Jump fire `W_Jump` immediately from idle, walk, run, or sprint (force TRUE), AND
//        - Sprint + Dodge/Circle cleanly roll instead of jumping when Jump is bound (force FALSE),
//      while leaving `W_Turn_Dash` (c0000.hks 0xfa4a, which checks SpEffect 390 without Arm_Rolling)
//      and unbound-Jump vanilla gameplay 100% untouched!
#include "bbport_gameplay_hotkeys.h"
#include "../bbgpu.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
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

#include "bb_env.h"
#include "bb_guest_mem.h"
#include "bbport_guest_code_hooks.h"
#include "bbport_settings.h"

extern "C" {
int runtime_memory_is_mapped(std::uintptr_t address, std::uint64_t size);
}

#define BB_GAME_ABI __attribute__((sysv_abi))

namespace BbGameplayHotkeys {
namespace {

using u8  = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using s32 = std::int32_t;
using u64 = std::uint64_t;

namespace Vma {
inline constexpr u64 PadManipUpdateHook    = 0x01527b52ULL; // mov ebx, DWORD PTR [rax+0x1e8] (6 B)
inline constexpr u64 HksHasSpEffectHook    = 0x01a14308ULL; // mov esi, 0x1 (5 B, pre-loop @ 0x1a1430d)
inline constexpr u64 GetMenuBlockMask      = 0x0176b7e0ULL; // u32()
inline constexpr u64 CloseCurrentMenu      = 0x0176bca0ULL; // void() — closes active top menu (0x1c18f6c & 0x16e2555)
inline constexpr u64 CanUseGoodNow         = 0x016e38d0ULL; // u8()
inline constexpr u64 GameDataManPtr        = 0x0553b130ULL; // +0x08 -> PlayerGameData*
inline constexpr u64 WorldChrManPtr        = 0x0553e878ULL; // +0x60 -> local PlayerIns*
inline constexpr u64 WorldChrManDbgPtr     = 0x0553e880ULL; // +0x108 -> override PlayerIns*
inline constexpr u64 HudGoodDirty0         = 0x05595468ULL; // u8: HUD quick-slot refresh flag
inline constexpr u64 HudGoodDirty1         = 0x0553ea18ULL; // u8: HUD quick-slot refresh flag
inline constexpr u64 HudGoodDirty2         = 0x0553ea1bULL; // u8: HUD quick-slot refresh flag
inline constexpr u64 PersonalUseActiveFlag = 0x05560208ULL; // u8: personal-effect use active
} // namespace Vma

constexpr std::array<u8, 6> kPadManipHookExpected     = {0x8b, 0x98, 0xe8, 0x01, 0x00, 0x00};
constexpr std::array<u8, 5> kHksHasSpEffectExpected   = {0xbe, 0x01, 0x00, 0x00, 0x00};
constexpr u32 kSprintJumpSpEffectId                   = 390u; // c0000.hks 0x1e478 (`W_Jump` gate)

// Read-only synthetic SpEffect linked-list node matching eboot.bin 0x1a1430d..0x1a14320:
//   [node + 0x40] = u32 sp_effect_id
//   [node + 0x58] = const SpEffectNode* next
struct alignas(16) FakeSpEffectNode {
    u8 pad0[0x40]{};
    u32 id = kSprintJumpSpEffectId;
    u8 pad1[0x14]{};
    const FakeSpEffectNode* next = nullptr;
};
static_assert(offsetof(FakeSpEffectNode, id) == 0x40);
static_assert(offsetof(FakeSpEffectNode, next) == 0x58);

const FakeSpEffectNode kFakeSpEffect390Node{};
const FakeSpEffectNode* const kFakeSpEffect390Head = &kFakeSpEffect390Node;
const FakeSpEffectNode* const kEmptySpEffectHead   = nullptr;

std::atomic<u64> g_image_base{0};
std::atomic<u64> g_image_size{0};
std::atomic<u32> g_pending_edges{0};
std::atomic<u32> g_active_flags{0};
std::atomic<u32> g_force_jump_ticks{0};
std::atomic<std::int64_t> g_last_submit_ms{0};

constexpr std::int64_t kEdgeTtlMs = 250;

bool TraceEnabled() noexcept {
    static int enabled = -1;
    if (enabled < 0) {
        const char* env = bb_env("BB_HOTKEY_TRACE");
        enabled = (env && env[0] == '1') ? 1 : 0;
    }
    return enabled != 0;
}

std::int64_t NowMs() noexcept {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

bool Mapped(std::uintptr_t addr, u64 sz) noexcept {
    const u64 base = g_image_base.load(std::memory_order_acquire);
    const u64 size = g_image_size.load(std::memory_order_acquire);
    return BbGuestMem::IsReadableRange(addr, static_cast<std::size_t>(sz),
                                       static_cast<std::uintptr_t>(base),
                                       static_cast<std::size_t>(size));
}

template <typename T>
T* GuestAt(u64 base, u64 vma) noexcept {
    return reinterpret_cast<T*>(base + vma);
}

bool IsLocalPlayer(u64 base, const u8* player) noexcept {
    if (!player) {
        return false;
    }
    const u8* local = nullptr;
    if (Mapped(base + Vma::WorldChrManDbgPtr, 8)) {
        const u8* dbg = *GuestAt<const u8*>(base, Vma::WorldChrManDbgPtr);
        if (dbg && Mapped(reinterpret_cast<std::uintptr_t>(dbg) + 0x108, 8)) {
            local = *reinterpret_cast<const u8* const*>(dbg + 0x108);
        }
    }
    if (!local && Mapped(base + Vma::WorldChrManPtr, 8)) {
        const u8* wcm = *GuestAt<const u8*>(base, Vma::WorldChrManPtr);
        if (wcm && Mapped(reinterpret_cast<std::uintptr_t>(wcm) + 0x60, 8)) {
            local = *reinterpret_cast<const u8* const*>(wcm + 0x60);
        }
    }
    return local != nullptr && player == local;
}

/// Exact Bloodborne gameplay-input guard matching eboot.bin 0x01527979..0x015279a5 and
/// 0x01527b74..0x01527b99: rejects menus, loading screens, cutscenes, input-lock, and NPC dialogue.
bool CanDispatchGameplayHotkey(u64 base, const u8* menu_man, const u8* player) noexcept {
    using GetMenuBlockFn = u32(BB_GAME_ABI*)();
    const u32 block = reinterpret_cast<GetMenuBlockFn>(base + Vma::GetMenuBlockMask)() & 0x7ffff77fu;
    if (block != 0u) {
        if (block != 8u || !Mapped(reinterpret_cast<std::uintptr_t>(menu_man) + 0x78, 4)) {
            return false;
        }
        const s32 mm78 = *reinterpret_cast<const s32*>(menu_man + 0x78);
        if (mm78 != 0 && mm78 != 9) {
            return false;
        }
    }

    if (!Mapped(reinterpret_cast<std::uintptr_t>(player) + 0x3b0, 8)) {
        return false;
    }
    const u8* chr_mod = *reinterpret_cast<const u8* const*>(player + 0x3b0);
    if (!chr_mod || !Mapped(reinterpret_cast<std::uintptr_t>(chr_mod), 0x90)) {
        return false;
    }
    const u8* state_mod = *reinterpret_cast<const u8* const*>(chr_mod + 0x20);
    if (state_mod && Mapped(reinterpret_cast<std::uintptr_t>(state_mod) + 0x200, 2)) {
        if ((*reinterpret_cast<const u16*>(state_mod + 0x200) & 0x20u) != 0u) {
            return false;
        }
    }
    const u8* talk_mod = *reinterpret_cast<const u8* const*>(chr_mod + 0x88);
    if (talk_mod && Mapped(reinterpret_cast<std::uintptr_t>(talk_mod) + 0x28, 8)) {
        const u8* talk = *reinterpret_cast<const u8* const*>(talk_mod + 0x28);
        if (talk && Mapped(reinterpret_cast<std::uintptr_t>(talk), 0x68)) {
            if (static_cast<u8>(talk[0x20] - 1u) <= 1u && talk[0x64] != 0u) {
                return false;
            }
        }
    }
    return true;
}

/// Exact match of eboot.bin 0x1a137da..0x1a13807 (`env("アクションリクエスト", Arm_Rolling [17])`):
/// returns true when `Arm_Rolling` (bit 17 = 0x20000) is active on the local player's ActionRequest.
bool IsArmRollingRequested(const u8* player) noexcept {
    if (!Mapped(reinterpret_cast<std::uintptr_t>(player) + 0x3b0, 8)) {
        return false;
    }
    const u8* chr_mod = *reinterpret_cast<const u8* const*>(player + 0x3b0);
    if (!chr_mod || !Mapped(reinterpret_cast<std::uintptr_t>(chr_mod) + 0x80, 8)) {
        return false;
    }
    const u8* act_req = *reinterpret_cast<const u8* const*>(chr_mod + 0x80);
    if (!act_req || !Mapped(reinterpret_cast<std::uintptr_t>(act_req), 0x38)) {
        return false;
    }
    bool immediate = true;
    const u8* owner = *reinterpret_cast<const u8* const*>(act_req + 0x08);
    if (owner && Mapped(reinterpret_cast<std::uintptr_t>(owner) + 0x3b0, 8)) {
        const u8* omod = *reinterpret_cast<const u8* const*>(owner + 0x3b0);
        if (omod && Mapped(reinterpret_cast<std::uintptr_t>(omod) + 0x08, 8)) {
            const u8* beh = *reinterpret_cast<const u8* const*>(omod + 0x08);
            if (beh && Mapped(reinterpret_cast<std::uintptr_t>(beh) + 0x10, 1)) {
                immediate = (beh[0x10] & 0x01u) != 0u;
            }
        }
    }
    const u64 mask = *reinterpret_cast<const u64*>(act_req + (immediate ? 0x20u : 0x30u));
    return (mask & (1ULL << 17)) != 0u;
}

void BB_GAME_ABI OnHksHasSpEffect(u64, const Core::GuestRegisterSnapshot* regs) {
    if (!regs || static_cast<u32>(regs->rax) != kSprintJumpSpEffectId) {
        return;
    }
    const bool dedicated_bound =
        (g_active_flags.load(std::memory_order_relaxed) & kFlagDedicatedJumpBound) != 0u;
    const u32 force_ticks = g_force_jump_ticks.load(std::memory_order_acquire);
    if (!dedicated_bound && force_ticks == 0u) {
        return;
    }
    const u64 base = g_image_base.load(std::memory_order_acquire);
    if (base == 0u) {
        return;
    }
    const u8* chr = reinterpret_cast<const u8*>(regs->rbx);
    if (!IsLocalPlayer(base, chr) || !IsArmRollingRequested(chr)) {
        return;
    }
    auto* mut_regs = const_cast<Core::GuestRegisterSnapshot*>(regs);
    if (force_ticks > 0u) {
        // Dedicated Jump pressed: report SpEffect 390 = TRUE so c0000.hks 0x1e444 fires `W_Jump`!
        g_force_jump_ticks.store(0u, std::memory_order_release);
        mut_regs->rcx = reinterpret_cast<u64>(&kFakeSpEffect390Head);
        if (TraceEnabled()) {
            std::printf("GameplayHotkeys: HKS HasSpEffect(390) forced TRUE -> W_Jump\n");
        }
    } else if (dedicated_bound) {
        // Dedicated Jump is bound and player tapped Dodge/Circle while sprinting:
        // report SpEffect 390 = FALSE so c0000.hks skips `W_Jump` and cleanly rolls!
        mut_regs->rcx = reinterpret_cast<u64>(&kEmptySpEffectHead);
        if (TraceEnabled()) {
            std::printf("GameplayHotkeys: HKS HasSpEffect(390) forced FALSE -> Roll-out-of-Sprint\n");
        }
    }
}

void BB_GAME_ABI OnPadManipulatorUpdate(u64, const Core::GuestRegisterSnapshot* regs) {
    if (!regs) {
        return;
    }
    const u32 flags = g_active_flags.load(std::memory_order_relaxed);
    const bool has_pending = g_pending_edges.load(std::memory_order_acquire) != 0u;
    const u32 prev_force = g_force_jump_ticks.load(std::memory_order_relaxed);
    const bool instant_sprint_on =
        BbSettings::Get().instant_sprint.load(std::memory_order_relaxed);
    if (!has_pending && (flags & kFlagDedicatedJumpBound) == 0u && prev_force == 0u &&
        !instant_sprint_on) {
        return;
    }
    const u64 base = g_image_base.load(std::memory_order_acquire);
    if (base == 0u) {
        return;
    }
    u8* menu_man  = reinterpret_cast<u8*>(regs->rax);
    u8* pad_manip = reinterpret_cast<u8*>(regs->r12);
    u8* act_req   = reinterpret_cast<u8*>(regs->r14);
    if (!menu_man || !pad_manip || !act_req) {
        return;
    }
    if (!Mapped(reinterpret_cast<std::uintptr_t>(pad_manip), 0x198) ||
        !Mapped(reinterpret_cast<std::uintptr_t>(act_req), 0xa0)) {
        return;
    }
    const u8* player = *reinterpret_cast<const u8* const*>(pad_manip + 0x88);
    if (!IsLocalPlayer(base, player)) {
        return;
    }

    // Expire any unconsumed dedicated-jump window after a few simulation ticks so a blocked
    // Jump press (e.g. during stagger/attack) can never turn a later Roll into a Jump.
    if (prev_force > 0u) {
        g_force_jump_ticks.store(prev_force - 1u, std::memory_order_release);
    }

    // When a dedicated Jump key/button is bound, suppress Bloodborne's post-sprint Circle-tap
    // jump window (`pad_manip + 0x190`) so tapping Circle/Dodge after sprinting rolls cleanly
    // instead of accidentally jumping (Dark Souls 3 / PC dedicated-jump behavior).
    if ((flags & kFlagDedicatedJumpBound) != 0u) {
        *reinterpret_cast<float*>(pad_manip + 0x190) = -1.0f;
    }

    // Instant Sprint (optional): bypass ALL 3 Bloodborne sprint hold gates that exist only because
    // DS4 shares Circle for Dodge and Sprint (verified byte-for-byte in eboot.bin & c0000.hks):
    //   1. PadManipulator::Update @ 0x01528810: `pad_manip->DashInputTimer (+0xd0) > 0.40f` (400 ms)
    //      -> sets `act_req[0x9c] |= 0x02` (`MoveSpeedLevel = 2.0f` @ 0x01a18f7f).
    //   2. c0000.hks `Run_onUpdate` (@ 0x2da84..0x2db18): gates `"Run to DashStart"` on
    //      `env("アクション継続時間", 5 /* Arm_SpMove */) >= 300` (300 ms), read by 0x01a1389b from
    //      `int(act_req->button_hold_sec[5] * 1000.0f)` (`float` @ `act_req + 0x64`).
    //   3. c0000.hks `DashStart_onUpdate` (@ 0x2f880..0x2f950): aborts `"DashStart to Run"` if
    //      `hold_ms <= 0` and transitions `"DashStart to Dash"` at `hold_ms >= 1000` (1000 ms).
    //   4. ActionRequest::Update @ 0x01a0f910 runs right AFTER 0x01527b52 and zeroes `act_req + 0x64`
    //      whenever bit 5 (`0x20`, `Arm_SpMove`) is a rising edge (`act_req[0x10] & ~act_req[0x18]`).
    //      Setting `act_req[0x18] |= 0x20u` suppresses that Frame-1 reset so priming `act_req + 0x64`
    //      to `0.75f` triggers `"Run to DashStart"` immediately on Frame 1 (0 ms) with a smooth
    //      250 ms lean-in into the full `"Dash"` loop, while keeping `Arm_Rolling` (bit 17) and
    //      `Arm_Backstep` (bit 16) completely unaffected!
    //   - Keyboard dedicated Sprint (`Left Shift`, `kFlagKbSprintHeld`): true 0 ms Frame-1 sprint;
    //     clears pending roll/backstep flags (`0x18c/0x18d`) so brief Shift taps never roll.
    //   - Gamepad shared Circle hold (`!kb_sprint`): halves hold gate from 400 ms to 200 ms
    //     (safely above 60-140 ms dodge taps and keyboard's 90 ms Space pulse).
    if (instant_sprint_on && CanDispatchGameplayHotkey(base, menu_man, player)) {
        const bool kb_sprint = (flags & kFlagKbSprintHeld) != 0u;
        float* const hold_sec = reinterpret_cast<float*>(pad_manip + 0xd0);
        float* const sp_hold  = reinterpret_cast<float*>(act_req + 0x64);
        const bool sp_down    = (act_req[0x10] & 0x20u) != 0u;
        if (kb_sprint || (sp_down && *hold_sec >= 0.20f)) {
            act_req[0x9c] |= 0x02u;
            if (*hold_sec < 0.50f) {
                *hold_sec = 0.50f;
            }
            act_req[0x10] |= 0x20u;
            act_req[0x18] |= 0x20u;
            if (*sp_hold < 0.75f) {
                *sp_hold = 0.75f;
            }
            pad_manip[0x18c] = 0u;
            pad_manip[0x18d] = 0u;
        }
    }

    if (!has_pending) {
        return;
    }
    const u32 pending = g_pending_edges.exchange(0u, std::memory_order_acq_rel);
    if (pending == 0u) {
        return;
    }
    const std::int64_t submit_ms = g_last_submit_ms.load(std::memory_order_acquire);
    if (NowMs() - submit_ms > kEdgeTtlMs) {
        return;
    }
    if (!CanDispatchGameplayHotkey(base, menu_man, player)) {
        if (TraceEnabled()) {
            std::printf("GameplayHotkeys: blocked pending=0x%x (menu/lock/talk)\n", pending);
        }
        return;
    }

    // 1. Dedicated Jump (refs #27): in Bloodborne's c0000.hks (0x1e444..0x1e4c0), `W_Jump` is
    //    triggered by `ActionRequest(Arm_Rolling [bit 17]) && HasSpEffect(390)`.
    //    Inject bit 17 (`act_req[0x12] |= 0x02`, clearing prev-frame bit in +0x1a for a guaranteed
    //    rising edge in ActionRequest::Update 0x1a0f910) and arm `g_force_jump_ticks` so our
    //    HksHasSpEffect hook at 0x01a14308 reports SpEffect 390 = TRUE on the same frame!
    if ((pending & kEdgeJump) != 0u) {
        act_req[0x1a] &= static_cast<u8>(~0x02u);
        act_req[0x12] = static_cast<u8>((act_req[0x12] & ~0x05u) | 0x02u);
        *reinterpret_cast<float*>(pad_manip + 0x190) = -1.0f;
        pad_manip[0x18d] = 0u;
        g_force_jump_ticks.store(6u, std::memory_order_release);
        if (TraceEnabled()) {
            std::printf("GameplayHotkeys: Jump injected (Arm_Rolling bit 17 + SpEffect 390 armed)\n");
        }
    } else if ((pending & kEdgeRollOutOfSprint) != 0u) {
        // KBM Roll-out-of-Sprint when Dedicated Jump is bound: Shift+Space cleanly rolls!
        g_force_jump_ticks.store(0u, std::memory_order_release);
        act_req[0x1a] &= static_cast<u8>(~0x02u);
        act_req[0x12] = static_cast<u8>((act_req[0x12] & ~0x05u) | 0x02u);
        pad_manip[0x18d] = 0u;
        if (TraceEnabled()) {
            std::printf("GameplayHotkeys: Roll-out-of-sprint injected\n");
        }
    }

    // 2. Direct Quick Item Hotkeys 1..6 & Personal Effects Hotkeys 1..6 (refs #24).
    if ((pending & (kEdgeQuickMask | kEdgePersonalMask)) == 0u) {
        return;
    }
    if (!Mapped(base + Vma::GameDataManPtr, 8)) {
        return;
    }
    const u8* gdm = *GuestAt<const u8*>(base, Vma::GameDataManPtr);
    if (!gdm || !Mapped(reinterpret_cast<std::uintptr_t>(gdm) + 0x08, 8)) {
        return;
    }
    u8* pgd = *reinterpret_cast<u8* const*>(gdm + 0x08);
    if (!pgd || !Mapped(reinterpret_cast<std::uintptr_t>(pgd) + 0x3d0, 0x90)) {
        return;
    }
    u8* equip_good = pgd + 0x3d0;
    using CanUseGoodFn = u8(BB_GAME_ABI*)();
    auto can_use_good = [&]() -> bool {
        return reinterpret_cast<CanUseGoodFn>(base + Vma::CanUseGoodNow)() != 0u;
    };

    if ((pending & kEdgeQuickMask) != 0u) {
        for (u32 slot = 0; slot < 6u; ++slot) {
            if ((pending & (1u << (kEdgeQuickSlotBase + slot))) == 0u) {
                continue;
            }
            const u32 inv_handle =
                *reinterpret_cast<const u32*>(equip_good + 0x1c + std::size_t(slot) * 8u);
            if (TraceEnabled()) {
                std::printf("GameplayHotkeys: Quick slot %u handle=0x%08x (cur=0x%08x) auto_use=%d\n",
                            slot + 1u, inv_handle, *reinterpret_cast<const u32*>(equip_good + 0x48),
                            BbSettings::Get().item_hotkey_use.load(std::memory_order_relaxed) ? 1 : 0);
            }
            if (inv_handle != 0xffffffffu) {
                // Exact eboot.bin 0x14df170 + 0x165bb32..0x165bb4a quick-slot selection + HUD sync:
                *reinterpret_cast<u32*>(equip_good + 0x48) = inv_handle;
                *GuestAt<u8>(base, Vma::HudGoodDirty0) = 1u;
                *GuestAt<u8>(base, Vma::HudGoodDirty1) = 1u;
                *GuestAt<u8>(base, Vma::HudGoodDirty2) = 1u;
                if (BbSettings::Get().item_hotkey_use.load(std::memory_order_relaxed) &&
                    can_use_good()) {
                    act_req[0x18] &= static_cast<u8>(~0x80u);
                    act_req[0x10] |= 0x80u; // ActionRequest bit 7 = Use Active Quick Item
                }
            }
            break;
        }
    }

    if ((pending & kEdgePersonalMask) != 0u &&
        Mapped(reinterpret_cast<std::uintptr_t>(menu_man) + 0x1e8, 4) &&
        Mapped(reinterpret_cast<std::uintptr_t>(menu_man) + 0x1c0, 4) &&
        Mapped(reinterpret_cast<std::uintptr_t>(menu_man) + 0x5b0, 4)) {
        for (u32 slot = 0; slot < 6u; ++slot) {
            if ((pending & (1u << (kEdgePersonalBase + slot))) == 0u) {
                continue;
            }
            const u32 inv_handle =
                *reinterpret_cast<const u32*>(equip_good + 0x50 + std::size_t(slot) * 8u);
            const u32 cur_pending = *reinterpret_cast<const u32*>(pgd + 0x458);
            const s32 use_busy    = *reinterpret_cast<const s32*>(menu_man + 0x1c0);
            if (TraceEnabled()) {
                std::printf("GameplayHotkeys: Personal slot %u handle=0x%08x pending=0x%08x busy=%d\n",
                            slot + 1u, inv_handle, cur_pending, use_busy);
            }
            if (inv_handle != 0xffffffffu && cur_pending == 0xffffffffu && use_busy == 0 &&
                can_use_good()) {
                // Exact eboot.bin 0x16e2528..0x16e254e + 0x1c18f49 personal-effect direct use:
                // - `[menu_man + 0x5b0]` is the multi-use quantity read by HKS UseGood
                //   (`0x1a24dd0` / `0x1a25647`); vanilla Personal Effects menu sets it to 1 at
                //   `0x1c18f49`. Leaving it at ctor 0 makes `0x1a2598e` abort before
                //   `PlayerIns::ConsumeGood` (`vtable + 0x408 = 0x018f9720`), playing only the
                //   animation with zero effect and zero consumption (Issue #24).
                // - `[menu_man + 0x1e8] = 1` is read immediately by the hooked instruction at
                //   `0x01527b52` and dispatches the use animation on this exact frame.
                act_req[0x18] &= static_cast<u8>(~0x80u);
                *reinterpret_cast<u32*>(pgd + 0x458) = inv_handle;
                *reinterpret_cast<s32*>(menu_man + 0x5b0) = 1;
                *reinterpret_cast<s32*>(menu_man + 0x1e8) = 1;
                *GuestAt<u8>(base, Vma::PersonalUseActiveFlag) = 1u;
                if (Mapped(reinterpret_cast<std::uintptr_t>(menu_man) + 0x3c, 4) &&
                    Mapped(reinterpret_cast<std::uintptr_t>(menu_man) + 0x78, 4) &&
                    *reinterpret_cast<const s32*>(menu_man + 0x3c) != 0 &&
                    *reinterpret_cast<const s32*>(menu_man + 0x78) == 9) {
                    // Vanilla Personal Effects menu (0x1c18f6c & 0x16e2555) always calls
                    // CloseCurrentMenu after queueing the item; mirror that when a Personal
                    // Effect hotkey is pressed while the Personal Effects tab (mm78 == 9) is open.
                    reinterpret_cast<void(BB_GAME_ABI*)()>(base + Vma::CloseCurrentMenu)();
                }
            }
            break;
        }
    }
}

} // namespace

void PatchImage(std::uint8_t* image, std::uint64_t size) noexcept {
    if (!image || size < Vma::HksHasSpEffectHook + kHksHasSpEffectExpected.size()) {
        return;
    }
    const u64 base = reinterpret_cast<u64>(image);
    g_image_base.store(base, std::memory_order_release);
    g_image_size.store(size, std::memory_order_release);

    const bool ok_pad = Core::InstallGuestCodeHook(
        image + Vma::PadManipUpdateHook, kPadManipHookExpected, Vma::PadManipUpdateHook,
        &OnPadManipulatorUpdate);
    const bool ok_hks = Core::InstallGuestCodeHook(
        image + Vma::HksHasSpEffectHook, kHksHasSpEffectExpected, Vma::HksHasSpEffectHook,
        &OnHksHasSpEffect);
    if (ok_pad && ok_hks) {
        std::printf("GameplayHotkeys: installed PadManipulator (0x%llx) & HksHasSpEffect (0x%llx) "
                    "hooks (Jump + Quick/Personal Item Hotkeys ready)\n",
                    static_cast<unsigned long long>(Vma::PadManipUpdateHook),
                    static_cast<unsigned long long>(Vma::HksHasSpEffectHook));
    } else {
        std::printf("GameplayHotkeys: warning: hook install failed (pad=%d hks=%d)\n",
                    ok_pad ? 1 : 0, ok_hks ? 1 : 0);
    }
}

void Submit(std::uint32_t edge_mask, std::uint32_t flags) noexcept {
    g_active_flags.store(flags, std::memory_order_relaxed);
    if (edge_mask != 0u) {
        g_last_submit_ms.store(NowMs(), std::memory_order_release);
        g_pending_edges.fetch_or(edge_mask, std::memory_order_acq_rel);
    }
}

} // namespace BbGameplayHotkeys

extern "C" void bbgpu_submit_gameplay_hotkeys(uint32_t edge_mask, uint32_t flags) {
    BbGameplayHotkeys::Submit(edge_mask, flags);
}

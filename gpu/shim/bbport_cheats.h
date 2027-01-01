// SPDX-License-Identifier: GPL-2.0-or-later
// Native offline Cheats & Trainer module for Bloodborne 1.09 (CUSA03173).
// Drives Bloodborne's built-in ChrDataModule (+0x200) per-character flags and
// WorldChrManDbg (0x0553E888..0x0553E895) engine flags strictly on the game's
// main simulation thread, with automatic hard-revert on Online Co-op or world exit.
#pragma once

#include <cstdint>
#include <string>

namespace BbCheats {

// Sealed Bloodborne v1.09 (CUSA03173) VMA layout verified directly from eboot.bin.
namespace Vma {
inline constexpr std::uint64_t GameDataManPtr    = 0x0553B130; // +0x08 -> PlayerGameData, +0x70 -> FullRecover
inline constexpr std::uint64_t CurrentMapListPtr = 0x0553B148; // +0x20 index, +0x10 array (+0x18 count, +0x20 entries, stride 0xA0, +0x08 packed map)
inline constexpr std::uint64_t MapItemManPtr     = 0x0553D6E0; // MapItemMan**
inline constexpr std::uint64_t MapItemManVtable  = 0x0532D850; // Expected vtable of MapItemMan
inline constexpr std::uint64_t WorldChrManPtr    = 0x0553E878; // +0x60 -> LocalPlayer, +0x20/+0x28 -> blocks
inline constexpr std::uint64_t WorldChrManDbgPtr = 0x0553E880; // WorldChrManDbg singleton pointer
inline constexpr std::uint64_t GlobalStatePtr    = 0x05556678; // +0x08 != 0 while loading

// Native WorldChrManDbg static u8 booleans (from 0x192119F..0x1921500).
inline constexpr std::uint64_t DbgPlayerNoDead        = 0x0553E888;
inline constexpr std::uint64_t DbgPlayerExterminate   = 0x0553E889; // One-Shot Kill (local player only)
inline constexpr std::uint64_t DbgAllNoArrowConsume   = 0x0553E88C; // Infinite Quicksilver Bullets
inline constexpr std::uint64_t DbgAllNoMagicQty       = 0x0553E88D; // Infinite Hunter Tool charges
inline constexpr std::uint64_t DbgPlayerHide          = 0x0553E88E; // Invisible to enemies
inline constexpr std::uint64_t DbgPlayerSilence       = 0x0553E88F; // Silent footsteps
inline constexpr std::uint64_t DbgAllNoAttack         = 0x0553E893; // Enemies cannot attack
inline constexpr std::uint64_t DbgAllNoMove           = 0x0553E894; // Freeze character movement
inline constexpr std::uint64_t DbgAllNoUpdateAi       = 0x0553E895; // Freeze enemy AI

inline constexpr std::uint64_t GiveItems              = 0x017D89F0; // void(MapItemMan*, GiveList*)
inline constexpr std::uint64_t GetQuicksilverBullets  = 0x018F9D60; // s32(PlayerIns*)
inline constexpr std::uint64_t GetBloodVials          = 0x018FA300; // s32(PlayerIns*)
inline constexpr std::uint64_t SetHp                  = 0x01A0D470; // void(HpBlock*, s32, s32, s32, float)
inline constexpr std::uint64_t IsEventFlag            = 0x01399BF0; // u8(void*, s32 flag_id) — EMEVD/ESD/WarpMenu/Lua
inline constexpr std::uint32_t HuntersDreamPackedMap  = 0x15000000u; // m21_00_00_00

// Verified ChrDataModule (+0x200 u16) per-character bitmask (from 0x1A5817B..0x1A582B1).
inline constexpr std::uint16_t ChrFlagNoDead          = 0x0001u;
inline constexpr std::uint16_t ChrFlagNoDamage        = 0x0008u;
inline constexpr std::uint16_t ChrFlagNoHit           = 0x0010u;
inline constexpr std::uint16_t ChrFlagNoAttack        = 0x0020u; // Suppresses PadManipulator action requests (0x15279FF)
inline constexpr std::uint16_t ChrFlagNoMove          = 0x0040u; // Suppresses ground locomotion (0x1513F2E)
inline constexpr std::uint16_t ChrFlagNoStamina       = 0x0080u;
inline constexpr std::uint16_t ChrFlagNoGoodsConsume  = 0x0200u;

// Verified ChrIns / ChrCtrl / SprjChrPhysicsModule Flight & Noclip offsets (eboot.bin v1.09).
inline constexpr std::uint64_t ChrCtrlOff             = 0x58;    // PlayerIns +0x58 -> ChrCtrl
inline constexpr std::uint64_t ChrCtrlMapHitFlagsOff  = 0x114;   // u16 bit 0x10 = DisableMapHit (0x132F7A0)
inline constexpr std::uint16_t ChrCtrlDisableMapHit   = 0x0010u;
inline constexpr std::uint64_t ChrNoGravityByteOff    = 0x1E1;   // u8 bit 0x40 = NoGravity (0x1331A40)
inline constexpr std::uint8_t  ChrNoGravityBit        = 0x40u;

// Verified ChrIns::SetPosition (0x018C1820) SprjChrPhysicsModule & Havok proxy layout.
inline constexpr std::uint64_t ChrPrevPosOff          = 0x1F0;   // float[4] previous pos
inline constexpr std::uint64_t ChrWarpFlagsOff        = 0x210;   // u16 = 0x0101 on warp/move
inline constexpr std::uint64_t ChrWarpFlagClearOff    = 0x211;   // u8 = 0 after proxy sync
inline constexpr std::uint64_t ChrProxyHolderOff      = 0x218;   // -> Havok proxy holder
inline constexpr std::uint64_t ChrProxyPtrOff         = 0x38;    // holder +0x38 -> hkpCharacterProxy*
inline constexpr std::uint64_t ChrProxyPosOff         = 0x70;    // proxy +0x70 -> float[4] m_position
inline constexpr std::uint64_t ChrSyncHavokOff        = 0x32A;   // u8 = 1 sync flag

// Verified struct offsets.
inline constexpr std::uint64_t LoadingFlagOff         = 0x08;
inline constexpr std::uint64_t PlayerGameDataOff      = 0x08;
inline constexpr std::uint64_t RequestFullRecoverOff  = 0x70; // GameDataMan +0x70 = 1 (0x01337550)
inline constexpr std::uint64_t LocalPlayerOff         = 0x60;
inline constexpr std::uint64_t WorldBlocksCountOff    = 0x20;
inline constexpr std::uint64_t WorldBlocksArrayOff    = 0x28;
inline constexpr std::uint64_t WorldBlockStride       = 0x160;
inline constexpr std::uint64_t BlockChrCountOff       = 0xB8;
inline constexpr std::uint64_t BlockChrArrayOff       = 0xC0;
inline constexpr std::uint64_t BlockChrEntryStride    = 0x38;

inline constexpr std::uint64_t ChrTeamOff             = 0x88;
inline constexpr std::uint64_t ChrModulesOff          = 0x3B0;
inline constexpr std::uint64_t ChrDataModuleOff       = 0x20;
inline constexpr std::uint64_t ChrPhysicsModuleOff    = 0x68;
inline constexpr std::uint64_t ChrHpBlockOff          = 0xF0;
inline constexpr std::uint64_t ChrHpOff               = 0xF8;
inline constexpr std::uint64_t ChrMaxHpOff            = 0xFC;
inline constexpr std::uint64_t ChrStaminaOff          = 0x134;
inline constexpr std::uint64_t ChrMaxStaminaOff       = 0x138;
inline constexpr std::uint64_t ChrFlagsOff            = 0x200;
inline constexpr std::uint64_t ChrRotOff              = 0x1D0; // float[4] Euler (pitch, yaw, roll, 0) in physics module
inline constexpr std::uint64_t ChrPosOff              = 0x1E0; // float[3] in physics module

inline constexpr std::uint64_t PgdInsightOff          = 0x84;
inline constexpr std::uint64_t PgdEchoesOff           = 0x94;
} // namespace Vma

struct ToggleState {
    bool god_mode = false;            // Never die (HP floors at 1)
    bool no_damage = false;           // Take zero damage (local player only)
    bool no_hit = false;              // Attacks pass through without stagger
    bool inf_stamina = false;         // Zero stamina drain (local player only)
    bool inf_consumables = false;     // Infinite Blood Vials, Bullets, & quick-slot items
    bool one_shot_kill = false;       // Local player hits instantly kill enemies
    bool freeze_echoes = false;       // Blood Echoes cannot decrease (gains still apply)
    bool stealth = false;             // Player Hide + Player Silence (undetectable)
    bool freeze_ai = false;           // Pause enemy AI updates
    bool no_enemy_attack = false;     // Enemies move but will not attack
    bool fly = false;                 // 3D camera-directed Flight (NoGravity + NoMove)
    bool no_map_hit = false;          // Pass through walls/floors while flying (native DisableMapHit, gated on fly)
    bool unlock_all_lamps = false;    // Spoof all 44 Hunter's Dream headstone lamp flags (read-only, zero save mutation)

    bool AnyActive() const noexcept {
        return god_mode || no_damage || no_hit || inf_stamina || inf_consumables ||
               one_shot_kill || freeze_echoes || stealth || freeze_ai || no_enemy_attack ||
               fly || no_map_hit || unlock_all_lamps;
    }
};

struct Status {
    bool hooks_ready = false;
    bool in_world = false;
    bool online_blocked = false;
    ToggleState toggles{};
    std::int32_t current_insight = 0;
    std::int32_t current_echoes = 0;
    std::int32_t current_hp = 0;
    std::int32_t max_hp = 0;
    std::uint64_t unlocked_lamp_mask = 0; // Bit i = real save-file lit state of BbLampBonfire::kLamps[i]
    std::uint32_t current_packed_map = 0; // Packed ((area<<24)|(block<<16)) of active map
    float current_pos[3] = {};            // Local player world position (X, Y, Z)
    bool has_pos = false;
    float current_cam_yaw_deg = 0.0f;     // Live follow camera yaw (degrees, matches `[Loc]`)
    float current_cam_pitch_deg = 0.0f;   // Live follow camera pitch (degrees, matches `[Loc]`)
    bool has_cam = false;
    float current_char_rot_deg = 0.0f;    // Live Hunter body facing yaw (degrees, ChrPhysics + 0x1D4)
    bool has_char_rot = false;
    std::string last_message_en;
    std::string last_message_ru;
    bool last_error = false;
};

// Called once during bbgpu_patch_image() to record image bounds and verify 1.09 prologues.
void PatchImage(unsigned char* image, std::uint64_t size);

// Single relaxed atomic check for BbFrameRate::FrameStep() (zero overhead when idle).
bool NeedsTick() noexcept;
/// True strictly while offline, in-world, and `Developer Debug -> Freeze World Simulation (Dev A/B)`
/// is active; automatically resets on main menu, loading screens, map changes, and Online Co-op.
bool IsWorldFreezeAbLive() noexcept;

// Single relaxed atomic check: true when offline Flight is active in-world.
bool IsFlyActive() noexcept;

// Called from bbgpu_filter_pad() on pad polls to read gamepad sticks and suppress
// conflicting gameplay inputs while Flight or Dev WorldFreeze is active.
void FilterPadInput(std::uint32_t* buttons, std::uint8_t* sticks) noexcept;

// Hotkey toggle invoked from overlay SDL event handler (toggles Fly ON/OFF safely).
void ToggleFlyFromHotkey(bool& out_now_enabled, bool& out_blocked) noexcept;

// Coordinates live Fly hotkey capture inside Cheats UI so Esc/Insert don't close God Menu.
void SetCapturingFlyHotkey(bool capturing) noexcept;
bool IsCapturingFlyHotkey() noexcept;
void BeginFlyHotkeyCapture() noexcept;
/// Polls keyboard / extra mouse buttons while IsCapturingFlyHotkey() is true.
/// Returns true on the frame capture completes (sets out_cleared=true if Esc/Backspace/Delete cleared it).
bool PollFlyHotkeyCapture(bool& out_cleared) noexcept;

// Signals the game thread to refresh live status (Insight/HP/Echoes) when the Cheats tab is visible.
void RequestStatusRefresh() noexcept;

// Applies toggles, processes queued actions, or cleanly reverts everything if Online / not in world.
void TickOnGameThread() noexcept;

// Overlay UI setters / actions (thread-safe; executed on game thread).
void SetToggles(const ToggleState& desired);
void DisableAll();
bool QueueSetInsight(std::int32_t target_insight);
bool QueueFullRecover();
bool QueueKillNearbyEnemies(float radius_meters = 35.0f);
// Queues an immediate native loading-screen warp to Hunter's Dream (2102950) or any of the 44
// playable overworld/DLC lamps (BbLampBonfire::kLamps[i].bonfire_id). Offline-only; skips
// departure animation, cancels Fly/NoMapHit/active lamp session, and triggers full recover/refill.
bool QueueWarpToLamp(std::int32_t bonfire_id);

// Parsed coordinate teleport target (supports pasting full
// `[Loc] ... [mXX_YY] | Pos=(x, y, z) Cam=(yaw=..., pitch=...)` log lines as well as bare
// `x, y, z` / `x y z` coordinates).
struct TeleportTarget {
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
    std::uint32_t packed_map = 0u; // ((area << 24) | (block << 16)), 0 = current map
    bool has_map = false;
    float cam_yaw_deg = 0.0f;
    float cam_pitch_deg = 0.0f;
    bool has_cam = false;
    float char_rot_deg = 0.0f;
    bool has_char_rot = false;
};

// Queues an offline coordinate teleport to exact world `(x, y, z)` and optional camera / facing angles.
// - If `target_packed_map == 0` or matches the currently loaded map, snaps immediately (no reload).
// - If `target_packed_map` differs, warps to a lamp in that map first and snaps to `(x, y, z)`
//   (and optional camera yaw/pitch + body facing) automatically once the map finishes loading.
bool QueueTeleportToPosition(float x, float y, float z, std::uint32_t target_packed_map = 0u,
                             std::int32_t preferred_bonfire_id = 0, bool set_camera = false,
                             float cam_yaw_deg = 0.0f, float cam_pitch_deg = 0.0f,
                             bool set_char_rot = false, float char_rot_deg = 0.0f);

Status GetStatus();

// ---- Pure helpers exposed for unit testing ----

// Parses a map code string like "m22_00" or "M24_01" into packed ((area<<24)|(block<<16)), else 0.
std::uint32_t ParseMapCodeString(const char* text) noexcept;

// Parses a telemetry `[Loc]` line, `Pos=(x, y, z)`, or bare `x y z` / `x, y, z` into `out`.
bool ParseTeleportInput(const char* text, TeleportTarget& out) noexcept;

// Resolves a valid destination bonfire_id for `packed_map` (0 if none / chalice dungeon).
std::int32_t FindDefaultBonfireForPackedMap(std::uint32_t packed_map, float x = 0.0f,
                                            float y = 0.0f, float z = 0.0f) noexcept;

// Returns true iff `bonfire_id` is Hunter's Dream (2102950) or one of the 44 verified lamp IDs.
bool IsValidWarpDestinationId(std::int32_t bonfire_id) noexcept;

// Computes the exact ChrDataModule (+0x200) bitmask requested by `t`.
std::uint16_t ComputeDesiredChrFlags(const ToggleState& t) noexcept;

// Converts safe offline cheat toggles to/from `BbSettings::CheatToggleBit` (strips `fly`/`no_map_hit`).
std::uint32_t ToggleStateToSavedMask(const ToggleState& t) noexcept;
ToggleState ToggleStateFromSavedMask(std::uint32_t mask) noexcept;

// Returns true iff native DisableMapHit (No Map Hit / noclip) should be active in-engine.
// Strictly gated on Flight so disabling Fly never leaves the player falling through floors.
bool ShouldEnableNoMapHit(const ToggleState& t) noexcept;

// Returns true iff `team` belongs to hostile enemies / bosses (23..25) and never friendly NPCs (6).
bool IsHostileEnemyTeam(std::int32_t team) noexcept;

// Computes frame-rate-independent 3D camera-directed flight displacement (meters) for a step.
// Normal speed = 8.0 m/s, Fast (Shift/Sprint) = 24.0 m/s, Slow (Alt/Walk) = 2.4 m/s.
void ComputeFlightDelta(const float cam_fwd[3], const float cam_right[3], float move_fwd,
                        float move_right, float move_up, bool fast_mod, bool slow_mod, float dt,
                        float out_delta[3]) noexcept;

// Returns true iff `flag_id` is one of Bloodborne's 44 playable Hunter's Dream lamp-lit flags
// (1XXY78Z0, base game + Old Hunters DLC) or 5 headstone-active flags (12105030..12105034).
bool IsUnlockableLampOrHeadstoneFlag(std::int32_t flag_id) noexcept;

// Fast-path query called directly by GameEngine_EventFlagMan_GetFlag (0x01399bf0) when the
// Native CPU 1 Game Engine owns EventFlagMan::GetFlag. Returns true only while Unlock All Lamps
// is live offline inside Hunter's Dream and `flag_id` is one of the spoofed lamp/headstone flags.
bool ShouldSpoofEventFlag(std::int32_t flag_id) noexcept;

// Returns true when offline Unlock All Lamps cheat toggle is enabled (for Rest-at-Lamps Travel).
bool IsUnlockAllLampsRequested() noexcept;

} // namespace BbCheats

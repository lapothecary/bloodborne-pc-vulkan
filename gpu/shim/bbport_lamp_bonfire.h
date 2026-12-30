// SPDX-License-Identifier: GPL-2.0-or-later
// Sealed Bloodborne v1.09 (CUSA03173) engine schema for the optional built-in
// "Rest at Lamps (Bonfire Mode)" feature (OFF by default, zero game-file edits).
//
// Every VMA, struct offset, TalkESD command ID, Goods ID, FMG 30 text ID, and
// 44-lamp Bonfire/EventFlag mapping below was extracted statically from
// eboot.bin (file_offset = vma + 0x4000) and CUSA03173 dvdroot_ps4 archives
// (common.emevd.dcx, m21/m24/m29 talkesdbnd/emevd, menu/item msgbnd).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace BbLampBonfire {

// ============================================================================
// 1. Verified Bloodborne v1.09 (CUSA03173) eboot.bin VMAs & Offsets
// ============================================================================
namespace Vma {

// Core singletons (pointer-to-singleton globals in .bss)
inline constexpr std::uint64_t SprjEmkSystemPtr      = 0x0553B0C0; // SprjEmkSystem* (+0x00 active, +0x08 pending, +0x18 RestartRecord list, +0x48 EMEVD RB-tree)
inline constexpr std::uint64_t EventFlagManPtr       = 0x0553B100; // CSFD4EventFlag* (passed as rdi to SetEventFlag)
inline constexpr std::uint64_t GameDataManPtr        = 0x0553B130; // +0x08 -> PlayerGameData*, +0x70 -> RequestFullRecover
inline constexpr std::uint64_t CurrentMapListPtr     = 0x0553B148; // +0x20 active idx, +0x10 list (+0x20 entries, stride 0xA0, +0x08 packed map)
inline constexpr std::uint64_t WorldObjManPtr        = 0x0553B168; // +0x20 block_cnt, +0x28 blocks (stride 0x1F8; +0xC8 obj_cnt, +0xD0 objs stride 0x2E0)
inline constexpr std::uint64_t WorldChrTaskManPtr    = 0x0553E870; // ChrTaskMan* written by WorldChrMan::Update (+0x240 = 5) during native bonfire reset
inline constexpr std::uint64_t WorldChrManPtr        = 0x0553E878; // +0x60 -> LocalPlayer, +0x20 block_cnt, +0x28 blocks (stride 0x160; +0xB8 cnt, +0xC0 entries stride 0x38), +0xA6C bonfire_reset_state
inline constexpr std::uint64_t WorldDecalManPtr      = 0x0553E928; // WorldDecalMan* (+0x10 block_cnt, +0x18 blocks array, stride 0x6E40)
inline constexpr std::uint64_t EnemyInsVtable        = 0x0538EBC0; // EnemyIns vtable (+0xB0=0x18BD0F0, +0x160=[+0x3B8] AiIns, +0x168=[+0x3C8] NpcParamHolder, +0x1A8->0, +0x3E0=0x18E75A0)
inline constexpr std::uint64_t PlayerInsVtable0      = 0x0538F310; // PlayerIns primary vtable (+0x168=0x19077A0 -> [+0x440] NpcParamHolder; +0x3C8 is AiIns*)
inline constexpr std::uint64_t PlayerInsVtable1      = 0x0538FA80; // PlayerIns secondary vtable (+0x168=0x19077A0 -> [+0x440] NpcParamHolder)
inline constexpr std::uint64_t EnemyInsNpcHolderOff  = 0x03C8u;    // EnemyIns::GetNpcParamHolder (0x018E8DA0): [rdi + 0x3C8]
inline constexpr std::uint64_t PlayerInsNpcHolderOff = 0x0440u;    // PlayerIns::GetNpcParamHolder (0x019077A0): [rdi + 0x440]
inline constexpr std::uint64_t GlobalStatePtr        = 0x05556678; // +0x08 warp req u8, +0x0C dest packed map, +0x10 dest bonfire_id
inline constexpr std::uint64_t NowLoadingOpenFlag    = 0x0556286B; // u8: 1 while NowLoading screen open, 0 closed (from bbport_fast_load.h)
inline constexpr std::uint64_t MenuManPtr            = 0x05562878; // SprjMenuMan* (+0x804 loading state: 0=off, 1=open, 2=shown, 3=closing)
inline constexpr std::uint64_t MenuSystemPtr         = 0x05580E38; // Active Scaleform dialog host (+0xA88 dlg_ptr, +0xB18 dlg_id)
inline constexpr std::uint64_t TalkListSsoStr0       = 0x0557F2C0; // Global SSO string 0 copied into TalkListEntry +0x20
inline constexpr std::uint64_t TalkListSsoStr1       = 0x0557F330; // Global SSO string 1 copied into TalkListEntry +0x28
inline constexpr std::uint64_t TalkListSsoStr2       = 0x0557F3A0; // Global SSO string 2 copied into TalkListEntry +0x30

// Core engine functions (PS4 SysV ABI)
inline constexpr std::uint64_t IsEventFlag           = 0x01399BF0; // u8(void* unused_or_mgr, s32 flag_id)
inline constexpr std::uint64_t SetEventFlag          = 0x013CFCC0; // void(void* event_flag_man, s32 flag_id, u8 value)
inline constexpr std::uint64_t GetEventFlagRange     = 0x013CFD80; // u32(void* event_flag_man, s32 base_flag, s32 bit_count)
inline constexpr std::uint64_t PushSpEffectAttackHit = 0x013D5310; // u8(void* attack_hit_list, void* victim_chr, s32 hp_delta) — sole caller 0x01A2FEFF (UpdateSpEffectHp)
inline constexpr std::uint64_t FindObjByEntityId     = 0x013C99E0; // void*(s32 entity_id) -> ObjIns*
inline constexpr std::uint64_t CreateOneShotSfx      = 0x01319E10; // void(void* unused, s32 eid, s32 dmy, s32 sfx_id) — EMEVD 2006[03]
inline constexpr std::uint64_t SetObjectHitEnable    = 0x013CA580; // u8(s32 entity_id, s32 enable) — EMEVD 2005[3] Havok collision toggle
inline constexpr std::uint64_t SetObjectModelEnable  = 0x013CABD0; // u8(s32 entity_id, s32 enable) — EMEVD 2005[3] model visibility toggle
inline constexpr std::uint64_t WarpByReturnPoint     = 0x013CDF30; // void(s32 return_point_id) -> EMEVD 2003[49]: ReturnPointParam lookup -> GlobalState +0x0C/+0x1538/+0x153C -> TriggerStageWarp
inline constexpr std::uint64_t TriggerStageWarp      = 0x013CDE30; // u8() -> triggers native map reload + storage refill + full heal
inline constexpr std::uint64_t OpenGenericDialog     = 0x016BEBF0; // void(void* generic_dlg_data, s32 dialog_type) -> Scaleform YES/NO dialog (CMD 1:17)
inline constexpr std::uint64_t RequestFullRecover    = 0x01337550; // void() -> sets *(GameDataMan + 0x70) = 1 (triggers PlayerIns::FullRecover 0x18FD460 on stage load)
inline constexpr std::uint64_t PlayerFullRecover     = 0x018FD460; // void(void* local_player) -> full HP, Stamina, Regain, status & debuff cure (works live!)
inline constexpr std::uint64_t ClearBloodBullets     = 0x014DBB70; // void() -> clears temporary Blood Bullets (0x40000385) before refill (0x19398D9)
inline constexpr std::uint64_t StorageAutoRefill     = 0x014DACE0; // void() -> refills Blood Vials, Quicksilver Bullets & auto-replenish Goods from Storage Box (+0x5B0) (0x19398DE)
inline constexpr std::uint64_t ForcePlayAnimation    = 0x013CBDD0; // void(s32 entity_id, s32 anim_id, s32 loop_flag, s32 wait_flag)
inline constexpr std::uint64_t ForcePlayAnimLoop     = 0x013CBFD0; // void(s32 entity_id, s32 anim_id, s32 unk0, s32 loop_bit) — EMEVD 2003[18], bypasses forced-anim lock
inline constexpr std::uint64_t ChrResetAnimation     = 0x013370F0; // void(void* unused, s32 entity_id) — sends L"Idle_wild" to ChrBehaviorModule
inline constexpr std::uint64_t ObjRestoreObject      = 0x015A11C0; // void(void* obj_ins) — EMEVD 2005[2] RestoreObject: restores HP, clears broken flags, frees debris, rebuilds intact mesh/Havok
inline constexpr std::uint64_t ChrInsSetDisable      = 0x018C6390; // void(void* chr_ins, u8 disable) — sets [chr+0x18]->[+0x20] bit 0, syncs Havok, clears blood/SFX
inline constexpr std::uint64_t EnemyInsRespawn       = 0x018E7900; // u8(void* enemy_ins, const float pos[4], const float rot[4], u8 reset_anim) — EnemyIns::vtable[+0x4B8] fallback
inline constexpr std::uint64_t RequestBonfireReset   = 0x01919900; // void(void* world_chr_man) — sets WorldChrMan +0xA6C = 1 (native 5-stage Dark Souls bonfire reset: MSB enemy recreate + SprjEmkSystem rest_behavior=1 restart + SprjEventFlagMan::OnRest)
inline constexpr std::uint64_t ChrWetClearBlood      = 0x01A52CC0; // void(void* chr_wet_aspect_mod) — destroys all temporary blood/wetness overlay nodes on [chr+0x2A8]
inline constexpr std::uint64_t PaintTargetClear      = 0x022106E0; // void(void* gx_paint_decal_target, u32 layer_mask) — enqueues cmdType=2 Clear on GXDecalManager (0xFFFF = all 16 blood/mud/ash layers)
inline constexpr std::uint64_t PaintDecalPerFramePtr = 0x0513ACBC; // s32 g_GXPaintDecalCountPerFrame (default=1, read by GXDecalManager::ExecutePaintDecalPass 0x0220B278)
inline constexpr std::uint64_t WorldDecalBlockClear  = 0x01A833E0; // void(void* decal_block) — unlinks & clears all floor/wall blood decals in a 0x6E40-stride WorldDecalMan block
inline constexpr std::uint64_t WorldDropManPtr       = 0x0553D6E0; // Global corpse/drop list manager dereferenced by ChrIns::Respawn (0x018CC080)
inline constexpr std::uint64_t WorldChrBonfireOff    = 0x0A6C;     // s32 state inside WorldChrMan: 0=idle, 1=quiesce&recreate -> 3=EMEVD restart -> 4 -> 5=unfreeze -> 0
inline constexpr std::uint64_t PlayerEquipHolderOff  = 0x04D0;     // EquipModelHolder* on PlayerIns (0x018F4228/0x018F8745): +0x08 primary ChrModelIns*, +0x28..+0xE0 24 attire/face/weapon slots
inline constexpr std::size_t   PlayerEquipSlotCount  = 24;         // Verified from EquipModelHolder::UpdateModels (0x01C9CD20) & PlayerIns::UpdateModel (0x018F8864)

// Inventory & Storage queries (verified from TalkESD F47 @ 0x203EA69)
inline constexpr std::uint64_t EquipInvGetItemCount  = 0x014D9310; // s32(void* equip_inv_data, u32 category_bits, s32 item_id)
inline constexpr std::uint64_t EquipRepoFindItemIdx  = 0x014D9E80; // s32(void* repo_inv_data, u32 category_bits, s32 item_id)
inline constexpr std::uint64_t CategoryBitsTable     = 0x049250E0; // u32[4] = {0x0, 0x10000000, 0x20000000, 0x40000000}

// TalkESD interpreter & native Scaleform menu dispatch (ZERO m21-only dependencies)
inline constexpr std::uint64_t TalkEnvVtable         = 0x0535AAE0; // EzStateTalkEnv vtable
inline constexpr std::uint64_t TalkEnvExecCommand    = 0x0203FFD0; // void(EzStateTalkEnv* rdi, EzStateEvent* rsi) — Bank-1 switch (0..87)
inline constexpr std::uint64_t TalkEnvCmdJumpTable   = 0x020442E0; // int32[88] relative jump table
inline constexpr std::uint64_t TalkEnvEvalFunc       = 0x0203AD60; // void(EzStateTalkEnv* rdi, EzStateVal* out, EzStateCall* call) — F0..F62
inline constexpr std::uint64_t TalkEnvFuncJumpTable  = 0x0203F3B4; // int32[63] relative jump table

// Native Scaleform menu factory helpers invoked inside TalkEnvExecCommand
inline constexpr std::uint64_t GetActiveMenuMask     = 0x0176B7E0; // u32() — non-zero bitmask when modal/talk menus are active
inline constexpr std::uint64_t IsMenuSystemReady     = 0x0176BFE0; // u8() — true when MenuSystemPtr (+0xA88/+0xB18) is valid
inline constexpr std::uint64_t TalkListPushEntry     = 0x01775720; // u8(void* menu_man_plus_eb0, const TalkListEntry*)
inline constexpr std::uint64_t LoadLocalizedString   = 0x01AE8CC0; // void(DlBasicString* out, s32 fmg_id, s32 text_id)
inline constexpr std::uint64_t OpenModalMenuCommon   = 0x01C4A520; // MenuHandle*(MenuHandle* out, const GuestStdFunction* fn1, const GuestStdFunction* fn2)
inline constexpr std::uint64_t OpenTalkListMenu      = 0x01C4A6D0; // MenuHandle*(MenuHandle* out) — opens default 5-slot commandlist.gfx (CMD 1:10)
inline constexpr std::uint64_t OpenTalkListMenuSized = 0x01C4A7B0; // MenuHandle*(MenuHandle* out) — auto-picks TalkChoice1/2/3 (1..3 items) or commandlist.gfx (4+ items)
inline constexpr std::uint64_t OpenWarpMenuInternal  = 0x01C4A8E0; // MenuHandle*(MenuHandle* out, void* menu_man_eb0, const DlBasicString* title, const char16_t* tag)
inline constexpr std::uint64_t ClearTalkListNotify   = 0x0207B720; // Called after clearing [MenuMan + 0xEB8] TalkListData (CMD 1:20)
inline constexpr std::uint64_t WarpMenuTagUtf16      = 0x049B486C; // L"WarpMenu" (UTF-16LE literal in .rodata)
inline constexpr std::uint64_t DlBasicStringEmptyPtr = 0x049D85F0; // Empty DLBasicString header ptr used by OpenTalkListMenu (0x1C4A6F0)
inline constexpr std::uint64_t DlDefaultAllocatorPtr = 0x05540670; // Global DLAllocator* singleton used by OpenTalkListMenu (0x1C4A6FB)

// Verified std::function functor vtables & factory VMAs for OpenModalMenuCommon (0x01C4A520)
// (extracted directly from TalkEnvExecCommand CMD 1:23/30/31/48/74/75/87 in eboot.bin v1.09).
inline constexpr std::uint64_t ModalFnPtrCreateVtbl  = 0x053495C0; // Invokes fn_ptr(out_shared_ptr, MenuSystem+0x48)
inline constexpr std::uint64_t ModalFnPtrFallbackVtbl = 0x0533AED0; // Invokes fallback_fn_ptr() if MenuSystem not ready
inline constexpr std::uint64_t ModalGemCreateVtbl    = 0x053494D0; // Payload u32: 0=BloodGem (gemequip), 1=MemoryAltar (bodygemequip)
inline constexpr std::uint64_t ModalGemFallbackVtbl  = 0x05349480; // Payload u32: 0=BloodGem, 1=MemoryAltar

inline constexpr std::uint64_t FactoryLevelUp        = 0x01BB7F60; // CMD 1:31 LevelUp (t210600.esd)
inline constexpr std::uint64_t FallbackLevelUp       = 0x01698550;
inline constexpr std::uint64_t FactoryFortifyWeapon  = 0x01BB9D00; // CMD 1:48 WeaponUpgrade (t210692.esd slot 1)
inline constexpr std::uint64_t FallbackFortifyWeapon = 0x01732B10;
inline constexpr std::uint64_t FactoryRepairWeapons  = 0x01BB9780; // CMD 1:23 inventory/Repair (t210692.esd slot 2)
inline constexpr std::uint64_t FallbackRepairWeapons = 0x0173C340;
inline constexpr std::uint64_t FactoryArcaneHaze     = 0x01BBA090; // CMD 1:87 inventory/ArcaneHaze (t210692.esd slot 4, no fallback)
inline constexpr std::uint64_t FactoryStorage        = 0x01BBA4F0; // CMD 1:30 depository/Storage (t210693.esd)
inline constexpr std::uint64_t FallbackStorage       = 0x0171F510;

// Verified struct field offsets
inline constexpr std::uint64_t GlobalStateLoadingOff = 0x08;       // u8 != 0 while loading screen active
inline constexpr std::uint64_t GlobalStateDestMapOff = 0x0C;       // u32 packed map ((area<<24)|(block<<16))
inline constexpr std::uint64_t GlobalStateModeOff    = 0x1538;     // u32 ReturnPointParam mode (1 or 2)
inline constexpr std::uint64_t GlobalStateSpawnOff   = 0x153C;     // u64 (arrival_anim_id<<32) | spawn_entity_id

inline constexpr std::uint64_t GenericDlgTextIdOff   = 0x00;       // s32 FMG 30 text ID inside *(MenuMan + 0xD08)
inline constexpr std::uint64_t GenericDlgOpenFlagOff = 0x10;       // u8 pending/open flag
inline constexpr std::uint64_t GenericDlgResultOff   = 0x18;       // s32 button result (1=YES, 2=NO; read by F22 @ 0x203BB2A)

inline constexpr std::uint64_t PgdPtrOff             = 0x08;       // GameDataMan +0x08 -> PlayerGameData*
inline constexpr std::uint64_t PgdInsightOff         = 0x84;       // s32 current Insight
inline constexpr std::uint64_t PgdEchoesOff          = 0x94;       // s32 current Blood Echoes
inline constexpr std::uint64_t PgdEquipGameDataOff   = 0x1D0;      // EquipGameData embedded block
inline constexpr std::uint64_t PgdInventoryDataOff   = 0x328;      // EquipInventoryData embedded block (arg0 of 0x14D9310)
inline constexpr std::uint64_t PgdRepositoryPtrOff   = 0x5B0;      // Storage Box EquipInventoryData* (arg0 of 0x14D9E80)

inline constexpr std::uint64_t MenuManWarpResultOff  = 0x228;      // s32 (1 == confirmed warp; from 0x13333E0)
inline constexpr std::uint64_t MenuManLoadingStateOff = 0x804;     // u32 (0=off, 1=opening, 2=shown, 3=closing; from bbport_fast_load.h)
inline constexpr std::uint64_t MenuManTalkListOff    = 0xEB0;      // TalkList holder passed to TalkListPushEntry & OpenWarpMenuInternal
inline constexpr std::uint64_t MenuManTalkListPtrOff = 0xEB8;      // TalkListData* vector container (cleared by CMD 1:20)
inline constexpr std::uint64_t MenuManTalkResultOff  = 0xEC0;      // s32 selected TalkList slot (-1/0 = cancelled; from F23 @ 0x203BB5D)
inline constexpr std::uint64_t MenuManTalkEntityOff  = 0xEC8;      // s32 active TalkEntity ID (-1 default)
inline constexpr std::uint64_t MenuManBossGaugeOff   = 0x165C;     // s32 active boss ChrIns handle (3 slots, stride 0x14; from SetBossGauge 0x1336C80)
inline constexpr std::uint64_t MenuSysActiveDlgOff   = 0xA88;      // u64 active dialog ptr matched against MenuHandle::dlg_ptr
inline constexpr std::uint64_t MenuSysActiveIdOff    = 0xB18;      // u64 active dialog instance id matched against MenuHandle::dlg_id

inline constexpr std::uint32_t ActiveMenuBlockMask   = 0xEFFFFB33u; // Tested by CMD 1:10 & CMD 1:41 before opening TalkList/WarpMenu
inline constexpr std::uint32_t AnyTalkMenuOpenMask   = 0x7FFFF77Fu; // Tested by F59 (0x203F1E6)
inline constexpr std::int32_t  WarpTitleFmgId        = 0xC9;        // 201 (SP_OneLineHelp)
inline constexpr std::int32_t  WarpTitleTextId       = 0x3AD68;     // "Select location to awaken in."
inline constexpr std::int32_t  MoonPhaseFlagBase     = 0x2648;      // 3-bit range queried by AddTalkListData for lamp thumbnail phase

inline constexpr std::uint32_t PackedMapHuntersDream = 0x15000000u; // m21_00_00_00
inline constexpr std::uint32_t PackedMapChaliceArea  = 0x1D000000u; // m29_xx_xx_xx (area == 29)
inline constexpr std::uint32_t CategoryGoodsBits     = 0x40000000u; // CategoryBitsTable[3] = Goods
inline constexpr std::int32_t  LocalPlayerEntityId   = 10000;       // 0x2710

// NpcParam & MSB Enemy Part layout (verified from gameparam.parambnd.dcx & eboot.bin 0x0190D515..0x0190D64C,
// 0x018D0C6D, 0x018DAD0A, 0x018DAE25, 0x0190E32D, 0x0190E450, 0x0190E57D, 0x01915449)
inline constexpr std::size_t   NpcParamRowSize             = 0x184u;      // 388-byte NpcParam row stride (6,064 rows)
inline constexpr std::uint64_t NpcParamTypeOff             = 0x12Eu;      // u8 npcType (0=Normal, 1=Boss, 2=Special/Talk NPC)
inline constexpr std::uint64_t NpcParamTeamOff             = 0x12Fu;      // u8 teamType (23..25 = hostile enemies)
inline constexpr std::uint64_t NpcParamBonfireFlagsOff     = 0x145u;      // u32 flags; bit 25 = isSkipBonfireReset
inline constexpr std::uint32_t NpcParamSkipBonfireResetBit = 0x02000000u; // Checked at all 7 WorldChrMan/ResetEnemySet sites
inline constexpr std::uint64_t WorldChrBlockMapPtrOff      = 0x08u;       // WorldChrMan block +0x08 -> MapBlock*
inline constexpr std::uint64_t MapBlockMsbResOff           = 0x38u;       // MapBlock +0x38 -> MsbRes*
inline constexpr std::uint64_t MsbResHeaderOff             = 0x88u;       // MsbRes +0x88 -> u32 version header
inline constexpr std::uint64_t MsbResEnemyPartCntOff       = 0x298u;      // s32 MSB enemy part count (1:1 with block enemy slots)
inline constexpr std::uint64_t MsbResEnemyPartsOff         = 0x2A0u;      // u64* MSB enemy part pointer table
inline constexpr std::uint64_t MsbPartEntityDataOffV3      = 0xB0u;       // MSB ver >= 3 Part +0xB0 -> EntityData* (+0x00 s32 entity_id)
inline constexpr std::uint64_t MsbPartEntityDataOffV2      = 0x68u;       // MSB ver < 3  Part +0x68 -> EntityData* (+0x00 s32 entity_id)

} // namespace Vma

// ============================================================================
// 2. Verified TalkESD Bank-1 Command IDs & Condition Function IDs
// ============================================================================
namespace TalkCmd {
inline constexpr std::int32_t ShowTalkList          = 10; // commandlist.gfx (0x204047F)
inline constexpr std::int32_t SetEventFlag          = 11; // SetEventFlag(flag, val) (0x20405A0 -> 0x13CFCC0)
inline constexpr std::int32_t OpenGenericDialog     = 17; // Info / confirm / missing-tool dialog (0x2040724)
inline constexpr std::int32_t CloseGenericDialog    = 18; // Force-close generic dialog
inline constexpr std::int32_t AddTalkListData       = 19; // AddTalkListData(slot, fmg30_id, req_flag) (0x204077E)
inline constexpr std::int32_t ClearTalkListData     = 20; // ClearTalkListData() (0x2040812)
inline constexpr std::int32_t OpenRepair            = 23; // inventory/Repair Weapons (t210692.esd slot 2, 0x2040905)
inline constexpr std::int32_t OpenRepository        = 30; // depository.gfx Storage (t210693.esd, 0x2040A76)
inline constexpr std::int32_t OpenLevelUp           = 31; // LevelUp Channel Blood Echoes (t210600.esd, 0x2040B4E)
inline constexpr std::int32_t OpenWarpMenu          = 41; // WarpMenu Travel (0x2040E12)
inline constexpr std::int32_t OpenWeaponUpgrade     = 48; // WeaponUpgrade Fortify Weapon (t210692.esd slot 1, 0x2041105)
inline constexpr std::int32_t OpenGemEquip          = 74; // gemequip.gfx Blood Gem Fortification (0x20418F1)
inline constexpr std::int32_t OpenBodyGemEquip      = 75; // bodygemequip.gfx Memory Altar Caryll Runes (0x20419F7)
inline constexpr std::int32_t OpenArcaneHaze        = 87; // Arcane Haze Extraction (0x2042121)
} // namespace TalkCmd

namespace TalkFunc {
inline constexpr std::int32_t GetEventFlag          = 15; // 0x203B810 -> IsEventFlag(0x1399BF0)
inline constexpr std::int32_t GetTalkListResult     = 23; // 0x203BB4B -> *(MenuMan + 0xEC0)
inline constexpr std::int32_t IsGoodsOwned          = 47; // 0x203C354 -> EquipInvGetItemCount(0x14D9310)
inline constexpr std::int32_t IsMenuOpen            = 59; // 0x203C75D
} // namespace TalkFunc

// ============================================================================
// 3. Verified Goods IDs, Progression Flags & Player Animations (c0000)
// ============================================================================
namespace GoodsId {
inline constexpr std::int32_t GestureSitDown        = 821;  // "Sit Down" gesture (EquipParamGoods)
inline constexpr std::int32_t QuicksilverBullet     = 900;  // 0x40000384
inline constexpr std::int32_t BloodVial             = 1000; // 0x400003E8
inline constexpr std::int32_t BoldHuntersMark       = 1400;
inline constexpr std::int32_t WorkshopHazeExtractor = 4102; // Unlocks Arcane Haze Extraction
inline constexpr std::int32_t BloodGemWorkshopTool  = 4103; // Unlocks Blood Gem Fortification
inline constexpr std::int32_t RuneWorkshopTool      = 4104; // Unlocks Memory Altar (Caryll Runes)
} // namespace GoodsId

namespace ProgFlag {
// Verified from m21_00_00_00.emevd.dcx EV 12100110:
// Set permanently once the Hunter has ever reached >= 1 Insight and awakened the Plain Doll.
// Exact progression gate for Level Up:
//   (current_insight >= 1) || IsEventFlag(DollAwakenedGlobal) || IsEventFlag(DollAwakenedDream)
inline constexpr std::int32_t FirstDreamVisit       = 9401;     // If ON, EV 7200 warps to 2102962
inline constexpr std::int32_t DollAwakenedGlobal    = 9404;     // Set when Insight >= 1 in m21 EV 12100110
inline constexpr std::int32_t DollAwakenedDream     = 12100105; // Mirror flag set alongside 9404

// Mirrored workshop tool flags in m21 (canonical check is GoodsId via EquipInvGetItemCount):
inline constexpr std::int32_t BloodGemToolSeen      = 72100200;
inline constexpr std::int32_t HazeExtractorSeen     = 72100201;
inline constexpr std::int32_t RuneToolSeen          = 72100202;
} // namespace ProgFlag

namespace AnimId {
// Verified from common.emevd.dcx EV 7100 / EV 7200 and m21_00_00_00.emevd.dcx EV 12100112:
inline constexpr std::int32_t LightLampFirst        = 101170; // 0x18B32 (EV 7100: original unlit lamp awakening)
inline constexpr std::int32_t ReturnToDreamKneel    = 101160; // EV 7200: kneeling/touching lit lamp + silver mist dissolve
inline constexpr std::int32_t WarpKneelDissolve     = 101160; // Alias for EV 7200 warp departure animation
inline constexpr std::int32_t RestKneelLoopStart    = 101270; // EV 12100112: Hunter raises glowing hand (1.833s)
inline constexpr std::int32_t RestKneelLoopHold     = 101271; // c0000.hks Event101271: Calm settled holding-hand loop (2.167s)
inline constexpr std::int32_t RestKneelStandUp      = 101272; // EV 12100112: Smooth lower-hand / stand-up (1.333s)
inline constexpr std::int32_t RestKneelAltStart     = 101280; // EV 12100112: Alternate kneel pose
inline constexpr std::int32_t RestKneelAltStandUp   = 101282; // EV 12100112: Smooth stand-up from 101280
} // namespace AnimId

namespace SfxId {
inline constexpr std::int32_t LampWarpWisps         = 100320; // Vanilla EV 7200 rising silver light wisps (dmy=100)
inline constexpr std::int32_t LampWarpDummyPoly     = 100;
} // namespace SfxId

// ============================================================================
// 4. Verified Localized Native FMG 30 IDs (menu.msgbnd.dcx — All 15 Languages)
// ============================================================================
namespace Fmg30 {
inline constexpr std::int32_t LightLamp             = 70011000; // "Light lamp"
inline constexpr std::int32_t ReturnToHuntersDream  = 70011001; // "Return to the Hunter's Dream"
inline constexpr std::int32_t ReturnToDreamConfirm  = 10010713; // "Return to the Hunter's Dream?"
inline constexpr std::int32_t HuntersDream          = 70002100; // "Hunter's Dream"
inline constexpr std::int32_t ChannelBloodEchoes    = 15000100; // "Channel Blood Echoes"
inline constexpr std::int32_t Workshop              = 70000001; // "Workshop"
inline constexpr std::int32_t FortifyWeapon         = 15000110; // "Fortify Weapon"
inline constexpr std::int32_t BloodGemFortification = 15000111; // "Blood Gem Fortification"
inline constexpr std::int32_t RepairWeapons         = 15000120; // "Repair Weapons"
inline constexpr std::int32_t ArcaneHaze            = 10011050; // "Arcane Haze"
inline constexpr std::int32_t MemoryAltar           = 70000008; // "Memory Altar"
inline constexpr std::int32_t Storage               = 70000000; // "Storage"
inline constexpr std::int32_t Leave                 = 15000005; // "Leave"
inline constexpr std::int32_t MissingWorkshopTool   = 10011070; // "The workshop tool required for this task is missing."
inline constexpr std::int32_t NoPlaceToAwaken       = 10011100; // "No place to awaken."
inline constexpr std::int32_t AwakenPrompt          = 10011110; // "Awaken at a selected location in Yharnam."
inline constexpr std::int32_t AwakeningHeadstone    = 70010110; // "Awakening Headstone" (compact localized Travel label)

// Custom synthetic FMG 30 IDs intercepted in MsgLookup (0x00F6F340) for port-added lamp menu items.
inline constexpr std::int32_t CustomBack            = 79990001; // "Back" / "Назад"

// 5 Hunter's Dream Headstones (used as Travel sub-categories)
inline constexpr std::array<std::int32_t, 5> HeadstoneNames = {
    70010100, // 0: Yharnam Headstone
    70010101, // 1: Frontier Headstone
    70010102, // 2: Unseen Headstone
    70010103, // 3: Nightmare Headstone
    70010104, // 4: Hunter's Nightmare Headstone (Old Hunters DLC)
};
} // namespace Fmg30

struct HeadstoneInfo {
    std::int32_t fmg30_id;
    const char*  name_en;
    const char*  name_ru;
    const char*  short_en;
    const char*  short_ru;
};

inline constexpr std::array<HeadstoneInfo, 5> kHeadstones = {{
    {70010100, "Yharnam Headstone",           "Ярнамский Надгробный Камень",         "Yharnam",    "Ярнам"},
    {70010101, "Frontier Headstone",          "Граничный Надгробный Камень",         "Frontier",   "Граница"},
    {70010102, "Unseen Headstone",            "Невидимый Надгробный Камень",         "Unseen",     "Невидимый"},
    {70010103, "Nightmare Headstone",         "Кошмарный Надгробный Камень",         "Nightmare",  "Кошмар"},
    {70010104, "Hunter's Nightmare Headstone","Кошмарный Надгробный Камень охотника","DLC",        "DLC"},
}};

// ============================================================================
// 5. Complete Verified 44-Lamp Table (Base Game + Old Hunters DLC)
// ============================================================================
// Every overworld lamp ESD obeys the exact mathematical invariants (verified 44/44 from m21 EV 12107000):
//   unlock_flag      = 10007810 + map_id * 10000 + lamp_idx * 20
//   trigger_flag     = 70000100 + map_id * 10000 + lamp_idx   (lit lamp interact -> EV 7200)
//   first_light_flag = 70000200 + map_id * 10000 + lamp_idx   (unlit lamp interact -> EV 7100)
//   bonfire_id       = map_id * 10000 + 2950 + lamp_idx       (warp spawn point ID for 2003[49] / WarpNextStage_Bonfire)
// Official EN & RU names extracted directly from dvdroot_ps4/msg/{engus,rusru}/menu.msgbnd.dcx FMG 30.
struct LampEntry {
    std::uint8_t  headstone;   // 0..4 (index into Fmg30::HeadstoneNames / kHeadstones)
    std::uint8_t  slot;        // TalkList slot within headstone
    std::uint16_t map_id;      // 3-digit area*10 + block (e.g. 241 = m24_01)
    std::uint8_t  lamp_idx;    // 0..3 lamp index within map_id
    std::int32_t  fmg30_id;    // Localized lamp name in menu.msgbnd FMG 30
    std::int32_t  unlock_flag; // Permanent EventFlag set when lamp is lit
    std::int32_t  trig_flag;   // Trigger EventFlag set by lit-lamp ESD -> EV 7200
    std::int32_t  bonfire_id;  // Native WarpNextStage_Bonfire spawn destination ID (XXY295Z)
    std::int32_t  dream_dest;  // Corresponding Hunter's Dream arrival bonfire ID (2102950..2102953)
    const char*   name_en;     // Official English lamp name (FMG 30)
    const char*   name_ru;     // Official Russian lamp name (FMG 30)
};

inline constexpr std::int32_t kDreamFirstVisitBonfireId = 2102962;
inline constexpr std::int32_t kDreamDefaultBonfireId    = 2102950;

inline constexpr std::array<LampEntry, 44> kLamps = {{
    // Headstone 0: Yharnam Headstone (12 lamps)
    {0,  1, 241, 0, 70002410, 12417810, 72410100, 2412950, 2102950, "1st Floor Sickroom",        "Палата на 1-м этаже"},
    {0,  2, 241, 1, 70002411, 12417830, 72410101, 2412951, 2102950, "Central Yharnam",           "Центральный Ярнам"},
    {0,  3, 241, 2, 70002412, 12417850, 72410102, 2412952, 2102950, "Great Bridge",              "Большой мост"},
    {0,  4, 241, 3, 70002413, 12417870, 72410103, 2412953, 2102950, "Tomb of Oedon",             "Гробница Идон"},
    {0,  5, 240, 0, 70002400, 12407810, 72400100, 2402950, 2102950, "Cathedral Ward",            "Соборный округ"},
    {0,  6, 240, 1, 70002401, 12407830, 72400101, 2402951, 2102950, "Grand Cathedral",           "Главный собор"},
    {0,  7, 242, 0, 70002420, 12427810, 72420100, 2422950, 2102950, "Upper Cathedral Ward",      "Верхний Соборный округ"},
    {0,  8, 242, 2, 70002422, 12427850, 72420102, 2422952, 2102950, "Lumenflower Gardens",       "Сады светящихся цветов"},
    {0,  9, 242, 1, 70002421, 12427830, 72420101, 2422951, 2102950, "Altar of Despair",          "Алтарь Отчаяния"},
    {0, 10, 230, 0, 70002300, 12307810, 72300100, 2302950, 2102950, "Old Yharnam",               "Старый Ярнам"},
    {0, 11, 230, 1, 70002301, 12307830, 72300101, 2302951, 2102950, "Church of the Good Chalice","Церковь Доброй чаши"},
    {0, 12, 230, 2, 70002302, 12307850, 72300102, 2302952, 2102950, "Graveyard of the Darkbeast","Кладбище Черного чудовища"},

    // Headstone 1: Frontier Headstone (6 lamps)
    {1,  1, 220, 0, 70002200, 12207810, 72200100, 2202950, 2102951, "Hemwick Charnel Lane",      "Молельный переулок Хемвик"},
    {1,  2, 220, 1, 70002201, 12207830, 72200101, 2202951, 2102951, "Witch's Abode",             "Обитель ведьмы"},
    {1,  3, 270, 0, 70002700, 12707810, 72700100, 2702950, 2102951, "Forbidden Woods",           "Запретный лес"},
    {1,  4, 270, 1, 70002701, 12707830, 72700101, 2702951, 2102951, "Forbidden Grave",           "Запретная могила"},
    {1,  5, 320, 0, 70003200, 13207810, 73200100, 3202950, 2102951, "Byrgenwerth",               "Бюргенверт"},
    {1,  6, 320, 2, 70003202, 13207850, 73200102, 3202952, 2102951, "Moonside Lake",             "Озеро лунного отражения"},

    // Headstone 2: Unseen Headstone (8 lamps)
    {2,  1, 280, 0, 70002800, 12807810, 72800100, 2802950, 2102952, "Yahar'gul, Unseen Village", "Яаарг'ул, духовная деревня"},
    {2,  2, 280, 1, 70002801, 12807830, 72800101, 2802951, 2102952, "Advent Plaza",              "Площадь Пришествия"},
    {2,  3, 280, 2, 70002802, 12807850, 72800102, 2802952, 2102952, "Hypogean Gaol",             "Подземная тюрьма"},
    {2,  4, 250, 0, 70002500, 12507810, 72500100, 2502950, 2102952, "Forsaken Castle Cainhurst", "Покинутый замок Кейнхёрст"},
    {2,  5, 250, 2, 70002502, 12507850, 72500102, 2502952, 2102952, "Logarius' Seat",            "Место Логариуса"},
    {2,  6, 250, 1, 70002501, 12507830, 72500101, 2502951, 2102952, "Vileblood Queen's Chamber", "Зал Королевы Нечистокровных"},
    {2,  7, 211, 0, 70002110, 12117810, 72110100, 2112950, 2102952, "Abandoned Old Workshop",    "Старая заброшенная мастерская"},
    {2,  8, 280, 3, 70002803, 12807870, 72800103, 2802953, 2102953, "Yahar'gul Chapel",          "Часовня Яаар'гул"},

    // Headstone 3: Nightmare Headstone (8 lamps)
    {3,  1, 320, 1, 70003201, 13207830, 73200101, 3202951, 2102953, "Lecture Building",          "Лекционный корпус"},
    {3,  2, 320, 3, 70003203, 13207870, 73200103, 3202953, 2102953, "Lecture Building 2nd Floor","Лекционный корпус, 2-ой этаж"},
    {3,  3, 330, 0, 70003300, 13307810, 73300100, 3302950, 2102953, "Nightmare Frontier",        "Граница кошмара"},
    {3,  4, 330, 1, 70003301, 13307830, 73300101, 3302951, 2102953, "Amygdala's Chamber",        "Зал Амигдалы"},
    {3,  5, 260, 0, 70002600, 12607810, 72600100, 2602950, 2102953, "Nightmare of Mensis",       "Кошмар Менсиса"},
    {3,  6, 260, 2, 70002602, 12607850, 72600102, 2602952, 2102953, "Mergo's Loft: Middle",      "Хоры Мерго: Средний ур-нь"},
    {3,  7, 260, 1, 70002601, 12607830, 72600101, 2602951, 2102953, "Wet Nurse's Lunarium",      "Лунарий Кормилицы Мерго"},
    {3,  8, 260, 3, 70002603, 12607870, 72600103, 2602953, 2102953, "Mergo's Loft: Base",        "Хоры Мерго: Нижний ур-нь"},

    // Headstone 4: Hunter's Nightmare Headstone (Old Hunters DLC, 10 lamps)
    {4,  9, 340, 0, 70003400, 13407810, 73400100, 3402950, 2102953, "Hunter's Nightmare",        "Кошмар охотника"},
    {4, 10, 340, 1, 70003401, 13407830, 73400101, 3402951, 2102953, "Nightmare Church",          "Церковь кошмара"},
    {4, 11, 340, 2, 70003402, 13407850, 73400102, 3402952, 2102953, "Underground Corpse Pile",   "Подземная куча трупов"},
    {4, 12, 340, 3, 70003403, 13407870, 73400103, 3402953, 2102953, "Nightmare Grand Cathedral", "Главный собор кошмара"},
    {4, 13, 350, 0, 70003500, 13507810, 73500100, 3502950, 2102953, "Research Hall",             "Зал исследований"},
    {4, 14, 350, 1, 70003501, 13507830, 73500101, 3502951, 2102953, "Lumenwood Garden",          "Сад светящегося дерева"},
    {4, 15, 350, 2, 70003502, 13507850, 73500102, 3502952, 2102953, "Astral Clocktower",         "Астральная часовая башня"},
    {4, 16, 360, 0, 70003600, 13607810, 73600100, 3602950, 2102953, "Fishing Hamlet",            "Рыбацкая деревня"},
    {4, 17, 360, 1, 70003601, 13607830, 73600101, 3602951, 2102953, "Lighthouse Hut",            "Хижина рядом с маяком"},
    {4, 18, 360, 2, 70003602, 13607850, 73600102, 3602952, 2102953, "Coast",                     "Побережье"},
}};

// ============================================================================
// 6. Compile-Time Formula Verification & Pure Lookup Helpers
// ============================================================================
constexpr bool VerifyAllLampInvariants() noexcept {
    for (std::size_t i = 0; i < kLamps.size(); ++i) {
        const auto& l = kLamps[i];
        const std::int32_t m = static_cast<std::int32_t>(l.map_id);
        const std::int32_t idx = static_cast<std::int32_t>(l.lamp_idx);
        if (l.headstone >= Fmg30::HeadstoneNames.size()) return false;
        if (l.unlock_flag != 10007810 + m * 10000 + idx * 20) return false;
        if (l.trig_flag != 70000100 + m * 10000 + idx) return false;
        if (l.bonfire_id != m * 10000 + 2950 + idx) return false;
        for (std::size_t j = i + 1; j < kLamps.size(); ++j) {
            if (kLamps[j].trig_flag == l.trig_flag) return false;
            if (kLamps[j].unlock_flag == l.unlock_flag) return false;
            if (kLamps[j].bonfire_id == l.bonfire_id) return false;
        }
    }
    return true;
}
static_assert(VerifyAllLampInvariants(), "kLamps table invariant mismatch");

constexpr const LampEntry* FindLampByTriggerFlag(std::int32_t flag_id) noexcept {
    for (const auto& l : kLamps) {
        if (l.trig_flag == flag_id) return &l;
    }
    return nullptr;
}

constexpr const LampEntry* FindLampByBonfireId(std::int32_t bonfire_id) noexcept {
    for (const auto& l : kLamps) {
        if (l.bonfire_id == bonfire_id) return &l;
    }
    return nullptr;
}

// Chalice Dungeon lamps (t290110..t290119.esd in m29_00_00_00):
// Uses identical ESD formula with map_id = 290:
//   trigger_flag    = 72900100..72900109
//   return_point_id = 2902950..2902959 (verified in ReturnPointParam.param)
constexpr bool IsChaliceLampTriggerFlag(std::int32_t flag_id) noexcept {
    return flag_id >= 72900100 && flag_id <= 72900109;
}

constexpr std::int32_t ChaliceReturnPointIdFromTrigger(std::int32_t flag_id) noexcept {
    return 2902950 + (flag_id - 72900100);
}

// Returns true iff flag_id is ANY already-lit lamp trigger (overworld or Chalice).
// Never matches unlit first-light flags (70000200 + map_id * 10000 + idx).
constexpr bool IsAnyLitLampTriggerFlag(std::int32_t flag_id) noexcept {
    return FindLampByTriggerFlag(flag_id) != nullptr || IsChaliceLampTriggerFlag(flag_id);
}

// ============================================================================
// 7. Verified Native Menu Struct Layouts (eboot.bin v1.09)
// ============================================================================
// Exact 64-byte POD pushed via TalkListPushEntry (0x1775720) — matches CMD(1:19).
struct alignas(8) TalkListEntry {
    std::int32_t fmg_id      = -1;   // +0x00 FMG 30 localized text ID
    std::int32_t slot_id     = -1;   // +0x04 Returned in MenuMan +0xEC0 on confirm
    std::int32_t unk_08      = 0;    // +0x08
    std::int32_t unk_0c      = 0;    // +0x0C
    std::int32_t unk_10      = 0;    // +0x10
    std::int32_t param_14    = 1000; // +0x14 (0x3E8)
    std::int32_t param_18    = 500;  // +0x18 (0x1F4)
    std::int32_t unk_1c      = 0;    // +0x1C
    const void*  sso_ptr_0   = nullptr; // +0x20 resolved ptr from 0x557F2C0
    const void*  sso_ptr_1   = nullptr; // +0x28 resolved ptr from 0x557F330
    const void*  sso_ptr_2   = nullptr; // +0x30 resolved ptr from 0x557F3A0
    std::int32_t warp_tex_id = 0;    // +0x38 ((fmg_id % 10000) * 10 + moon_phase_variant)
    std::int32_t pad_3c      = 0;    // +0x3C
};
static_assert(sizeof(TalkListEntry) == 0x40, "TalkListEntry must be 64 bytes");

// Exact 24-byte dialog handle returned by OpenTalkListMenu / OpenWarpMenuInternal.
struct alignas(8) MenuHandle {
    std::uint64_t unk_00  = 0; // +0x00
    std::uint64_t dlg_ptr = 0; // +0x08 matched against [MenuSystem + 0xA88]
    std::uint64_t dlg_id  = 0; // +0x10 matched against [MenuSystem + 0xB18]
};
static_assert(sizeof(MenuHandle) == 0x18, "MenuHandle must be 24 bytes");

// Exact 64-byte DLBasicString constructed by LoadLocalizedString (0x1AE8CC0).
struct alignas(8) DlBasicString {
    const void*   c_str_ptr = nullptr; // +0x00
    std::uint64_t pad_08    = 0;       // +0x08
    union {
        char16_t inline_buf[8];
        void*    heap_ptr;
    } storage{};                       // +0x10
    std::uint64_t length    = 0;       // +0x20
    std::uint64_t capacity  = 7;       // +0x28 (>= 8 => heap_ptr allocated via allocator)
    void*         allocator = nullptr; // +0x30 DLAllocator* (free via vtbl[+0x70])
    std::uint8_t  flag      = 1;       // +0x38
    std::uint8_t  pad_39[7]{};         // +0x39
};
static_assert(sizeof(DlBasicString) == 0x40, "DlBasicString must be 64 bytes");

// Computes Bloodborne's exact warpmenu.gfx preview thumbnail ID from moon phase range 0x2648.
constexpr std::int32_t ComputeWarpTexId(std::int32_t fmg30_id, std::uint32_t moon_bits) noexcept {
    std::int32_t variant = 0;
    if (moon_bits == 7u) {
        variant = 3;
    } else if (moon_bits == 6u) {
        variant = 2;
    } else if (moon_bits == 4u) {
        variant = 1;
    }
    return (fmg30_id % 10000) * 10 + variant;
}

// ============================================================================
// 7b. Boss & NPC Bonfire-Reset Protection Helpers (Host-Testable Pure Logic)
// ============================================================================
// Identifies non-boss hostile Chalice Dungeon enemies (`m29` / `is_chalice == true`) whose stock
// NpcParam.param row sets `isSkipBonfireReset = 1` (+0x145 bit 25) even though they respawn on
// normal map reloads / Bold Hunter's Mark:
//   - Chalice Hunters: base IDs 7000..7210 and floor-prefixed X00007000..X00007210 (e.g. Bone Ash
//     Hunter 7060/100007060 in cummmfpk, Church/Cainhurst/Madman hunters — when NOT a boss).
//   - Regular Pthumerian twin-blade / staff mobs: 10305005/10305015 & X10305005/X10305015.
// Strictly excludes bosses (`is_active_boss || is_emevd_boss || npc_type != 0`), Silverbeast
// lightning dummies (511100/10511100), Wandering Madness (118000..119999/330099), talk/dummy NPCs
// (900000..999999), and ALL story/DLC maps (`!is_chalice`, keeping Djura/Henryk/Bloody Crow/
// Alfred/Brador 100% protected).
// Maps a WorldChrMan slot vtable to its verified NpcParamHolder* offset during native bonfire reset:
//  - EnemyIns (0x0538EBC0): +0x3C8 on all maps.
//  - Non-local PlayerIns (0x0538F310 / 0x0538FA80): +0x440 strictly inside Chalice Dungeons
//    (humanoid c0000 Chalice Hunters such as Bone Ash Hunter 7040 in cummmfpk).
//  - Local player and all overworld/DLC PlayerIns (Alfred, Djura, Henryk, Bloody Crow, Simon,
//    Brador): 0 (never touched).
constexpr std::uint64_t ResolveBonfireNpcHolderOffset(std::uint64_t vtbl,
                                                      std::uint64_t enemy_vtbl,
                                                      std::uint64_t player_vtbl0,
                                                      std::uint64_t player_vtbl1,
                                                      bool is_chalice,
                                                      bool is_local_player) noexcept {
    if (is_local_player || vtbl == 0u) {
        return 0u;
    }
    if (vtbl == enemy_vtbl) {
        return Vma::EnemyInsNpcHolderOff;
    }
    // Protect non-local PlayerIns (c0000 human NPCs & one-time story/DLC Hunter invaders such as
    // the 2 Research Hall Church Hunters 3500931/3500932, Bloody Crow, Henryk, Djura, Yahar'gul
    // hunters) in ALL maps, while Chalice Hunters still respawn via IsChaliceRespawnableSkipEnemy.
    (void)is_chalice;
    if (vtbl == player_vtbl0 || vtbl == player_vtbl1) {
        return Vma::PlayerInsNpcHolderOff;
    }
    return 0u;
}

constexpr bool IsChaliceRespawnableSkipEnemy(std::int32_t npc_param_id,
                                             std::uint8_t npc_type,
                                             std::uint8_t npc_team,
                                             std::int32_t chr_team,
                                             bool is_active_boss,
                                             bool is_emevd_boss,
                                             bool is_chalice) noexcept {
    if (!is_chalice || is_active_boss || is_emevd_boss || npc_type != 0u || npc_param_id < 0) {
        return false;
    }
    const bool is_hostile_team =
        (npc_team >= 23u && npc_team <= 25u) && (chr_team >= 23 && chr_team <= 25);
    if (!is_hostile_team) {
        return false;
    }
    const std::int32_t mod100m = npc_param_id % 100000000;
    const bool is_chalice_hunter = (mod100m >= 7000 && mod100m <= 7210);
    const std::int32_t mod10m = npc_param_id % 10000000;
    const bool is_chalice_pthumerian_mob = (mod10m == 305005 || mod10m == 305015);
    return is_chalice_hunter || is_chalice_pthumerian_mob;
}

// Protects all bosses (active boss gauge, EMEVD-referenced story/DLC/Chalice bosses including
// the 105 Chalice boss NpcParams that have npcType == 0 & isSkipBonfireReset == 0 such as
// Merciless Watchers, Watchdog, Keeper, and Brainsucker), special/talk NPCs, Wandering Madness,
// and dummy/human NPCs from native ResetEnemySet / fallback respawn (while allowing non-boss
// hostile Chalice Hunters & Pthumerian mobs inside Chalices to respawn cleanly).
constexpr bool ShouldProtectEnemyFromBonfireReset(std::int32_t npc_param_id,
                                                  std::uint8_t npc_type,
                                                  std::uint8_t npc_team,
                                                  std::int32_t chr_team,
                                                  bool is_active_boss,
                                                  bool is_emevd_boss = false,
                                                  bool is_chalice = false) noexcept {
    if (is_active_boss || is_emevd_boss || npc_type != 0u) {
        return true;
    }
    if (IsChaliceRespawnableSkipEnemy(npc_param_id, npc_type, npc_team, chr_team,
                                      is_active_boss, is_emevd_boss, is_chalice)) {
        return false;
    }
    const bool is_hostile_team =
        (npc_team >= 23u && npc_team <= 25u) && (chr_team >= 23 && chr_team <= 25);
    const bool is_wandering_madness =
        (npc_param_id >= 118000 && npc_param_id <= 119999) || npc_param_id == 330099;
    const bool is_dummy_or_human_npc =
        npc_param_id < 10000 || (npc_param_id >= 900000 && npc_param_id < 1000000);
    const bool is_orphan_spirit = (npc_param_id == 455000);
    return !is_hostile_team || is_wandering_madness || is_dummy_or_human_npc || is_orphan_spirit;
}

struct EmevdBufferView {
    const std::uint8_t* data = nullptr;
    std::size_t         size = 0;
};

struct EmevdArgInstanceView {
    std::uint32_t       ev_id    = 0;
    const std::uint8_t* arg_data = nullptr;
    std::size_t         arg_size = 0;
};

// Scans loaded Bloodborne 64-bit EVD\0 buffers (and optional live SprjEmkSystem arg instances)
// to extract every boss AND boss-linked minion entity_id in the loaded map/Chalice:
//   Pass 1 identifies boss events via `2003[11]` (EnableBossHealthBar) and `2007[2]` boss death
//   banners (1=PREY SLAUGHTERED, 2..3, 17=NIGHTMARE SLAIN [Micolash/Moon Presence/Orphan of Kos],
//   excluding lever banner 15 & area message 16), harvesting boss & boss-add entity IDs (`2003[11]`,
//   `4[0]`, `2004[4]` Kill, and `2004[5](eid, 0)` DisableCharacter inside boss death events — covers
//   Celestial Emissary adds `m24_02 EV 12421700`, One Reborn Bell Maidens, Living Failures, Micolash
//   copies, etc.), boss death flags (`ev_id` and `2003[2](flag, 1)`), and parameterized call slots.
//   Pass 2 resolves parameterized cross-file calls from EV 0 / EV 50 (`2000[0]`/`2000[6]`) plus
//   any active runtime arg instances so bosses stay detected after death.
//   Pass 3 identifies non-boss events executing `2004[4] Kill(minion, ...)`:
//     - `rb == 0`: gated by a primary boss entity ID (`4[0]`/`4[2]`/`4[14]`) OR boss death flag
//       (`3[0]`/`1003[1,2,101]`) — e.g. Rom's 30 spiders (`m29 EV 12906912`, `m32 EV 13204050`),
//       Hemwick Mad Ones (`m22 EV 12201803`), and Chalice boss adds (`m29 EV 12904027/4862/4866`).
//     - `rb == 1`: gated strictly by a primary boss entity ID (`4[0]`/`4[2]`/`4[14]`) — e.g.
//       Celestial Emissary's 7 adds (`m24_02 EV 12424770`, `IfCharacterDead(2420811)`) and Shadows
//       of Yharnam's 7 summoned snakes (`m27_00 EV 12704830`), which otherwise respawn on rest and
//       instantly die on frame 1 when the restarted script kills them.
//   Strictly excludes non-boss summoners (`m29 EV 12901272`/`12906500`), flag-only `rb == 1` mobs
//   (`m29 EV 12905147`), and regular level mobs (e.g. non-boss Upper Cathedral Ward Emissaries).
constexpr bool IsBossDeathBannerId(std::int32_t banner_id) noexcept {
    return (banner_id >= 1 && banner_id <= 3) || banner_id == 17;
}

inline std::size_t ExtractBossEntityIdsFromEmevdBuffers(const EmevdBufferView* buffers,
                                                        std::size_t buffer_count,
                                                        const EmevdArgInstanceView* extra_args,
                                                        std::size_t extra_arg_count,
                                                        std::int32_t* out_ids,
                                                        std::size_t max_out) noexcept {
    if (!buffers || buffer_count == 0 || !out_ids || max_out == 0) {
        return 0;
    }

    auto read_u32 = [](const std::uint8_t* p, std::size_t len, std::size_t off,
                       std::uint32_t& out) noexcept -> bool {
        if (!p || off + 4u > len) {
            return false;
        }
        out = static_cast<std::uint32_t>(p[off + 0u]) |
              (static_cast<std::uint32_t>(p[off + 1u]) << 8u) |
              (static_cast<std::uint32_t>(p[off + 2u]) << 16u) |
              (static_cast<std::uint32_t>(p[off + 3u]) << 24u);
        return true;
    };
    auto read_s32 = [&](const std::uint8_t* p, std::size_t len, std::size_t off,
                        std::int32_t& out) noexcept -> bool {
        std::uint32_t u = 0;
        if (!read_u32(p, len, off, u)) {
            return false;
        }
        out = static_cast<std::int32_t>(u);
        return true;
    };
    auto read_u64 = [&](const std::uint8_t* p, std::size_t len, std::size_t off,
                        std::uint64_t& out) noexcept -> bool {
        std::uint32_t lo = 0, hi = 0;
        if (!read_u32(p, len, off, lo) || !read_u32(p, len, off + 4u, hi)) {
            return false;
        }
        out = static_cast<std::uint64_t>(lo) | (static_cast<std::uint64_t>(hi) << 32u);
        return true;
    };

    std::size_t out_count = 0;
    auto push_out_eid = [&](std::int32_t eid) noexcept {
        if (eid <= 0 || eid == Vma::LocalPlayerEntityId || out_count >= max_out) {
            return;
        }
        for (std::size_t i = 0; i < out_count; ++i) {
            if (out_ids[i] == eid) {
                return;
            }
        }
        out_ids[out_count++] = eid;
    };

    std::array<std::int32_t, 128> boss_flags{};
    std::size_t boss_flag_count = 0;
    auto push_boss_flag = [&](std::int32_t fl) noexcept {
        if (fl < 10000000 || boss_flag_count >= boss_flags.size()) {
            return;
        }
        for (std::size_t i = 0; i < boss_flag_count; ++i) {
            if (boss_flags[i] == fl) {
                return;
            }
        }
        boss_flags[boss_flag_count++] = fl;
    };
    auto is_boss_flag = [&](std::int32_t fl) noexcept -> bool {
        if (fl < 10000000) {
            return false;
        }
        for (std::size_t i = 0; i < boss_flag_count; ++i) {
            if (boss_flags[i] == fl) {
                return true;
            }
        }
        return false;
    };

    struct EvParamSlot {
        std::uint32_t ev_id   = 0;
        std::uint32_t src_off = 0;
    };
    std::array<EvParamSlot, 256> boss_param_slots{};
    std::size_t boss_param_slot_count = 0;
    auto push_boss_param = [&](std::uint32_t ev_id, std::uint32_t src_off) noexcept {
        if (boss_param_slot_count >= boss_param_slots.size()) {
            return;
        }
        for (std::size_t i = 0; i < boss_param_slot_count; ++i) {
            if (boss_param_slots[i].ev_id == ev_id && boss_param_slots[i].src_off == src_off) {
                return;
            }
        }
        boss_param_slots[boss_param_slot_count++] = {ev_id, src_off};
    };

    std::array<EvParamSlot, 128> flag_param_slots{};
    std::size_t flag_param_slot_count = 0;
    auto push_flag_param = [&](std::uint32_t ev_id, std::uint32_t src_off) noexcept {
        if (flag_param_slot_count >= flag_param_slots.size()) {
            return;
        }
        for (std::size_t i = 0; i < flag_param_slot_count; ++i) {
            if (flag_param_slots[i].ev_id == ev_id && flag_param_slots[i].src_off == src_off) {
                return;
            }
        }
        flag_param_slots[flag_param_slot_count++] = {ev_id, src_off};
    };

    auto parse_evd_header = [&](const EmevdBufferView& v, std::size_t& file_sz,
                                std::uint64_t& ev_cnt, std::uint64_t& ev_off,
                                std::uint64_t& ins_off, std::uint64_t& param_off,
                                std::uint64_t& arg_off) noexcept -> bool {
        const std::uint8_t* buf = v.data;
        const std::size_t buf_len = v.size;
        std::uint32_t magic = 0, file_sz_hdr = 0;
        if (!read_u32(buf, buf_len, 0x00u, magic) || magic != 0x00445645u ||
            !read_u32(buf, buf_len, 0x0Cu, file_sz_hdr) || file_sz_hdr < 0x90u ||
            file_sz_hdr > buf_len ||
            !read_u64(buf, file_sz_hdr, 0x10u, ev_cnt) || ev_cnt == 0 || ev_cnt > 4096u ||
            !read_u64(buf, file_sz_hdr, 0x18u, ev_off) ||
            !read_u64(buf, file_sz_hdr, 0x28u, ins_off) ||
            !read_u64(buf, file_sz_hdr, 0x58u, param_off) ||
            !read_u64(buf, file_sz_hdr, 0x78u, arg_off)) {
            return false;
        }
        file_sz = file_sz_hdr;
        return true;
    };

    // Pass 1: identify all boss events (2003[11] or 2007[2](1..3)), harvest direct entity IDs
    // and boss death flags, and collect parameterized slots for cross-file resolution.
    for (std::size_t f = 0; f < buffer_count; ++f) {
        std::size_t file_sz = 0;
        std::uint64_t ev_cnt = 0, ev_off = 0, ins_off = 0, param_off = 0, arg_off = 0;
        if (!parse_evd_header(buffers[f], file_sz, ev_cnt, ev_off, ins_off, param_off, arg_off)) {
            continue;
        }
        const std::uint8_t* buf = buffers[f].data;

        for (std::uint64_t e = 0; e < ev_cnt; ++e) {
            const std::size_t eo = static_cast<std::size_t>(ev_off + e * 0x30u);
            if (eo + 0x30u > file_sz) {
                break;
            }
            std::uint64_t ev_id = 0, icnt = 0, iboff = 0, pcnt = 0, pboff = 0;
            if (!read_u64(buf, file_sz, eo + 0x00u, ev_id) ||
                !read_u64(buf, file_sz, eo + 0x08u, icnt) ||
                !read_u64(buf, file_sz, eo + 0x10u, iboff) ||
                !read_u64(buf, file_sz, eo + 0x18u, pcnt) ||
                !read_u64(buf, file_sz, eo + 0x20u, pboff) ||
                icnt == 0 || icnt > 4096u) {
                continue;
            }

            bool has_bar = false;
            bool has_prey_banner = false;
            for (std::uint64_t j = 0; j < icnt; ++j) {
                const std::size_t io = static_cast<std::size_t>(ins_off + iboff + j * 0x20u);
                if (io + 0x20u > file_sz) {
                    break;
                }
                std::uint32_t bank = 0, iid = 0;
                std::uint64_t asz = 0, aoff = 0;
                if (!read_u32(buf, file_sz, io + 0x00u, bank) ||
                    !read_u32(buf, file_sz, io + 0x04u, iid)) {
                    continue;
                }
                if (bank == 2003u && iid == 11u) {
                    has_bar = true;
                } else if (bank == 2007u && iid == 2u &&
                           read_u64(buf, file_sz, io + 0x08u, asz) &&
                           read_u64(buf, file_sz, io + 0x10u, aoff) &&
                           asz >= 4u && aoff != ~0ull && arg_off + aoff + 4u <= file_sz) {
                    std::int32_t banner_id = 0;
                    if (read_s32(buf, file_sz, static_cast<std::size_t>(arg_off + aoff), banner_id) &&
                        IsBossDeathBannerId(banner_id)) {
                        has_prey_banner = true;
                    }
                }
            }
            if (!has_bar && !has_prey_banner) {
                continue;
            }

            // FromSoft automatically sets an rb==0 event's own ID as a completion flag when it
            // ends (e.g. m22 EV 12201800 -> flag 12201800, m32 EV 13201800).
            if (has_prey_banner && ev_id >= 10000000ull && ev_id <= 0x7FFFFFFFull) {
                push_boss_flag(static_cast<std::int32_t>(ev_id));
            }

            for (std::uint64_t j = 0; j < icnt; ++j) {
                const std::size_t io = static_cast<std::size_t>(ins_off + iboff + j * 0x20u);
                if (io + 0x20u > file_sz) {
                    break;
                }
                std::uint32_t bank = 0, iid = 0;
                std::uint64_t asz = 0, aoff = 0;
                if (!read_u32(buf, file_sz, io + 0x00u, bank) ||
                    !read_u32(buf, file_sz, io + 0x04u, iid) ||
                    !read_u64(buf, file_sz, io + 0x08u, asz) ||
                    !read_u64(buf, file_sz, io + 0x10u, aoff) ||
                    aoff == ~0ull) {
                    continue;
                }

                // Boss & boss-add entity IDs inside boss events: 2003[11] (arg+4), 4[0] (arg+4),
                // 2004[4] Kill (arg+0), and 2004[5] DisableCharacter(eid, 0) (arg+0) inside boss
                // death events (covers Celestial Emissary adds in m24_02 EV 12421700, One Reborn
                // Bell Maidens, Living Failures, Micolash copies, and Chalice bosses).
                std::size_t ent_arg_off = ~std::size_t(0);
                if (bank == 2003u && iid == 11u) {
                    ent_arg_off = 4u;
                } else if (has_prey_banner && bank == 4u && iid == 0u) {
                    ent_arg_off = 4u;
                } else if (has_prey_banner && bank == 2004u && iid == 4u) {
                    ent_arg_off = 0u;
                } else if (has_prey_banner && bank == 2004u && iid == 5u &&
                           asz >= 8u && arg_off + aoff + 8u <= file_sz) {
                    std::int32_t disable_state = -1;
                    if (read_s32(buf, file_sz, static_cast<std::size_t>(arg_off + aoff + 4u),
                                 disable_state) &&
                        disable_state == 0) {
                        ent_arg_off = 0u;
                    }
                }
                if (ent_arg_off != ~std::size_t(0) &&
                    asz >= ent_arg_off + 4u && arg_off + aoff + ent_arg_off + 4u <= file_sz) {
                    std::int32_t eid = 0;
                    if (read_s32(buf, file_sz, static_cast<std::size_t>(arg_off + aoff + ent_arg_off), eid) &&
                        eid > 0) {
                        push_out_eid(eid);
                    } else if (eid == 0 && pcnt > 0 && pcnt <= 256u) {
                        for (std::uint64_t p = 0; p < pcnt; ++p) {
                            const std::size_t po = static_cast<std::size_t>(param_off + pboff + p * 0x20u);
                            if (po + 0x20u > file_sz) {
                                break;
                            }
                            std::uint64_t p_ins = 0, p_tgt = 0, p_src = 0;
                            std::uint32_t p_len = 0;
                            if (read_u64(buf, file_sz, po + 0x00u, p_ins) && p_ins == j &&
                                read_u64(buf, file_sz, po + 0x08u, p_tgt) && p_tgt == ent_arg_off &&
                                read_u64(buf, file_sz, po + 0x10u, p_src) && p_src <= 252u &&
                                read_u32(buf, file_sz, po + 0x18u, p_len) && p_len == 4u) {
                                push_boss_param(static_cast<std::uint32_t>(ev_id),
                                                static_cast<std::uint32_t>(p_src));
                            }
                        }
                    }
                }

                // Boss death flags: 2003[2] SetEventFlag(flag, 1) inside has_prey_banner events.
                if (has_prey_banner && bank == 2003u && iid == 2u &&
                    asz >= 8u && arg_off + aoff + 8u <= file_sz) {
                    std::int32_t fl = 0, val = 0;
                    if (read_s32(buf, file_sz, static_cast<std::size_t>(arg_off + aoff + 0u), fl) &&
                        read_s32(buf, file_sz, static_cast<std::size_t>(arg_off + aoff + 4u), val) &&
                        val == 1) {
                        if (fl >= 10000000) {
                            push_boss_flag(fl);
                        } else if (fl == 0 && pcnt > 0 && pcnt <= 256u) {
                            for (std::uint64_t p = 0; p < pcnt; ++p) {
                                const std::size_t po = static_cast<std::size_t>(param_off + pboff + p * 0x20u);
                                if (po + 0x20u > file_sz) {
                                    break;
                                }
                                std::uint64_t p_ins = 0, p_tgt = 0, p_src = 0;
                                std::uint32_t p_len = 0;
                                if (read_u64(buf, file_sz, po + 0x00u, p_ins) && p_ins == j &&
                                    read_u64(buf, file_sz, po + 0x08u, p_tgt) && p_tgt == 0u &&
                                    read_u64(buf, file_sz, po + 0x10u, p_src) && p_src <= 252u &&
                                    read_u32(buf, file_sz, po + 0x18u, p_len) && p_len == 4u) {
                                    push_flag_param(static_cast<std::uint32_t>(ev_id),
                                                    static_cast<std::uint32_t>(p_src));
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    // Pass 2a & 2b: resolve parameterized boss EIDs and boss death flags from EV 0 / EV 50
    // across all loaded EVD\0 buffers plus any dynamically-launched runtime arg instances.
    if (boss_param_slot_count > 0 || flag_param_slot_count > 0) {
        auto resolve_boss_call_args = [&](std::uint32_t target_ev_id, const std::uint8_t* call_args,
                                          std::size_t call_arg_len) noexcept {
            for (std::size_t s = 0; s < boss_param_slot_count; ++s) {
                if (boss_param_slots[s].ev_id == target_ev_id &&
                    boss_param_slots[s].src_off + 4u <= call_arg_len) {
                    std::int32_t eid = 0;
                    if (read_s32(call_args, call_arg_len, boss_param_slots[s].src_off, eid)) {
                        push_out_eid(eid);
                    }
                }
            }
            for (std::size_t s = 0; s < flag_param_slot_count; ++s) {
                if (flag_param_slots[s].ev_id == target_ev_id &&
                    flag_param_slots[s].src_off + 4u <= call_arg_len) {
                    std::int32_t fl = 0;
                    if (read_s32(call_args, call_arg_len, flag_param_slots[s].src_off, fl)) {
                        push_boss_flag(fl);
                    }
                }
            }
        };

        for (std::size_t f = 0; f < buffer_count; ++f) {
            std::size_t file_sz = 0;
            std::uint64_t ev_cnt = 0, ev_off = 0, ins_off = 0, param_off = 0, arg_off = 0;
            if (!parse_evd_header(buffers[f], file_sz, ev_cnt, ev_off, ins_off, param_off, arg_off)) {
                continue;
            }
            const std::uint8_t* buf = buffers[f].data;
            for (std::uint64_t e = 0; e < ev_cnt; ++e) {
                const std::size_t eo = static_cast<std::size_t>(ev_off + e * 0x30u);
                if (eo + 0x30u > file_sz) {
                    break;
                }
                std::uint64_t ev_id = 0, icnt = 0, iboff = 0;
                if (!read_u64(buf, file_sz, eo + 0x00u, ev_id) || (ev_id != 0u && ev_id != 50u) ||
                    !read_u64(buf, file_sz, eo + 0x08u, icnt) ||
                    !read_u64(buf, file_sz, eo + 0x10u, iboff) ||
                    icnt == 0 || icnt > 4096u) {
                    continue;
                }
                for (std::uint64_t j = 0; j < icnt; ++j) {
                    const std::size_t io = static_cast<std::size_t>(ins_off + iboff + j * 0x20u);
                    if (io + 0x20u > file_sz) {
                        break;
                    }
                    std::uint32_t bank = 0, iid = 0;
                    std::uint64_t asz = 0, aoff = 0;
                    if (!read_u32(buf, file_sz, io + 0x00u, bank) || bank != 2000u ||
                        !read_u32(buf, file_sz, io + 0x04u, iid) || (iid != 0u && iid != 6u) ||
                        !read_u64(buf, file_sz, io + 0x08u, asz) || asz < 12u ||
                        !read_u64(buf, file_sz, io + 0x10u, aoff) || aoff == ~0ull ||
                        arg_off + aoff + asz > file_sz) {
                        continue;
                    }
                    const std::size_t ab_off = static_cast<std::size_t>(arg_off + aoff);
                    std::uint32_t target_ev_id = 0;
                    if (read_u32(buf, file_sz, ab_off + 4u, target_ev_id)) {
                        resolve_boss_call_args(target_ev_id, buf + ab_off + 8u,
                                               static_cast<std::size_t>(asz - 8u));
                    }
                }
            }
        }

        if (extra_args) {
            for (std::size_t ai = 0; ai < extra_arg_count; ++ai) {
                const auto& inst = extra_args[ai];
                if (inst.arg_data && inst.arg_size >= 4u) {
                    resolve_boss_call_args(inst.ev_id, inst.arg_data, inst.arg_size);
                }
            }
        }
    }

    // Snapshot primary boss count before Pass 3 so minion matching ONLY triggers on true primary
    // bosses (never transitively on non-boss summoners such as Bell Maidens in m29 EV 12901272).
    const std::size_t primary_boss_count = out_count;
    if (primary_boss_count == 0 && boss_flag_count == 0) {
        return out_count;
    }
    auto is_primary_boss = [&](std::int32_t eid) noexcept -> bool {
        if (eid <= 0) {
            return false;
        }
        for (std::size_t i = 0; i < primary_boss_count; ++i) {
            if (out_ids[i] == eid) {
                return true;
            }
        }
        return false;
    };

    // Pass 3: identify non-boss events executing `2004[4] Kill(minion, ...)`:
    //   - `rb == 0`: gated by primary boss entity ID (`4[0]`/`4[2]`/`4[14]`) OR boss death flag
    //     (`3[0]`/`1003[1,2,101]`) — covers Rom's 30 spiders, Hemwick Mad Ones, Chalice boss adds.
    //   - `rb == 1`: gated strictly by primary boss entity ID (`4[0]`/`4[2]`/`4[14]`) — covers
    //     Celestial Emissary adds (`m24_02 EV 12424770`) and Shadows of Yharnam snakes (`m27_00
    //     EV 12704830`) while still excluding flag-only repeatable scripts (`m29 EV 12905147`) and
    //     non-boss summoners (`m29 EV 12901272`/`12906500`).
    for (std::size_t f = 0; f < buffer_count; ++f) {
        std::size_t file_sz = 0;
        std::uint64_t ev_cnt = 0, ev_off = 0, ins_off = 0, param_off = 0, arg_off = 0;
        if (!parse_evd_header(buffers[f], file_sz, ev_cnt, ev_off, ins_off, param_off, arg_off)) {
            continue;
        }
        const std::uint8_t* buf = buffers[f].data;

        for (std::uint64_t e = 0; e < ev_cnt; ++e) {
            const std::size_t eo = static_cast<std::size_t>(ev_off + e * 0x30u);
            if (eo + 0x30u > file_sz) {
                break;
            }
            std::uint64_t ev_id = 0, icnt = 0, iboff = 0, pcnt = 0, pboff = 0;
            std::uint32_t rb = 0;
            if (!read_u64(buf, file_sz, eo + 0x00u, ev_id) ||
                !read_u64(buf, file_sz, eo + 0x08u, icnt) ||
                !read_u64(buf, file_sz, eo + 0x10u, iboff) ||
                !read_u64(buf, file_sz, eo + 0x18u, pcnt) ||
                !read_u64(buf, file_sz, eo + 0x20u, pboff) ||
                !read_u32(buf, file_sz, eo + 0x28u, rb) ||
                rb > 1u || icnt == 0 || icnt > 4096u) {
                continue;
            }

            bool has_boss_marker = false;
            bool has_kill = false;
            for (std::uint64_t j = 0; j < icnt; ++j) {
                const std::size_t io = static_cast<std::size_t>(ins_off + iboff + j * 0x20u);
                if (io + 0x20u > file_sz) {
                    break;
                }
                std::uint32_t bank = 0, iid = 0;
                std::uint64_t asz = 0, aoff = 0;
                if (!read_u32(buf, file_sz, io + 0x00u, bank) ||
                    !read_u32(buf, file_sz, io + 0x04u, iid)) {
                    continue;
                }
                if (bank == 2003u && iid == 11u) {
                    has_boss_marker = true;
                } else if (bank == 2007u && iid == 2u &&
                           read_u64(buf, file_sz, io + 0x08u, asz) &&
                           read_u64(buf, file_sz, io + 0x10u, aoff) &&
                           asz >= 4u && aoff != ~0ull && arg_off + aoff + 4u <= file_sz) {
                    std::int32_t banner_id = 0;
                    if (read_s32(buf, file_sz, static_cast<std::size_t>(arg_off + aoff), banner_id) &&
                        IsBossDeathBannerId(banner_id)) {
                        has_boss_marker = true;
                    }
                } else if (bank == 2004u && iid == 4u) {
                    has_kill = true;
                }
            }
            if (has_boss_marker || !has_kill) {
                continue;
            }
            const bool allow_flag_gate = (rb == 0u);

            bool lit_trigger_matched = false;
            std::array<std::uint32_t, 8> trig_eid_params{};
            std::size_t trig_eid_param_cnt = 0;
            std::array<std::uint32_t, 8> trig_flag_params{};
            std::size_t trig_flag_param_cnt = 0;
            std::array<std::int32_t, 32> kill_lit_eids{};
            std::size_t kill_lit_cnt = 0;
            std::array<std::uint32_t, 16> kill_eid_params{};
            std::size_t kill_eid_param_cnt = 0;

            auto push_u32_uniq = [](auto& arr, std::size_t& cnt, std::uint32_t v) noexcept {
                if (cnt >= arr.size()) return;
                for (std::size_t k = 0; k < cnt; ++k) {
                    if (arr[k] == v) return;
                }
                arr[cnt++] = v;
            };
            auto push_s32_uniq = [](auto& arr, std::size_t& cnt, std::int32_t v) noexcept {
                if (v <= 0 || v == Vma::LocalPlayerEntityId || cnt >= arr.size()) return;
                for (std::size_t k = 0; k < cnt; ++k) {
                    if (arr[k] == v) return;
                }
                arr[cnt++] = v;
            };
            auto collect_param_srcs = [&](std::uint64_t ins_idx, std::uint64_t tgt_off,
                                          auto& dst_arr, std::size_t& dst_cnt) noexcept -> bool {
                bool found = false;
                if (pcnt == 0 || pcnt > 256u) {
                    return false;
                }
                for (std::uint64_t p = 0; p < pcnt; ++p) {
                    const std::size_t po = static_cast<std::size_t>(param_off + pboff + p * 0x20u);
                    if (po + 0x20u > file_sz) {
                        break;
                    }
                    std::uint64_t p_ins = 0, p_tgt = 0, p_src = 0;
                    std::uint32_t p_len = 0;
                    if (read_u64(buf, file_sz, po + 0x00u, p_ins) && p_ins == ins_idx &&
                        read_u64(buf, file_sz, po + 0x08u, p_tgt) && p_tgt == tgt_off &&
                        read_u64(buf, file_sz, po + 0x10u, p_src) && p_src <= 252u &&
                        read_u32(buf, file_sz, po + 0x18u, p_len) && p_len == 4u) {
                        push_u32_uniq(dst_arr, dst_cnt, static_cast<std::uint32_t>(p_src));
                        found = true;
                    }
                }
                return found;
            };

            for (std::uint64_t j = 0; j < icnt; ++j) {
                const std::size_t io = static_cast<std::size_t>(ins_off + iboff + j * 0x20u);
                if (io + 0x20u > file_sz) {
                    break;
                }
                std::uint32_t bank = 0, iid = 0;
                std::uint64_t asz = 0, aoff = 0;
                if (!read_u32(buf, file_sz, io + 0x00u, bank) ||
                    !read_u32(buf, file_sz, io + 0x04u, iid) ||
                    !read_u64(buf, file_sz, io + 0x08u, asz) ||
                    !read_u64(buf, file_sz, io + 0x10u, aoff) ||
                    aoff == ~0ull) {
                    continue;
                }
                if (bank == 4u && (iid == 0u || iid == 2u || iid == 14u) &&
                    asz >= 8u && arg_off + aoff + 8u <= file_sz) {
                    if (!collect_param_srcs(j, 4u, trig_eid_params, trig_eid_param_cnt)) {
                        std::int32_t teid = 0;
                        if (read_s32(buf, file_sz, static_cast<std::size_t>(arg_off + aoff + 4u), teid) &&
                            is_primary_boss(teid)) {
                            lit_trigger_matched = true;
                        }
                    }
                } else if (allow_flag_gate &&
                           ((bank == 3u && iid == 0u) ||
                            (bank == 1003u && (iid == 1u || iid == 2u || iid == 101u))) &&
                           asz >= 8u && arg_off + aoff + 8u <= file_sz) {
                    if (!collect_param_srcs(j, 4u, trig_flag_params, trig_flag_param_cnt)) {
                        std::int32_t tfl = 0;
                        if (read_s32(buf, file_sz, static_cast<std::size_t>(arg_off + aoff + 4u), tfl) &&
                            is_boss_flag(tfl)) {
                            lit_trigger_matched = true;
                        }
                    }
                } else if (bank == 2004u && iid == 4u &&
                           asz >= 4u && arg_off + aoff + 4u <= file_sz) {
                    if (!collect_param_srcs(j, 0u, kill_eid_params, kill_eid_param_cnt)) {
                        std::int32_t keid = 0;
                        if (read_s32(buf, file_sz, static_cast<std::size_t>(arg_off + aoff + 0u), keid)) {
                            push_s32_uniq(kill_lit_eids, kill_lit_cnt, keid);
                        }
                    }
                }
            }

            if (kill_lit_cnt == 0 && kill_eid_param_cnt == 0) {
                continue;
            }
            if (!lit_trigger_matched && trig_eid_param_cnt == 0 && trig_flag_param_cnt == 0) {
                continue;
            }

            if (lit_trigger_matched && kill_lit_cnt > 0) {
                for (std::size_t k = 0; k < kill_lit_cnt; ++k) {
                    push_out_eid(kill_lit_eids[k]);
                }
            }
            if (kill_eid_param_cnt == 0 && lit_trigger_matched) {
                continue;
            }

            const std::uint32_t minion_ev_id = static_cast<std::uint32_t>(ev_id);
            auto resolve_minion_call = [&](const std::uint8_t* call_args,
                                           std::size_t call_arg_len) noexcept {
                bool matched = lit_trigger_matched;
                if (!matched) {
                    for (std::size_t k = 0; k < trig_eid_param_cnt; ++k) {
                        std::int32_t teid = 0;
                        if (trig_eid_params[k] + 4u <= call_arg_len &&
                            read_s32(call_args, call_arg_len, trig_eid_params[k], teid) &&
                            is_primary_boss(teid)) {
                            matched = true;
                            break;
                        }
                    }
                }
                if (!matched) {
                    for (std::size_t k = 0; k < trig_flag_param_cnt; ++k) {
                        std::int32_t tfl = 0;
                        if (trig_flag_params[k] + 4u <= call_arg_len &&
                            read_s32(call_args, call_arg_len, trig_flag_params[k], tfl) &&
                            is_boss_flag(tfl)) {
                            matched = true;
                            break;
                        }
                    }
                }
                if (!matched) {
                    return;
                }
                for (std::size_t k = 0; k < kill_lit_cnt; ++k) {
                    push_out_eid(kill_lit_eids[k]);
                }
                for (std::size_t k = 0; k < kill_eid_param_cnt; ++k) {
                    std::int32_t keid = 0;
                    if (kill_eid_params[k] + 4u <= call_arg_len &&
                        read_s32(call_args, call_arg_len, kill_eid_params[k], keid)) {
                        push_out_eid(keid);
                    }
                }
            };

            for (std::size_t cf = 0; cf < buffer_count; ++cf) {
                std::size_t c_file_sz = 0;
                std::uint64_t c_ev_cnt = 0, c_ev_off = 0, c_ins_off = 0, c_param_off = 0, c_arg_off = 0;
                if (!parse_evd_header(buffers[cf], c_file_sz, c_ev_cnt, c_ev_off, c_ins_off,
                                      c_param_off, c_arg_off)) {
                    continue;
                }
                const std::uint8_t* cbuf = buffers[cf].data;
                for (std::uint64_t ce = 0; ce < c_ev_cnt; ++ce) {
                    const std::size_t ceo = static_cast<std::size_t>(c_ev_off + ce * 0x30u);
                    if (ceo + 0x30u > c_file_sz) {
                        break;
                    }
                    std::uint64_t c_ev_id = 0, c_icnt = 0, c_iboff = 0;
                    if (!read_u64(cbuf, c_file_sz, ceo + 0x00u, c_ev_id) ||
                        (c_ev_id != 0u && c_ev_id != 50u) ||
                        !read_u64(cbuf, c_file_sz, ceo + 0x08u, c_icnt) ||
                        !read_u64(cbuf, c_file_sz, ceo + 0x10u, c_iboff) ||
                        c_icnt == 0 || c_icnt > 4096u) {
                        continue;
                    }
                    for (std::uint64_t cj = 0; cj < c_icnt; ++cj) {
                        const std::size_t cio = static_cast<std::size_t>(c_ins_off + c_iboff + cj * 0x20u);
                        if (cio + 0x20u > c_file_sz) {
                            break;
                        }
                        std::uint32_t cbank = 0, ciid = 0;
                        std::uint64_t casz = 0, caoff = 0;
                        if (!read_u32(cbuf, c_file_sz, cio + 0x00u, cbank) || cbank != 2000u ||
                            !read_u32(cbuf, c_file_sz, cio + 0x04u, ciid) || (ciid != 0u && ciid != 6u) ||
                            !read_u64(cbuf, c_file_sz, cio + 0x08u, casz) || casz < 12u ||
                            !read_u64(cbuf, c_file_sz, cio + 0x10u, caoff) || caoff == ~0ull ||
                            c_arg_off + caoff + casz > c_file_sz) {
                            continue;
                        }
                        const std::size_t cab_off = static_cast<std::size_t>(c_arg_off + caoff);
                        std::uint32_t target_ev_id = 0;
                        if (read_u32(cbuf, c_file_sz, cab_off + 4u, target_ev_id) &&
                            target_ev_id == minion_ev_id) {
                            resolve_minion_call(cbuf + cab_off + 8u,
                                                static_cast<std::size_t>(casz - 8u));
                        }
                    }
                }
            }

            if (extra_args) {
                for (std::size_t ai = 0; ai < extra_arg_count; ++ai) {
                    const auto& inst = extra_args[ai];
                    if (inst.ev_id == minion_ev_id && inst.arg_data && inst.arg_size >= 4u) {
                        resolve_minion_call(inst.arg_data, inst.arg_size);
                    }
                }
            }
        }
    }

    return out_count;
}

// Per-instance NpcParam row override used strictly during the ~50 ms native bonfire reset window
// to either set `isSkipBonfireReset` (protecting bosses sharing an NpcParam row with regular mobs)
// or clear `isSkipBonfireReset` (allowing non-boss hostile Chalice Hunters / Pthumerian mobs,
// including c0000 PlayerIns Hunters at +0x440, to respawn in Chalices) without mutating the shared
// SoloParamRepository NpcParam table.
struct alignas(16) PerInstanceNpcParamOverride {
    std::uint64_t chr_addr        = 0;                          // Owning EnemyIns*/PlayerIns* (checked live before restoring)
    std::uint64_t npc_holder_addr = 0;                          // Cached NpcParamHolder* ([chr + npc_holder_off])
    std::uint64_t npc_holder_off  = Vma::EnemyInsNpcHolderOff;  // +0x3C8 (EnemyIns) or +0x440 (Chalice PlayerIns)
    std::uint64_t orig_row_addr   = 0;                          // Original shared NpcParam* ([npc_holder + 0x08])
    std::int32_t  block_idx       = -1;                         // WorldChrMan block index
    std::int32_t  slot_idx        = -1;                         // WorldChrMan slot index
    alignas(16) std::array<std::uint8_t, Vma::NpcParamRowSize> cloned_row{};

    void PrepareClonedRowFrom(const std::uint8_t* orig_row,
                              bool set_skip_bonfire_reset = true) noexcept {
        for (std::size_t i = 0; i < Vma::NpcParamRowSize; ++i) {
            cloned_row[i] = orig_row[i];
        }
        const std::size_t off = static_cast<std::size_t>(Vma::NpcParamBonfireFlagsOff);
        std::uint32_t flags = static_cast<std::uint32_t>(cloned_row[off + 0u]) |
                              (static_cast<std::uint32_t>(cloned_row[off + 1u]) << 8u) |
                              (static_cast<std::uint32_t>(cloned_row[off + 2u]) << 16u) |
                              (static_cast<std::uint32_t>(cloned_row[off + 3u]) << 24u);
        if (set_skip_bonfire_reset) {
            flags |= Vma::NpcParamSkipBonfireResetBit;
        } else {
            flags &= ~Vma::NpcParamSkipBonfireResetBit;
        }
        cloned_row[off + 0u] = static_cast<std::uint8_t>(flags & 0xFFu);
        cloned_row[off + 1u] = static_cast<std::uint8_t>((flags >> 8u) & 0xFFu);
        cloned_row[off + 2u] = static_cast<std::uint8_t>((flags >> 16u) & 0xFFu);
        cloned_row[off + 3u] = static_cast<std::uint8_t>((flags >> 24u) & 0xFFu);
    }
};
static_assert(Vma::NpcParamBonfireFlagsOff + sizeof(std::uint32_t) <= Vma::NpcParamRowSize,
              "NpcParam isSkipBonfireReset flags must fit within NpcParamRowSize");

// Bloodborne's ChrDamageModule::UpdateSpEffectHp (0x01A2FA40) calls EventMan::PushSpEffectAttackHit
// (0x013D5310) whenever hp_delta != 0, including positive heals such as SpEffect 110 (bonfire reset
// full-heal, changeHpRate = -100%, hp_delta = +maxHp). 0x013D5310 hardcodes the local player (10000)
// as attacker and records a negative-damage hit that EMEVD 3[23] IfAttackedWithDamageType(dmgType=0,
// 0x01450690) treats as a real player attack — killing Brador in his locked cell (EV 13500944) and
// aggroing Alfred (EV 12400592) and other friendly NPCs after resting at lamps (refs #71).
// Real SpEffect damage (poison, rapid poison, frenzy, bleed) has hp_delta < 0 and passes through.
constexpr bool ShouldSuppressSpEffectAttackHit(std::int32_t hp_delta) noexcept {
    return hp_delta >= 0;
}

// ============================================================================
// 8. Runtime Lifecycle API (Implemented in bbport_lamp_bonfire.cpp)
// ============================================================================
void PatchImage(unsigned char* image, std::uint64_t size);
bool NeedsTick() noexcept;
void TickOnGameThread() noexcept;
bool IsSessionActive() noexcept;
// Cleanly aborts any active Rest-at-Lamps session on the game thread before an external instant warp.
void AbortSessionForExternalWarp() noexcept;

// Returns [0.0, 1.0] fullscreen black fade alpha for smooth Lies-of-P-style seamless rest
// without unloading map audio. Drawn in BbOverlay::Render when > 0.
float GetFadeAlpha() noexcept;

// Called from BbGameMenu's existing MsgLookup (0x00F6F340) hook:
//  - Before lookup_original (original_text == nullptr): resolves synthetic Custom* IDs.
//  - After lookup_original (original_text != nullptr): relabels lit-lamp world prompt
//    ("Return to the Hunter's Dream" -> "Rest at lamp") outside our lamp menu & Dream.
const char16_t* OverrideLampPromptText(std::uint32_t text_id, const char16_t* original_text,
                                       bool is_russian) noexcept;

} // namespace BbLampBonfire

// SPDX-License-Identifier: GPL-2.0-or-later
// Native offline Item Spawner (Level 1) for Bloodborne 1.09.
// Parses the player's local dvdroot_ps4 GameParam + FMG tables (EN/RU) at runtime and
// executes native MapItemMan::GiveItems / MakeGaitem / GenerateGem / AddSouls calls
// strictly on Bloodborne's main simulation thread.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace BbItemSpawner {

// Sealed Bloodborne v1.09 (CUSA03173) static VMA layout for item granting & player state.
namespace Vma {
inline constexpr std::uint64_t GameDataManPtr    = 0x0553B130; // GameDataMan** (+0x08 -> PlayerGameData)
inline constexpr std::uint64_t MapItemManPtr     = 0x0553D6E0; // MapItemMan**
inline constexpr std::uint64_t MapItemManVtable  = 0x0532D850; // Expected vtable of MapItemMan
inline constexpr std::uint64_t WorldChrManPtr    = 0x0553E878; // Local player root (+0x60 -> PlayerIns)
inline constexpr std::uint64_t SprjGaitemPtr     = 0x0553E990; // SprjGaitem** (+0x08 + idx*8 -> obj)
inline constexpr std::uint64_t GlobalStatePtr    = 0x05556678; // GlobalState** (+0x08 != 0 while loading)

inline constexpr std::uint64_t GiveItems         = 0x017D89F0; // void(MapItemMan*, GiveList*)
inline constexpr std::uint64_t AddSouls          = 0x018FC600; // void(PlayerIns*, s32, s32, bool)
inline constexpr std::uint64_t MakeGaitem        = 0x01A86FF0; // void(u32* out, SprjGaitem*, const u32* item_id)
inline constexpr std::uint64_t GenerateWeapon    = 0x01A876D0; // u32*(u32* out, SprjGaitem*, mod*, dope*, extra*, s32 wep_gen_id)
inline constexpr std::uint64_t GenerateGem       = 0x01A88130; // u32*(u32* out, SprjGaitem*, mod*, dope*, extra*, s32 gen_id)
inline constexpr std::uint64_t ReleaseGaitem     = 0x01A8BC00; // void(u32* handle)

inline constexpr std::uint64_t GaitemVtableWeapon = 0x05336330;
inline constexpr std::uint64_t GaitemVtableArmor  = 0x053362D0;
inline constexpr std::uint64_t GaitemVtableGem    = 0x05336180;

inline constexpr std::uint64_t PlayerGameDataOff  = 0x08;
inline constexpr std::uint64_t PlayerEchoesOff    = 0x94;
inline constexpr std::uint64_t LocalPlayerOff     = 0x60;
inline constexpr std::uint64_t PlayerAddSoulsSlot = 0x3D0;
inline constexpr std::uint64_t LoadingFlagOff     = 0x08;
} // namespace Vma

enum class Category : std::uint8_t {
    Weapons = 0,
    Armor,
    Consumables,
    Materials,
    Chalices,
    Runes,
    KeyItems,
    Count,
};

struct CatalogEntry {
    Category category = Category::Consumables;
    std::uint32_t raw_id = 0;        // Base Weapon ID, Armor ID, Goods ID, or GemGenParam ID
    std::uint16_t icon_id = 0;       // Official GameParam iconId (indexes MENU_Icon_00001..04002)
    std::uint16_t max_stack = 1;     // EquipParamGoods maxNum (1 for non-stackables)
    std::uint8_t max_upgrade = 0;    // 0..10 for Weapons (verified in EquipParamWeapon)
    bool is_oath_rune = false;       // True for the 6 Covenant / Oath Caryll Runes
    std::string badge;               // Compact matrix badge ("U"/"L" weapon variant, "Oath", "+20%", etc.)
    std::string name_en;
    std::string name_ru;
    std::string desc_en;             // Official short description / Caryll Rune effect summary
    std::string desc_ru;
    std::string search_en;           // Lowercased UTF-8 search key (EN)
    std::string search_ru;           // Lowercased UTF-8 search key (RU)
};

struct Status {
    bool hooks_ready = false;        // 1.09 eboot prologues verified
    bool in_world = false;           // Player loaded into world (not title/loading screen)
    bool online_blocked = false;     // Disabled while Online Co-op is active
    bool catalog_loaded = false;
    std::size_t total_items = 0;
    std::int32_t current_echoes = 0;
    std::string last_message_en;
    std::string last_message_ru;
    bool last_error = false;
};

// Called once during bbgpu_patch_image() to record image bounds and verify 1.09 prologues.
void PatchImage(unsigned char* image, std::uint64_t size);

// Single relaxed atomic check for BbFrameRate::FrameStep() (zero overhead when idle).
bool HasPending() noexcept;

// Executes any queued spawn requests strictly on Bloodborne's main simulation thread.
void TickOnGameThread() noexcept;

// Lazy-loads the verified item catalog from the player's local dvdroot_ps4 files.
const std::vector<CatalogEntry>& GetCatalog();

// Queues an item spawn from the overlay thread; executed on the next game-thread frame.
bool QueueSpawnItem(Category category, std::uint32_t raw_id, std::uint32_t count,
                    std::uint8_t upgrade_level, const std::string& label_en,
                    const std::string& label_ru);

// Queues a Blood Echoes addition (clamped to [1, 999'999'999 - current_echoes]).
bool QueueAddEchoes(std::int32_t amount);

// Queues a verified legitimate custom Blood Gem (validated via BbGemStudio::ValidateAndResolve).
bool QueueSpawnCustomGem(std::uint32_t template_gen_id, std::uint32_t shape_mask,
                         const std::array<std::int32_t, 6>& effects,
                         const std::string& label_en, const std::string& label_ru);

// Snapshot of spawner availability, live Blood Echoes, and last result feedback.
Status GetStatus();

// Pure helpers exposed for unit testing (UTF-8 case folding & offline catalog builder).
std::string FoldUtf8Lower(std::string_view text);
bool MatchesQuery(const CatalogEntry& entry, std::string_view folded_query);
std::vector<CatalogEntry> BuildCatalogFromBuffers(
    std::span<const std::uint8_t> gameparam_bnd,
    std::span<const std::uint8_t> en_item_bnd,
    std::span<const std::uint8_t> en_menu_bnd,
    std::span<const std::uint8_t> ru_item_bnd,
    std::span<const std::uint8_t> ru_menu_bnd);

} // namespace BbItemSpawner

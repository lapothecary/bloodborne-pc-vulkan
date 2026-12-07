// SPDX-License-Identifier: GPL-2.0-or-later
// Honest Blood Gem Studio (Level 2) for Bloodborne v1.09.
// Derives every legal (Archetype, Shape, Rating 1..20, Primary, Secondary, Curse) strictly
// from the player's local dvdroot_ps4 GameParam tables (GemCategoryParam + GemeffectParam)
// and verified eboot.bin v1.09 drop-engine rules so unobtainable / hacked gems cannot be crafted.
#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace BbGemStudio {

// Verified SprjGaitemGem +0x1C shape bitmasks from eboot.bin VMA 0x04734960 (file 0x4738960).
enum class GemShape : std::uint8_t {
    Radial = 0,
    Triangle,
    Waning,
    Circle,
    Droplet,
    Count,
};

inline constexpr std::uint32_t ShapeMask(GemShape s) noexcept {
    switch (s) {
    case GemShape::Radial:   return 0x00000001u;
    case GemShape::Triangle: return 0x00000002u;
    case GemShape::Waning:   return 0x00000004u;
    case GemShape::Circle:   return 0x00000008u;
    case GemShape::Droplet:  return 0x0000003Fu; // Fits all 4 weapon gem slots
    default:                 return 0x00000001u;
    }
}

// The 8 genuine, engine-verified Blood Gem drop archetypes in Bloodborne v1.09.
enum class GemArchetype : std::uint8_t {
    CursedWatcher = 0,  // 6-tier Primary + Full Curse (R11-19, max 27.2% Phys / 32.6% Adept / 31.5-32.6% Blood)
    CursedAbyssal,      // 5-tier Primary + 1-tier Secondary + Full Curse (R15-20; R20 = Heavy +65 STR, Nourishing 21.5%, Tempering 24.8%)
    CursedColdAbyssal,  // Pthumerian Elder cat 231400 (+35/+50/+65 ARC) + 1-tier Secondary + Half-Curse eg101 (R18-20)
    CursedMadman,       // 4-tier Primary + 2-tier Secondary + Full Curse (R15-18; Loran Darkbeast Bolt 161400 up to R20)
    CursedBrainsucker,  // 2-tier Primary + Fixed 4-tier Flat Arcane (+65..+72.5) + Full Curse (R16-19)
    CursedDroplet,      // DLC Fishing Hamlet Winter Lantern: Droplet-only 5-tier Physical + Full Curse (R13-17, max 22.3%)
    UncursedPure,       // Clean non-cursed 4-tier Primary, no secondary, zero curse (R1-19, max 21.8% Phys)
    UncursedDual,       // Clean non-cursed 3-tier Primary + 1-tier Secondary, zero curse (R1-20, max 15.8% + 15)
    Count,
};

struct ArchetypeMeta {
    GemArchetype id;
    std::uint32_t template_gen_id; // Authentic GemGenParam ID written to [SprjGaitemGem + 0x0C]
    int min_rating;
    int max_rating;
    bool has_secondary;
    bool fixed_flat_arc_secondary; // Brainsucker fixed cat 50400
    bool has_curse;
    bool half_curse;               // Cold Abyssal uses effectGroup 101 (half-strength curses)
    bool droplet_only;
    bool allow_droplet;            // True for CursedDroplet and UncursedPure (<= R14)
    const char* name_en;
    const char* name_ru;
    const char* source_en;
    const char* source_ru;
};

const ArchetypeMeta& GetArchetypeMeta(GemArchetype arch) noexcept;

// One effect family (a GemCategoryParam category with its valid ranks 1..20).
struct GemEffectOption {
    std::uint32_t category_id = 0;
    std::uint32_t effect_group = 0; // GemCategoryParam +0x08 (1,2,12,13,14,15,16,101,102)
    std::uint32_t sub_group = 0;    // GemCategoryParam +0x0C (1015 = physical subgroup for Droplet)
    std::uint32_t prefix_id = 0;    // GemCategoryParam +0x10 (prevents duplicate families on one gem)
    std::uint32_t effect_id = 0;    // GemeffectParam ID at the requested rating
    std::int32_t  name_offset = 0;  // GemeffectParam +0x1C (FMG 31 gem name offset)
    std::uint8_t  rank = 0;         // 1..20
    std::string text_en;
    std::string text_ru;
    std::string gem_name_en;        // Authentic FMG 31 gem title (without "Cursed " prefix)
    std::string gem_name_ru;
};

struct GemSpec {
    GemArchetype archetype = GemArchetype::CursedWatcher;
    GemShape shape = GemShape::Radial;
    int rating = 19;
    std::uint32_t primary_cat_id = 0;
    std::uint32_t secondary_cat_id = 0; // 0 when archetype has no secondary
    std::uint32_t curse_cat_id = 0;     // 0 when archetype is uncursed
};

struct ResolvedGem {
    bool valid = false;
    std::uint32_t template_gen_id = 0;
    std::uint32_t shape_mask = 0;
    int rating = 0;
    bool is_cursed = false;
    std::array<std::int32_t, 6> effects = {-1, -1, -1, -1, -1, -1}; // Packed contiguous, unused = -1
    std::string display_name_en;
    std::string display_name_ru;
    std::string primary_en, primary_ru;
    std::string secondary_en, secondary_ru;
    std::string curse_en, curse_ru;
    std::string error_en, error_ru;
};

struct MetaPreset {
    const char* label_en;
    const char* label_ru;
    GemArchetype archetype;
    GemShape shape;
    int rating;
    std::uint32_t primary_cat_id;
    std::uint32_t secondary_cat_id;
    std::uint32_t curse_cat_id;
};

// Database parsed from local dvdroot_ps4 GameParam + FMG files.
struct GemDatabase {
    bool loaded = false;

    // Indexed by (category_id, rank) -> GemEffectOption.
    std::vector<GemEffectOption> all_effects;

    // Query legal options for a given archetype & rating (already filtered by prefix conflicts).
    std::vector<GemEffectOption> LegalPrimaries(GemArchetype arch, int rating) const;
    std::vector<GemEffectOption> LegalSecondaries(GemArchetype arch, int rating,
                                                  std::uint32_t primary_cat_id) const;
    std::vector<GemEffectOption> LegalCurses(GemArchetype arch, int rating,
                                             std::uint32_t primary_cat_id,
                                             std::uint32_t secondary_cat_id) const;

    // Effective max rating for (archetype, shape, primary_cat_id) — handles special caps:
    //   - Loran Darkbeast Bolt (cat 161400) inside CursedMadman reaches Rating 20 (others cap at 18)
    //   - UncursedPure Droplet caps at Rating 14
    int EffectiveMaxRating(GemArchetype arch, GemShape shape, std::uint32_t primary_cat_id) const noexcept;
    bool IsShapeLegal(GemArchetype arch, GemShape shape, int rating) const noexcept;

    // Strict legality validator & resolver — returns valid=true ONLY for genuinely droppable gems.
    ResolvedGem ValidateAndResolve(const GemSpec& spec) const;
};

// Curated S-tier legitimate meta presets (every single one validated through ValidateAndResolve).
std::span<const MetaPreset> GetMetaPresets() noexcept;

// Lazy-loads the GemDatabase from the player's local dvdroot_ps4 files.
const GemDatabase& GetDatabase();

// Pure builder exposed for unit testing.
GemDatabase BuildDatabaseFromBuffers(std::span<const std::uint8_t> gameparam_bnd,
                                     std::span<const std::uint8_t> en_menu_bnd,
                                     std::span<const std::uint8_t> ru_menu_bnd);

} // namespace BbGemStudio

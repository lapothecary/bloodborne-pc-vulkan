// SPDX-License-Identifier: GPL-2.0-or-later
// Honest Blood Gem Studio (Level 2) for Bloodborne v1.09.
#include "bbport_gem_studio.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "bbport_game_art.h"
#include "bbport_item_names.h"

extern "C" {
int runtime_file_host_path(const char* guest, char* out, std::size_t size);
}

namespace BbGemStudio {
namespace {

using u8  = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using s32 = std::int32_t;
using s64 = std::int64_t;

// Engine-verified GemCategoryParam IDs for special fixed-pool archetypes.
constexpr u32 kCatColdAbyssalArc   = 231400u; // Pthumerian Elder (+35/+50/+65 Arcane scaling)
constexpr u32 kCatDarkbeastBolt    = 161400u; // Loran Darkbeast Bolt Abyssal (4+2 up to R20)
constexpr u32 kCatBrainsuckerFlatA =  50400u; // Brainsucker fixed flat Arcane (+65..+72.5)
constexpr u32 kSubGroupPhysical5   =   1015u; // Winter Lantern Droplet 5-tier physical subgroup

// Verified Bloodborne v1.09 drop archetypes backed by GemGenParam rows.
constexpr std::array<ArchetypeMeta, static_cast<std::size_t>(GemArchetype::Count)> kArchetypes = {{
    {GemArchetype::CursedWatcher, 1052600u, 11, 19, false, false, true, false, false, false,
     "Cursed Watcher (Pure Primary)", "Проклятый Хранитель (Чистый основной)",
     "FRC Depth 5 Merciless Watchers / Shotgun Watcher (max R19, no secondary)",
     "FRC Чаша 5: Беспощадные Хранители / Хранитель с дробовиком (макс. 19, без вторички)"},
    {GemArchetype::CursedAbyssal, 1050000u, 15, 20, true, false, true, false, false, false,
     "Cursed Abyssal / Depth 5 Boss", "Проклятый Бездны / Босс 5 глубины",
     "FRC Depth 5 L3/L4 Bosses: Headless BLB, Amygdala, Watchdog, Ebrietas (R20 = Abyssal)",
     "FRC Чаша 5 (3-4 слой): Кровопуск, Амигдала, Сторожевой пёс, Ибраитас (20 = Бездны)"},
    {GemArchetype::CursedColdAbyssal, 1052720u, 18, 20, true, false, true, true, false, false,
     "Cursed Cold Abyssal (Elder)", "Проклятый Холодный Бездны (Старейшина)",
     "FRC Depth 5 Pthumerian Elder (+65 ARC scaling at R20 + Half-Strength Curse)",
     "FRC Чаша 5: Старейшина Птумеру (+65 тайны на 20 ур. + ослабленное проклятие)"},
    {GemArchetype::CursedMadman, 1052500u, 15, 18, true, false, true, false, false, false,
     "Cursed Madman / Darkbeast (4+2)", "Проклятый Безумец / Тёмное чудовище (4+2)",
     "FRC Labyrinth Madman (max R18, double-tier secondary) & Loran Darkbeast Bolt (R20)",
     "FRC Безумец лабиринта (макс. 18, усил. вторичка) и Тёмное чудовище Лорана (Молния 20)"},
    {GemArchetype::CursedBrainsucker, 1050300u, 16, 19, true, true, true, false, false, false,
     "Cursed Brainsucker (Flat Arcane)", "Проклятый Мозгосос (Плоская тайна)",
     "FRC Depth 5 Brainsucker Boss (2-tier Primary + fixed +65..+72.5 Flat Arcane, max R19)",
     "FRC Чаша 5: Босс-Мозгосос (основной + фикс. +65..+72.5 плоской тайны, макс. 19)"},
    {GemArchetype::CursedDroplet, 1090010u, 13, 17, false, false, true, false, true, true,
     "Cursed Droplet (Winter Lantern)", "Проклятая Капля (Зимний Фонарь DLC)",
     "Fishing Hamlet Winter Lanterns (Droplet fits any slot, max R17 = +22.3% Phys)",
     "Рыбацкая деревня (DLC): Зимние Фонари (Капля в любой слот, макс. 17 = +22.3% физ.)"},
    {GemArchetype::UncursedPure, 50500u, 1, 19, false, false, false, false, false, true,
     "Clean / Uncursed (Pure)", "Чистый без проклятия (Основной)",
     "Non-cursed Dungeons & Main Game (no curse; Droplet capped at R14, max R19 = 21.8%)",
     "Обычные чаши и сюжет (без проклятия; Капля до 14 ур., макс. 19 = +21.8%)"},
    {GemArchetype::UncursedDual, 50000u, 1, 20, true, false, false, false, false, false,
     "Clean / Uncursed (Dual)", "Чистый без проклятия (Основной + Вторичка)",
     "Non-cursed Depth 5 Bosses (3-tier Primary + 1-tier Secondary, zero curse)",
     "Обычные боссы 5 глубины (основной + вторичка, полностью без проклятия)"},
}};

// Curated 100% legitimate S-tier meta presets (each validated live through ValidateAndResolve).
constexpr std::array<MetaPreset, 11> kMetaPresets = {{
    {"27.2% Phys (Watcher R19)", "27.2% Физ. (Хранитель 19)",
     GemArchetype::CursedWatcher, GemShape::Radial, 19, 171600u, 0u, 320200u},
    {"32.6% Blunt (Watcher R19)", "32.6% Дробящ. (Хранитель 19)",
     GemArchetype::CursedWatcher, GemShape::Radial, 19, 111600u, 0u, 320200u},
    {"32.6% Thrust (Watcher R19)", "32.6% Колющ. (Хранитель 19)",
     GemArchetype::CursedWatcher, GemShape::Radial, 19, 121600u, 0u, 320200u},
    {"31.5% Bloodtinge (Shotgun R18)", "31.5% Кровь (Хранитель 18)",
     GemArchetype::CursedWatcher, GemShape::Circle, 18, 131600u, 0u, 320200u},
    {"Heavy Abyssal +65 STR + 15 Phys (R20)", "Тяжёлый Бездны +65 Силы + 15 физ. (20)",
     GemArchetype::CursedAbyssal, GemShape::Radial, 20, 201500u, 79100u, 320200u},
    {"Cold Abyssal +65 ARC + 15 Fire (R20)", "Холодный Бездны +65 Тайны + 15 огня (20)",
     GemArchetype::CursedColdAbyssal, GemShape::Radial, 20, 231400u, 60100u, 320100u},
    {"Nourishing Abyssal 21.5% All + 15 (R20)", "Питающий Бездны 21.5% Все + 15 (20)",
     GemArchetype::CursedAbyssal, GemShape::Triangle, 20, 181500u, 79100u, 320200u},
    {"Tempering Abyssal 24.8% + 15 Phys (R20)", "Умеряющий Бездны 24.8% + 15 физ. (20)",
     GemArchetype::CursedAbyssal, GemShape::Radial, 20, 171500u, 79100u, 320200u},
    {"Madman 21% + 12% Full HP (R18)", "Безумец 21% + 12% при полн. ОЗ (18)",
     GemArchetype::CursedMadman, GemShape::Radial, 18, 171400u, 390200u, 320200u},
    {"Brainsucker 9.8% + 72.5 Arc (R19)", "Мозгосос 9.8% + 72.5 тайны (19)",
     GemArchetype::CursedBrainsucker, GemShape::Triangle, 19, 171200u, 50400u, 320200u},
    {"Winter Lantern 22.3% Droplet (R17)", "Зимний Фонарь 22.3% Капля (17)",
     GemArchetype::CursedDroplet, GemShape::Droplet, 17, 171500u, 0u, 320200u},
}};

template <typename T>
bool ReadBytesAt(std::span<const u8> bytes, std::size_t at, T& out) noexcept {
    if (at > bytes.size() || bytes.size() - at < sizeof(T)) {
        return false;
    }
    std::memcpy(&out, bytes.data() + at, sizeof(T));
    return true;
}

std::string ReadBnd4Name(std::span<const u8> bnd, std::size_t off, bool unicode) {
    std::string out;
    if (off >= bnd.size()) {
        return out;
    }
    if (unicode) {
        for (std::size_t p = off; p + 1 < bnd.size(); p += 2) {
            u16 ch = 0;
            std::memcpy(&ch, bnd.data() + p, 2);
            if (ch == 0) {
                break;
            }
            if (ch < 0x80) {
                out.push_back(static_cast<char>(ch));
            }
        }
    } else {
        for (std::size_t p = off; p < bnd.size() && bnd[p] != 0; ++p) {
            out.push_back(static_cast<char>(bnd[p]));
        }
    }
    const std::size_t slash = out.find_last_of("/\\");
    return slash == std::string::npos ? out : out.substr(slash + 1);
}

std::unordered_map<std::string, std::span<const u8>> ParseBnd4ByName(std::span<const u8> bnd) {
    std::unordered_map<std::string, std::span<const u8>> files;
    u32 count = 0;
    u64 entry_size = 0;
    if (bnd.size() < 0x40 || std::memcmp(bnd.data(), "BND4", 4) != 0 ||
        !ReadBytesAt(bnd, 0x0C, count) || !ReadBytesAt(bnd, 0x20, entry_size) ||
        entry_size < 0x24 || count > 4096) {
        return files;
    }
    const bool unicode_flag = (bnd[0x31] & 0x01u) != 0;
    for (u32 i = 0; i < count; ++i) {
        const std::size_t e = 0x40 + static_cast<std::size_t>(i) * static_cast<std::size_t>(entry_size);
        u64 size = 0;
        u32 offset = 0;
        u32 name_off = 0;
        if (!ReadBytesAt(bnd, e + 0x08, size) || !ReadBytesAt(bnd, e + 0x18, offset) ||
            !ReadBytesAt(bnd, e + 0x20, name_off) || offset > bnd.size() ||
            size > bnd.size() - offset) {
            continue;
        }
        bool is_utf16 = unicode_flag;
        if (!is_utf16 && name_off + 1 < bnd.size() && bnd[name_off] != 0 && bnd[name_off + 1] == 0) {
            is_utf16 = true;
        }
        std::string name = ReadBnd4Name(bnd, name_off, is_utf16);
        if (!name.empty()) {
            files.emplace(std::move(name), bnd.subspan(offset, static_cast<std::size_t>(size)));
        }
    }
    return files;
}

struct ParamRow {
    s64 id = 0;
    std::size_t data_offset = 0;
};

std::vector<ParamRow> ParseParam64Rows(std::span<const u8> blob) {
    std::vector<ParamRow> rows;
    u16 nrows = 0;
    if (blob.size() < 0x40 || !ReadBytesAt(blob, 0x0A, nrows) || nrows == 0) {
        return rows;
    }
    if (0x40 + static_cast<std::size_t>(nrows) * 24u > blob.size()) {
        return rows;
    }
    rows.reserve(nrows);
    for (u16 i = 0; i < nrows; ++i) {
        s64 rid = 0, doff = 0;
        const std::size_t rec = 0x40 + static_cast<std::size_t>(i) * 24u;
        if (ReadBytesAt(blob, rec, rid) && ReadBytesAt(blob, rec + 8, doff) && doff >= 0 &&
            static_cast<std::size_t>(doff) < blob.size()) {
            rows.push_back({rid, static_cast<std::size_t>(doff)});
        }
    }
    return rows;
}

std::vector<u8> LoadGameDcxFile(const char* guest_path) {
    char host_path[1024] = {};
    if (runtime_file_host_path(guest_path, host_path, sizeof(host_path)) != 0 || !host_path[0]) {
        return {};
    }
    std::ifstream f(std::filesystem::u8path(host_path), std::ios::binary | std::ios::ate);
    if (!f) {
        return {};
    }
    const std::streamsize sz = f.tellg();
    if (sz <= 0 || sz > 64 * 1024 * 1024) {
        return {};
    }
    std::vector<u8> raw(static_cast<std::size_t>(sz));
    f.seekg(0, std::ios::beg);
    if (!f.read(reinterpret_cast<char*>(raw.data()), sz)) {
        return {};
    }
    auto inflated = BbGameArt::InflateDcx(raw);
    return inflated ? std::move(*inflated) : std::vector<u8>{};
}

bool IsUsableText(const std::string& s) {
    return !s.empty() && s != "*" && s != " " &&
           s.find("NOT NEEDED") == std::string::npos &&
           s.find("НЕ ТРЕБУЕТСЯ") == std::string::npos;
}

std::uint32_t PrimaryGroupFor(GemArchetype arch) noexcept {
    switch (arch) {
    case GemArchetype::CursedWatcher:     return 16u;
    case GemArchetype::CursedAbyssal:     return 15u;
    case GemArchetype::CursedColdAbyssal: return 14u; // Strictly cat 231400
    case GemArchetype::CursedMadman:      return 14u;
    case GemArchetype::CursedBrainsucker: return 12u;
    case GemArchetype::CursedDroplet:     return 15u; // Strictly sub_group 1015
    case GemArchetype::UncursedPure:      return 14u;
    case GemArchetype::UncursedDual:      return 13u;
    default:                              return 0u;
    }
}

std::uint32_t SecondaryGroupFor(GemArchetype arch) noexcept {
    switch (arch) {
    case GemArchetype::CursedAbyssal:     return 1u;
    case GemArchetype::CursedColdAbyssal: return 1u;
    case GemArchetype::CursedMadman:      return 2u;
    case GemArchetype::CursedBrainsucker: return 4u; // Strictly cat 50400
    case GemArchetype::UncursedDual:      return 1u;
    default:                              return 0u;
    }
}

std::uint32_t CurseGroupFor(GemArchetype arch) noexcept {
    const auto& meta = GetArchetypeMeta(arch);
    if (!meta.has_curse) {
        return 0u;
    }
    return meta.half_curse ? 101u : 102u;
}

const GemEffectOption* FindEffect(const GemDatabase& db, u32 cat_id, int rank) noexcept {
    for (const auto& e : db.all_effects) {
        if (e.category_id == cat_id && static_cast<int>(e.rank) == rank) {
            return &e;
        }
    }
    return nullptr;
}

std::mutex g_db_mutex;
bool g_db_initialized = false;
GemDatabase g_db;

} // namespace

const ArchetypeMeta& GetArchetypeMeta(GemArchetype arch) noexcept {
    const auto idx = static_cast<std::size_t>(arch);
    return kArchetypes[idx < kArchetypes.size() ? idx : 0u];
}

std::span<const MetaPreset> GetMetaPresets() noexcept {
    return kMetaPresets;
}

int GemDatabase::EffectiveMaxRating(GemArchetype arch, GemShape shape,
                                    std::uint32_t primary_cat_id) const noexcept {
    const auto& meta = GetArchetypeMeta(arch);
    if (arch == GemArchetype::CursedMadman && primary_cat_id == kCatDarkbeastBolt) {
        return 20; // Loran Darkbeast Bolt Abyssal (gid 1053210 / 2053210)
    }
    if (arch == GemArchetype::UncursedPure && shape == GemShape::Droplet) {
        return 14; // Clean main-game Droplets cap at Rating 14 (e.g. 18% Tempering Droplet)
    }
    return meta.max_rating;
}

bool GemDatabase::IsShapeLegal(GemArchetype arch, GemShape shape, int rating) const noexcept {
    const auto& meta = GetArchetypeMeta(arch);
    if (meta.droplet_only) {
        return shape == GemShape::Droplet;
    }
    if (shape == GemShape::Droplet) {
        return meta.allow_droplet && rating <= 14;
    }
    return shape == GemShape::Radial || shape == GemShape::Triangle ||
           shape == GemShape::Waning || shape == GemShape::Circle;
}

std::vector<GemEffectOption> GemDatabase::LegalPrimaries(GemArchetype arch, int rating) const {
    std::vector<GemEffectOption> out;
    const u32 want_eg = PrimaryGroupFor(arch);
    if (want_eg == 0u) {
        return out;
    }
    std::unordered_map<u32, std::size_t> seen_prefix;
    for (const auto& e : all_effects) {
        if (static_cast<int>(e.rank) != rating) {
            continue;
        }
        if (arch == GemArchetype::CursedColdAbyssal) {
            if (e.category_id != kCatColdAbyssalArc) {
                continue;
            }
        } else if (arch == GemArchetype::CursedDroplet) {
            // Winter Lantern Droplets (gid 1090010) roll strictly from subGroup 1015 (physical family).
            if (e.effect_group != want_eg || e.sub_group != kSubGroupPhysical5) {
                continue;
            }
        } else if (arch == GemArchetype::CursedMadman && rating > 18) {
            // Only Loran Darkbeast Bolt (cat 161400) legally exceeds R18 in the 4+2 archetype.
            if (e.category_id != kCatDarkbeastBolt) {
                continue;
            }
        } else {
            if (e.effect_group != want_eg) {
                continue;
            }
            // Exclude duplicate weaker Heavy/Sharp/Cold scaling categories when the canonical
            // +65 Heavy (201500) or +65 Cold (231400) exists at the same prefix.
            if (e.category_id == 202500u || e.category_id == 212500u ||
                e.category_id == 202400u || e.category_id == 212400u) {
                continue;
            }
            // Cold Abyssal (+65 Arcane scaling, cat 231400) belongs to Pthumerian Elder (Half-Curse),
            // not Labyrinth Madman or UncursedPure.
            if (arch != GemArchetype::CursedColdAbyssal && e.category_id == kCatColdAbyssalArc) {
                continue;
            }
        }

        // Deduplicate by (prefix_id, text_en) so players never see confusing identical duplicates.
        const auto pit = seen_prefix.find(e.prefix_id);
        if (pit != seen_prefix.end()) {
            // Prefer canonical primary category (e.g., 201500 "+65 STR" over 202500 "+24.8 STR").
            if (e.category_id < out[pit->second].category_id) {
                out[pit->second] = e;
            }
            continue;
        }
        seen_prefix.emplace(e.prefix_id, out.size());
        out.push_back(e);
    }

    std::sort(out.begin(), out.end(), [](const GemEffectOption& a, const GemEffectOption& b) {
        return a.text_en < b.text_en;
    });
    return out;
}

std::vector<GemEffectOption> GemDatabase::LegalSecondaries(GemArchetype arch, int rating,
                                                           std::uint32_t primary_cat_id) const {
    std::vector<GemEffectOption> out;
    const auto& meta = GetArchetypeMeta(arch);
    if (!meta.has_secondary) {
        return out;
    }

    u32 primary_prefix = 0;
    if (const auto* p = FindEffect(*this, primary_cat_id, rating)) {
        primary_prefix = p->prefix_id;
    }

    if (meta.fixed_flat_arc_secondary) {
        if (const auto* fixed = FindEffect(*this, kCatBrainsuckerFlatA, rating)) {
            out.push_back(*fixed);
        }
        return out;
    }

    const u32 want_eg = SecondaryGroupFor(arch);
    std::unordered_map<u32, std::size_t> seen_prefix;
    for (const auto& e : all_effects) {
        if (static_cast<int>(e.rank) != rating || e.effect_group != want_eg) {
            continue;
        }
        // Bloodborne RollGemGenParam rule: secondary cannot share prefix_id with primary!
        if (primary_prefix != 0 && e.prefix_id == primary_prefix) {
            continue;
        }
        // Prefer clean spacing (79100 "Add physical ATK +15" over 80100 "Add physical ATK+15").
        const auto pit = seen_prefix.find(e.prefix_id);
        if (pit != seen_prefix.end()) {
            if (e.category_id < out[pit->second].category_id) {
                out[pit->second] = e;
            }
            continue;
        }
        seen_prefix.emplace(e.prefix_id, out.size());
        out.push_back(e);
    }

    std::sort(out.begin(), out.end(), [](const GemEffectOption& a, const GemEffectOption& b) {
        return a.text_en < b.text_en;
    });
    return out;
}

std::vector<GemEffectOption> GemDatabase::LegalCurses(GemArchetype arch, int rating,
                                                      std::uint32_t primary_cat_id,
                                                      std::uint32_t secondary_cat_id) const {
    std::vector<GemEffectOption> out;
    const u32 want_eg = CurseGroupFor(arch);
    if (want_eg == 0u) {
        return out;
    }

    u32 p_pref = 0, s_pref = 0;
    if (const auto* p = FindEffect(*this, primary_cat_id, rating)) {
        p_pref = p->prefix_id;
    }
    if (secondary_cat_id != 0) {
        if (const auto* s = FindEffect(*this, secondary_cat_id, rating)) {
            s_pref = s->prefix_id;
        }
    }

    for (const auto& e : all_effects) {
        if (static_cast<int>(e.rank) != rating || e.effect_group != want_eg) {
            continue;
        }
        // Bloodborne RollGemGenParam rule: curse cannot share prefix_id with primary or secondary
        // (e.g., cannot pair Nourishing ATK UP with ATK DOWN, or Beasthunter UP with Beasts DOWN).
        if ((p_pref != 0 && e.prefix_id == p_pref) || (s_pref != 0 && e.prefix_id == s_pref)) {
            continue;
        }
        out.push_back(e);
    }

    std::sort(out.begin(), out.end(), [](const GemEffectOption& a, const GemEffectOption& b) {
        return a.category_id < b.category_id;
    });
    return out;
}

ResolvedGem GemDatabase::ValidateAndResolve(const GemSpec& spec) const {
    ResolvedGem res{};
    if (!loaded) {
        res.error_en = "Blood Gem database not loaded.";
        res.error_ru = "База самоцветов не загружена.";
        return res;
    }
    const auto& meta = GetArchetypeMeta(spec.archetype);

    if (!IsShapeLegal(spec.archetype, spec.shape, spec.rating)) {
        res.error_en = "Selected shape is not obtainable for this gem archetype / rating.";
        res.error_ru = "Выбранная форма недоступна для этого типа самоцвета / рейтинга.";
        return res;
    }

    const int max_r = EffectiveMaxRating(spec.archetype, spec.shape, spec.primary_cat_id);
    if (spec.rating < meta.min_rating || spec.rating > max_r) {
        res.error_en = "Selected rating exceeds the maximum legitimately obtainable in-game.";
        res.error_ru = "Выбранный рейтинг превышает максимально возможный в игре.";
        return res;
    }

    // 1. Validate Primary against the exact legal pool.
    std::optional<GemEffectOption> primary;
    for (const auto& opt : LegalPrimaries(spec.archetype, spec.rating)) {
        if (opt.category_id == spec.primary_cat_id) {
            primary = opt;
            break;
        }
    }
    if (!primary) {
        res.error_en = "Selected primary effect is not legal for this archetype and rating.";
        res.error_ru = "Выбранный основной эффект нелегален для этого архетипа и рейтинга.";
        return res;
    }

    // 2. Validate Secondary (mandatory when meta.has_secondary, forbidden otherwise).
    std::optional<GemEffectOption> secondary;
    if (meta.has_secondary) {
        for (const auto& opt : LegalSecondaries(spec.archetype, spec.rating, primary->category_id)) {
            if (opt.category_id == spec.secondary_cat_id) {
                secondary = opt;
                break;
            }
        }
        if (!secondary) {
            res.error_en = "Selected secondary effect is not legal (or conflicts with primary).";
            res.error_ru = "Выбранный вторичный эффект нелегален (или конфликтует с основным).";
            return res;
        }
    } else if (spec.secondary_cat_id != 0u) {
        res.error_en = "This archetype cannot have a secondary effect.";
        res.error_ru = "У этого типа самоцвета не может быть вторичного эффекта.";
        return res;
    }

    // 3. Validate Curse (mandatory when meta.has_curse, forbidden otherwise).
    std::optional<GemEffectOption> curse;
    if (meta.has_curse) {
        for (const auto& opt : LegalCurses(spec.archetype, spec.rating, primary->category_id,
                                           secondary ? secondary->category_id : 0u)) {
            if (opt.category_id == spec.curse_cat_id) {
                curse = opt;
                break;
            }
        }
        if (!curse) {
            res.error_en = "A valid non-conflicting curse is mandatory for Cursed gems.";
            res.error_ru = "Для проклятого самоцвета обязательно валидное проклятие.";
            return res;
        }
    } else if (spec.curse_cat_id != 0u) {
        res.error_en = "Clean (non-cursed) gems cannot carry a curse.";
        res.error_ru = "Чистый самоцвет не может иметь проклятия.";
        return res;
    }

    // 4. Pack effects contiguously matching CreateGemGaitem (0x01A87E20) layout.
    res.valid = true;
    res.template_gen_id =
        (spec.archetype == GemArchetype::CursedMadman && primary->category_id == kCatDarkbeastBolt)
            ? 1053210u
            : meta.template_gen_id;
    res.shape_mask = ShapeMask(spec.shape);
    res.rating = spec.rating;
    res.is_cursed = curse.has_value();

    int slot = 0;
    res.effects[slot++] = static_cast<s32>(primary->effect_id);
    res.primary_en = primary->text_en;
    res.primary_ru = primary->text_ru;
    if (secondary) {
        res.effects[slot++] = static_cast<s32>(secondary->effect_id);
        res.secondary_en = secondary->text_en;
        res.secondary_ru = secondary->text_ru;
    }
    if (curse) {
        res.effects[slot++] = static_cast<s32>(curse->effect_id);
        res.curse_en = curse->text_en;
        res.curse_ru = curse->text_ru;
    }

    const std::string& base_en = primary->gem_name_en.empty() ? primary->text_en : primary->gem_name_en;
    const std::string& base_ru = primary->gem_name_ru.empty() ? primary->text_ru : primary->gem_name_ru;
    res.display_name_en = res.is_cursed ? ("Cursed " + base_en) : base_en;
    res.display_name_ru = res.is_cursed ? ("Проклятый: " + base_ru) : base_ru;
    return res;
}

GemDatabase BuildDatabaseFromBuffers(std::span<const u8> gameparam_bnd,
                                     std::span<const u8> en_menu_bnd,
                                     std::span<const u8> ru_menu_bnd) {
    GemDatabase db{};
    const auto params = ParseBnd4ByName(gameparam_bnd);
    const auto it_cat = params.find("GemCategoryParam.param");
    const auto it_eff = params.find("GemeffectParam.param");
    if (it_cat == params.end() || it_eff == params.end()) {
        return db;
    }

    const auto en_gem_names = BbItemNames::GameText(en_menu_bnd, 31);
    const auto en_eff_names = BbItemNames::GameText(en_menu_bnd, 35);
    const auto ru_gem_names = BbItemNames::GameText(ru_menu_bnd, 31);
    const auto ru_eff_names = BbItemNames::GameText(ru_menu_bnd, 35);

    struct CatRecord {
        u32 effect_group = 0;
        u32 sub_group = 0;
        u32 prefix_id = 0;
    };
    std::unordered_map<u32, CatRecord> cats;
    const auto cat_rows = ParseParam64Rows(it_cat->second);
    cats.reserve(cat_rows.size());
    for (const auto& r : cat_rows) {
        if (r.id <= 0 || r.data_offset + 0x18u > it_cat->second.size()) {
            continue;
        }
        u32 eg = 0, sg = 0, pref = 0;
        (void)ReadBytesAt(it_cat->second, r.data_offset + 0x08u, eg);
        (void)ReadBytesAt(it_cat->second, r.data_offset + 0x0Cu, sg);
        (void)ReadBytesAt(it_cat->second, r.data_offset + 0x10u, pref);
        // Only load active Blood Gem categories (primaries 12..16, secondaries 1..4, curses 101..102).
        const bool active_group = (eg >= 1u && eg <= 4u) || (eg >= 12u && eg <= 16u) ||
                                  eg == 101u || eg == 102u;
        if (active_group) {
            cats.emplace(static_cast<u32>(r.id), CatRecord{eg, sg, pref});
        }
    }

    // Deduplicate (category_id, rank) keeping the lowest canonical GemeffectParam ID.
    std::map<std::pair<u32, u8>, GemEffectOption> by_cat_rank;
    const auto eff_rows = ParseParam64Rows(it_eff->second);
    for (const auto& r : eff_rows) {
        if (r.id <= 0 || r.data_offset + 0x24u > it_eff->second.size()) {
            continue;
        }
        const u32 eid = static_cast<u32>(r.id);
        s32 cat = 0, rank = 0, name_off = 0;
        (void)ReadBytesAt(it_eff->second, r.data_offset + 0x04u, cat);
        (void)ReadBytesAt(it_eff->second, r.data_offset + 0x08u, rank);
        (void)ReadBytesAt(it_eff->second, r.data_offset + 0x1Cu, name_off);
        if (cat <= 0 || rank < 1 || rank > 20) {
            continue;
        }
        const auto cit = cats.find(static_cast<u32>(cat));
        if (cit == cats.end()) {
            continue; // Exclude unused legacy categories not present in GemCategoryParam
        }
        const auto en_it = en_eff_names.find(eid);
        if (en_it == en_eff_names.end() || !IsUsableText(en_it->second)) {
            continue;
        }
        const auto key = std::make_pair(static_cast<u32>(cat), static_cast<u8>(rank));
        if (by_cat_rank.find(key) != by_cat_rank.end()) {
            continue;
        }

        GemEffectOption opt{};
        opt.category_id = static_cast<u32>(cat);
        opt.effect_group = cit->second.effect_group;
        opt.sub_group = cit->second.sub_group;
        opt.prefix_id = cit->second.prefix_id;
        opt.effect_id = eid;
        opt.name_offset = name_off;
        opt.rank = static_cast<u8>(rank);
        opt.text_en = en_it->second;
        if (const auto ru_it = ru_eff_names.find(eid);
            ru_it != ru_eff_names.end() && IsUsableText(ru_it->second)) {
            opt.text_ru = ru_it->second;
        } else {
            opt.text_ru = opt.text_en;
        }

        if (name_off >= 0) {
            const u32 fmg_id = 1000000u + static_cast<u32>(name_off);
            if (const auto gn = en_gem_names.find(fmg_id);
                gn != en_gem_names.end() && IsUsableText(gn->second)) {
                opt.gem_name_en = gn->second;
            }
            if (const auto rgn = ru_gem_names.find(fmg_id);
                rgn != ru_gem_names.end() && IsUsableText(rgn->second)) {
                opt.gem_name_ru = rgn->second;
            } else {
                opt.gem_name_ru = opt.gem_name_en;
            }
        }
        by_cat_rank.emplace(key, std::move(opt));
    }

    db.all_effects.reserve(by_cat_rank.size());
    for (auto& [k, opt] : by_cat_rank) {
        (void)k;
        db.all_effects.push_back(std::move(opt));
    }
    db.loaded = !db.all_effects.empty();
    return db;
}

const GemDatabase& GetDatabase() {
    std::scoped_lock lock{g_db_mutex};
    if (!g_db_initialized) {
        g_db_initialized = true;
        const auto gp = LoadGameDcxFile("/app0/dvdroot_ps4/param/gameparam/gameparam.parambnd.dcx");
        auto en_menu = LoadGameDcxFile("/app0/dvdroot_ps4/msg/engus/menu.msgbnd.dcx");
        if (en_menu.empty()) {
            en_menu = LoadGameDcxFile("/app0/dvdroot_ps4/msg/enggb/menu.msgbnd.dcx");
        }
        const auto ru_menu = LoadGameDcxFile("/app0/dvdroot_ps4/msg/rusru/menu.msgbnd.dcx");
        g_db = BuildDatabaseFromBuffers(gp, en_menu, ru_menu);
        std::printf("GemStudio: loaded %zu legal gem effects from dvdroot_ps4\n", g_db.all_effects.size());
    }
    return g_db;
}

} // namespace BbGemStudio

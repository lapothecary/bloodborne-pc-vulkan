// SPDX-License-Identifier: GPL-2.0-or-later
// Unit test for BbItemSpawner UTF-8 case folding, filtering, and GameParam/FMG catalog builder.
#include "bbport_game_art.h"
#include "bbport_gem_studio.h"
#include "bbport_item_spawner.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

std::vector<std::uint8_t> ReadInflatedDcx(const std::filesystem::path& path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f) {
        return {};
    }
    const std::streamsize sz = f.tellg();
    if (sz <= 0) {
        return {};
    }
    std::vector<std::uint8_t> raw(static_cast<std::size_t>(sz));
    f.seekg(0, std::ios::beg);
    if (!f.read(reinterpret_cast<char*>(raw.data()), sz)) {
        return {};
    }
    auto out = BbGameArt::InflateDcx(raw);
    return out ? std::move(*out) : std::vector<std::uint8_t>{};
}

void TestUtf8FoldingAndSearch() {
    assert(BbItemSpawner::FoldUtf8Lower("Saw Cleaver +10") == "saw cleaver +10");
    assert(BbItemSpawner::FoldUtf8Lower("ЧИКАГЕ") == "чикаге");
    assert(BbItemSpawner::FoldUtf8Lower("Ёж И Ярнам") == "ёж и ярнам");

    BbItemSpawner::CatalogEntry e{};
    e.name_en = "Lost Chikage";
    e.name_ru = "Утерянный Чикаге";
    e.search_en = BbItemSpawner::FoldUtf8Lower(e.name_en);
    e.search_ru = BbItemSpawner::FoldUtf8Lower(e.name_ru);

    assert(BbItemSpawner::MatchesQuery(e, BbItemSpawner::FoldUtf8Lower("CHIKAGE")));
    assert(BbItemSpawner::MatchesQuery(e, BbItemSpawner::FoldUtf8Lower("Чикаге")));
    assert(BbItemSpawner::MatchesQuery(e, BbItemSpawner::FoldUtf8Lower("утерянный")));
    assert(!BbItemSpawner::MatchesQuery(e, BbItemSpawner::FoldUtf8Lower("blood rock")));
}

void TestRealGameAssetsIfPresent() {
    const std::filesystem::path root = "/home/kekw3/Documents/BloodBorne/CUSA03173/dvdroot_ps4";
    if (!std::filesystem::exists(root / "param/gameparam/gameparam.parambnd.dcx")) {
        std::printf("ItemSpawner test: skipping local dvdroot_ps4 check (assets not present)\n");
        return;
    }

    const auto gp      = ReadInflatedDcx(root / "param/gameparam/gameparam.parambnd.dcx");
    const auto en_item = ReadInflatedDcx(root / "msg/engus/item.msgbnd.dcx");
    const auto en_menu = ReadInflatedDcx(root / "msg/engus/menu.msgbnd.dcx");
    const auto ru_item = ReadInflatedDcx(root / "msg/rusru/item.msgbnd.dcx");
    const auto ru_menu = ReadInflatedDcx(root / "msg/rusru/menu.msgbnd.dcx");
    assert(!gp.empty() && !en_item.empty() && !en_menu.empty());

    const auto catalog = BbItemSpawner::BuildCatalogFromBuffers(gp, en_item, en_menu, ru_item, ru_menu);
    std::array<std::size_t, static_cast<std::size_t>(BbItemSpawner::Category::Count)> counts{};
    std::size_t oath_runes = 0;

    bool saw_chikage_10 = false;
    bool saw_lost_chikage = false;
    bool saw_wooden_shield_0 = false;
    bool saw_blood_rock = false;
    bool saw_milkweed = false;
    bool saw_pthumeru = false;

    for (const auto& e : catalog) {
        counts[static_cast<std::size_t>(e.category)]++;
        if (e.is_oath_rune) {
            oath_runes++;
        }
        // Cut/dummy IDs must never appear.
        if (e.category == BbItemSpawner::Category::Weapons) {
            assert(e.raw_id != 1000000u); // Bare Fists
            if (e.raw_id == 2000000u && e.max_upgrade == 10u && e.name_en == "Chikage" &&
                e.name_ru == "Чикаге") {
                saw_chikage_10 = true;
            }
            if (e.raw_id == 2020000u && e.max_upgrade == 10u) {
                saw_lost_chikage = true;
            }
            if (e.raw_id == 19000000u && e.max_upgrade == 0u) {
                saw_wooden_shield_0 = true;
            }
        }
        if (e.category == BbItemSpawner::Category::Consumables ||
            e.category == BbItemSpawner::Category::KeyItems ||
            e.category == BbItemSpawner::Category::Materials ||
            e.category == BbItemSpawner::Category::Chalices) {
            assert(e.raw_id != 705u);
            assert(e.raw_id != 901u);
            assert(!(e.raw_id >= 800u && e.raw_id <= 899u));
            assert(!(e.raw_id >= 1600u && e.raw_id <= 1699u));
            if (e.category == BbItemSpawner::Category::Materials && e.raw_id == 3030u &&
                e.max_stack == 99u) {
                saw_blood_rock = true;
            }
            if (e.category == BbItemSpawner::Category::Chalices && e.raw_id == 6109u) {
                saw_pthumeru = true;
            }
        }
        if (e.category == BbItemSpawner::Category::Runes) {
            assert(e.raw_id != 104002u); // Cut Guidance +30%
            assert(!e.desc_en.empty());
            if (e.raw_id == 200050u && e.is_oath_rune && e.name_en == "Milkweed") {
                saw_milkweed = true;
            }
        }
    }

    std::printf(
        "ItemSpawner catalog: total=%zu (Weapons=%zu Armor=%zu Consumables=%zu Materials=%zu "
        "Chalices=%zu Runes=%zu [Oath=%zu] KeyItems=%zu)\n",
        catalog.size(),
        counts[0], counts[1], counts[2], counts[3], counts[4], counts[5], oath_runes, counts[6]);

    assert(counts[0] == 94u);   // Weapons
    assert(counts[1] == 126u);  // Armor
    assert(counts[2] >= 70u);   // Consumables & Tools
    assert(counts[3] == 27u);   // Materials
    assert(counts[4] == 25u);   // Chalices
    assert(counts[5] == 72u);   // Legitimate Caryll Runes
    assert(oath_runes == 6u);   // All 6 Oath / Covenant runes
    assert(counts[6] >= 45u);   // Key Items

    assert(saw_chikage_10);
    assert(saw_lost_chikage);
    assert(saw_wooden_shield_0);
    assert(saw_blood_rock);
    assert(saw_milkweed);
    assert(saw_pthumeru);

    // ---- Blood Gem Studio (Level 2) legality & S-tier preset verification ----
    const auto gem_db = BbGemStudio::BuildDatabaseFromBuffers(gp, en_menu, ru_menu);
    assert(gem_db.loaded && gem_db.all_effects.size() > 1500u);

    // 1. Every curated S-tier Meta Preset MUST pass strict legality validation and resolve intact text/IDs.
    auto check_clean_text = [](const std::string& s) {
        assert(!s.empty());
        for (unsigned char c : s) {
            assert(c >= 0x20u && c != 0x7Fu);
        }
    };
    for (const auto& p : BbGemStudio::GetMetaPresets()) {
        BbGemStudio::GemSpec sp{p.archetype, p.shape, p.rating,
                                p.primary_cat_id, p.secondary_cat_id, p.curse_cat_id};
        const auto r = gem_db.ValidateAndResolve(sp);
        if (!r.valid) {
            std::fprintf(stderr, "Preset FAILED: %s -> %s\n", p.label_en, r.error_en.c_str());
        }
        assert(r.valid);
        assert(r.effects[0] > 0);
        check_clean_text(r.display_name_en);
        check_clean_text(r.display_name_ru);
        check_clean_text(r.primary_en);
        check_clean_text(r.primary_ru);
        assert(r.shape_mask == BbGemStudio::ShapeMask(p.shape));

        int next_slot = 1;
        if (p.secondary_cat_id != 0u) {
            assert(r.effects[next_slot] > 0);
            check_clean_text(r.secondary_en);
            check_clean_text(r.secondary_ru);
            ++next_slot;
        } else {
            assert(r.secondary_en.empty() && r.secondary_ru.empty());
        }
        if (p.curse_cat_id != 0u) {
            assert(r.is_cursed);
            assert(r.effects[next_slot] > 0);
            check_clean_text(r.curse_en);
            check_clean_text(r.curse_ru);
            if (p.curse_cat_id == 320200u || p.curse_cat_id == 320100u) {
                assert(r.curse_en.find("stamina") != std::string::npos);
            }
            ++next_slot;
        } else {
            assert(!r.is_cursed && r.curse_en.empty() && r.curse_ru.empty());
        }
        for (int k = next_slot; k < 6; ++k) {
            assert(r.effects[k] == -1);
        }
    }

    // 2. Loran Darkbeast Bolt Abyssal R20 (cat 161400 + flat bolt 70200 + stamina curse 320200).
    {
        BbGemStudio::GemSpec darkbeast{BbGemStudio::GemArchetype::CursedMadman,
                                       BbGemStudio::GemShape::Waning, 20, 161400u, 70200u, 320200u};
        const auto r = gem_db.ValidateAndResolve(darkbeast);
        assert(r.valid && r.template_gen_id == 1053210u && r.effects[0] > 0 && r.effects[1] > 0 &&
               r.effects[2] > 0 && r.effects[3] == -1);
        check_clean_text(r.primary_en);
        check_clean_text(r.secondary_en);
        check_clean_text(r.curse_en);
        assert(r.curse_en.find("stamina") != std::string::npos);
    }

    // 3. STRICT ILLEGAL / HACKED GEM REJECTIONS (all MUST return valid == false).
    // 3a. Watcher Rating 20 (unobtainable 28.1% Phys):
    assert(!gem_db.ValidateAndResolve(
        {BbGemStudio::GemArchetype::CursedWatcher, BbGemStudio::GemShape::Radial, 20, 171600u, 0u, 320200u}).valid);
    // 3b. Watcher with a secondary effect:
    assert(!gem_db.ValidateAndResolve(
        {BbGemStudio::GemArchetype::CursedWatcher, BbGemStudio::GemShape::Radial, 19, 171600u, 79100u, 320200u}).valid);
    // 3c. Cursed Watcher / Abyssal WITHOUT a curse:
    assert(!gem_db.ValidateAndResolve(
        {BbGemStudio::GemArchetype::CursedWatcher, BbGemStudio::GemShape::Radial, 19, 171600u, 0u, 0u}).valid);
    assert(!gem_db.ValidateAndResolve(
        {BbGemStudio::GemArchetype::CursedAbyssal, BbGemStudio::GemShape::Radial, 20, 201500u, 79100u, 0u}).valid);
    // 3d. Abyssal or Watcher as Droplet (fits-any-slot exploit):
    assert(!gem_db.ValidateAndResolve(
        {BbGemStudio::GemArchetype::CursedWatcher, BbGemStudio::GemShape::Droplet, 19, 171600u, 0u, 320200u}).valid);
    assert(!gem_db.ValidateAndResolve(
        {BbGemStudio::GemArchetype::CursedAbyssal, BbGemStudio::GemShape::Droplet, 20, 201500u, 79100u, 320200u}).valid);
    // 3e. Winter Lantern Droplet > R17 or non-Droplet shape:
    assert(!gem_db.ValidateAndResolve(
        {BbGemStudio::GemArchetype::CursedDroplet, BbGemStudio::GemShape::Droplet, 18, 171500u, 0u, 320200u}).valid);
    assert(!gem_db.ValidateAndResolve(
        {BbGemStudio::GemArchetype::CursedDroplet, BbGemStudio::GemShape::Radial, 17, 171500u, 0u, 320200u}).valid);
    // 3f. Madman Physical > R18:
    assert(!gem_db.ValidateAndResolve(
        {BbGemStudio::GemArchetype::CursedMadman, BbGemStudio::GemShape::Radial, 19, 171400u, 390200u, 320200u}).valid);
    // 3g. Same prefix_id conflicts (Nourishing + ATK DOWN curse; Beasthunter + Beasts DOWN; Fool's + Fool's):
    assert(!gem_db.ValidateAndResolve(
        {BbGemStudio::GemArchetype::CursedAbyssal, BbGemStudio::GemShape::Triangle, 20, 181500u, 79100u, 190200u}).valid);
    assert(!gem_db.ValidateAndResolve(
        {BbGemStudio::GemArchetype::CursedWatcher, BbGemStudio::GemShape::Radial, 19, 241600u, 0u, 250200u}).valid);
    assert(!gem_db.ValidateAndResolve(
        {BbGemStudio::GemArchetype::CursedMadman, BbGemStudio::GemShape::Radial, 18, 391400u, 390200u, 320200u}).valid);
    // 3h. Cold Abyssal using full-strength curse (must use half-curse eg101) or wrong primary:
    assert(!gem_db.ValidateAndResolve(
        {BbGemStudio::GemArchetype::CursedColdAbyssal, BbGemStudio::GemShape::Radial, 20, 231400u, 60100u, 320200u}).valid);
    // 3i. Uncursed Pure Droplet > R14 or carrying a curse:
    assert(!gem_db.ValidateAndResolve(
        {BbGemStudio::GemArchetype::UncursedPure, BbGemStudio::GemShape::Droplet, 15, 171400u, 0u, 0u}).valid);
    assert(!gem_db.ValidateAndResolve(
        {BbGemStudio::GemArchetype::UncursedPure, BbGemStudio::GemShape::Radial, 15, 171400u, 0u, 320200u}).valid);
    assert(gem_db.ValidateAndResolve(
        {BbGemStudio::GemArchetype::UncursedPure, BbGemStudio::GemShape::Droplet, 14, 171400u, 0u, 0u}).valid);

    std::printf("GemStudio: %zu legal effects, 11/11 S-tier presets + 15/15 anti-exploit checks PASS\n",
                gem_db.all_effects.size());
}

} // namespace

int main() {
    TestUtf8FoldingAndSearch();
    TestRealGameAssetsIfPresent();
    std::printf("PASS: BbItemSpawner UTF-8 search and verified catalog builder\n");
    return 0;
}

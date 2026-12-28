// SPDX-License-Identifier: GPL-2.0-or-later
// Unit test for BbItemSpawner UTF-8 case folding, filtering, and GameParam/FMG catalog builder.
#include "bbport_game_art.h"
#include "bbport_gem_studio.h"
#include "bbport_item_spawner.h"
#include "bbport_respec.h"
#include "bbport_cheats.h"

#include <array>
#include <cassert>
#include <cmath>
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
        // Every single item in the catalog must carry a verified non-zero GameParam iconId!
        assert(e.icon_id > 0u);
        if (e.category == BbItemSpawner::Category::Weapons) {
            assert(e.icon_id >= 1000u && e.icon_id < 1072u);
        } else if (e.category == BbItemSpawner::Category::Armor) {
            assert(e.icon_id >= 2000u && e.icon_id < 2288u);
        } else if (e.category == BbItemSpawner::Category::Runes) {
            assert(e.icon_id >= 1144u && e.icon_id < 1288u);
        } else {
            assert(e.icon_id < 432u);
        }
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

    // Verify BbRespec dynamic Origin catalog & exact math against real CUSA03173 GameParam + FMGs.
    const auto respec_cat = BbRespec::BuildCatalogFromBuffers(gp, en_menu, ru_menu);
    assert(respec_cat.loaded);
    assert(respec_cat.origins.size() == BbRespec::kOriginCount);
    assert(respec_cat.origins[0].name_en == "Milquetoast");
    assert(respec_cat.origins[0].name_ru == "Робкий");
    assert(respec_cat.origins[0].base_level == 10);
    assert((respec_cat.origins[0].base_stats == std::array<std::int32_t, 6>{11, 10, 12, 10, 9, 8}));
    assert(respec_cat.origins[8].name_en == "Waste of Skin");
    assert(respec_cat.origins[8].name_ru == "Ничтожество");
    assert(respec_cat.origins[8].base_level == 4);
    assert((respec_cat.origins[8].base_stats == std::array<std::int32_t, 6>{10, 9, 10, 9, 7, 9}));
    for (const auto& org : respec_cat.origins) {
        std::int32_t sum = 0;
        for (std::int32_t s : org.base_stats) {
            sum += s;
        }
        assert(sum - 50 == org.base_level);
        assert(!org.name_en.empty());
        assert(!org.name_ru.empty());
    }

    // Exact Bloodborne HP / Stamina / Level-up cost curves:
    assert(BbRespec::ComputeBaseMaxHp(30, respec_cat.hp_graph) == 1100);
    assert(BbRespec::ComputeBaseMaxHp(50, respec_cat.hp_graph) == 1500);
    assert(BbRespec::ComputeBaseMaxHp(99, respec_cat.hp_graph) == 1900);
    assert(BbRespec::ComputeBaseMaxStamina(40) == 160);
    assert(BbRespec::ComputeBaseMaxStamina(99) == 170);
    assert(BbRespec::CostToLevelUp(4, respec_cat.level_cost) == 724);
    assert(BbRespec::CostToLevelUp(120, respec_cat.level_cost) == 92115);
    assert(BbRespec::EchoDeltaBetweenLevels(120, 10, respec_cat.level_cost) ==
           -BbRespec::EchoDeltaBetweenLevels(10, 120, respec_cat.level_cost));
    assert(BbRespec::EchoDeltaBetweenLevels(120, 10, respec_cat.level_cost) > 3'000'000);

    // Validation for Respec plans (FreeEdit sandbox vs HonestEchoes economy):
    // (a) Stat below new Origin's base is always rejected.
    const auto bad_below_min = BbRespec::EvaluatePlan(
        respec_cat, BbRespec::Mode::FreeEdit, 120, 0, 5, {50, 20, 10, 50, 20, 20}); // Military Vet STR min=14
    assert(!bad_below_min.valid);
    // (b) FreeEdit allows unrestricted BL 544 (all 99) or BL 4 Origin switch with 0 Echoes cost.
    const auto ok_all99 = BbRespec::EvaluatePlan(
        respec_cat, BbRespec::Mode::FreeEdit, 4, 0, 7, {99, 99, 99, 99, 99, 99});
    assert(ok_all99.valid && ok_all99.new_level == 544 && ok_all99.echo_delta == 0);
    // (c) HonestEchoes allows same-BL Origin switch at 0 Echoes cost, exact refund on drop, blocks unpaid raise, allows paid raise.
    const auto ok_switch = BbRespec::EvaluatePlan(
        respec_cat, BbRespec::Mode::HonestEchoes, 120, 0, 7, {50, 20, 20, 15, 5, 60}); // sum=170 => BL 120
    assert(ok_switch.valid && ok_switch.new_level == 120 && ok_switch.echo_delta == 0);
    const auto ok_refund = BbRespec::EvaluatePlan(
        respec_cat, BbRespec::Mode::HonestEchoes, 120, 0, 0, respec_cat.origins[0].base_stats);
    assert(ok_refund.valid && ok_refund.new_level == 10 &&
           ok_refund.echo_delta == BbRespec::EchoDeltaBetweenLevels(120, 10, respec_cat.level_cost));
    const auto bad_poor = BbRespec::EvaluatePlan(
        respec_cat, BbRespec::Mode::HonestEchoes, 10, 100, 0, {12, 10, 12, 10, 9, 8});
    assert(!bad_poor.valid);
    const auto ok_paid = BbRespec::EvaluatePlan(
        respec_cat, BbRespec::Mode::HonestEchoes, 10, 1000, 0, {12, 10, 12, 10, 9, 8});
    assert(ok_paid.valid && ok_paid.new_level == 11 &&
           ok_paid.echo_delta == -BbRespec::CostToLevelUp(10, respec_cat.level_cost));

    std::printf("Respec: 9/9 Origins, exact HP/Stamina/Echoes curves, and anti-exploit checks PASS\n");
}

void TestCheatsPureSafety() {
    BbCheats::ToggleState t{};
    assert(!t.AnyActive());
    assert(BbCheats::ComputeDesiredChrFlags(t) == 0u);
    t.god_mode = true;
    t.no_damage = true;
    t.inf_stamina = true;
    t.inf_consumables = true;
    assert(t.AnyActive());
    const auto mask = BbCheats::ComputeDesiredChrFlags(t);
    assert((mask & BbCheats::Vma::ChrFlagNoDead) != 0u);
    assert((mask & BbCheats::Vma::ChrFlagNoDamage) != 0u);
    assert((mask & BbCheats::Vma::ChrFlagNoHit) == 0u);
    assert((mask & BbCheats::Vma::ChrFlagNoStamina) != 0u);
    assert((mask & BbCheats::Vma::ChrFlagNoGoodsConsume) != 0u);
    static_assert(BbCheats::Vma::ChrFlagNoAttack == 0x0020u,
                  "ChrFlagNoAttack must match eboot.bin 0x15279ff");
    static_assert(BbCheats::Vma::ChrFlagNoMove == 0x0040u,
                  "ChrFlagNoMove must match eboot.bin 0x1527afd");

    // Friendly NPCs (6), Host (19), Co-op Guest (20), Invader (21) must NEVER be targeted by Kill Nearby.
    assert(!BbCheats::IsHostileEnemyTeam(6));
    assert(!BbCheats::IsHostileEnemyTeam(19));
    assert(!BbCheats::IsHostileEnemyTeam(20));
    assert(!BbCheats::IsHostileEnemyTeam(21));
    assert(BbCheats::IsHostileEnemyTeam(23));
    assert(BbCheats::IsHostileEnemyTeam(24));
    assert(BbCheats::IsHostileEnemyTeam(25));

    // Flight & NoMapHit toggles + ChrFlagNoMove + fly-gated NoMapHit + 3D camera-directed velocity math.
    BbCheats::ToggleState ft{};
    assert(!BbCheats::ShouldEnableNoMapHit(ft));
    ft.no_map_hit = true;
    assert(ft.AnyActive());
    assert(!BbCheats::ShouldEnableNoMapHit(ft)); // Strictly OFF while Flight is OFF (never fall through floors)
    assert((BbCheats::ComputeDesiredChrFlags(ft) & BbCheats::Vma::ChrFlagNoMove) == 0u);
    ft.fly = true;
    assert(BbCheats::ShouldEnableNoMapHit(ft));  // Active only when BOTH Fly and NoMapHit are ON
    assert((BbCheats::ComputeDesiredChrFlags(ft) & BbCheats::Vma::ChrFlagNoMove) != 0u);
    ft.no_map_hit = false;
    assert(!BbCheats::ShouldEnableNoMapHit(ft)); // Fly ON + NoMapHit OFF -> normal solid collision
    ft.no_map_hit = true;
    ft.fly = false;
    assert(!BbCheats::ShouldEnableNoMapHit(ft)); // Turning Fly OFF immediately disables NoMapHit

    const float fwd_up45[3] = {0.0f, 0.70710678f, 0.70710678f};
    const float right_x[3]  = {1.0f, 0.0f, 0.0f};
    float d[3]{};
    // Normal forward along 45-degree pitch camera for 0.5s -> 4.0m total along fwd_up45
    BbCheats::ComputeFlightDelta(fwd_up45, right_x, 1.0f, 0.0f, 0.0f, false, false, 0.5f, d);
    assert(std::fabs(d[0]) < 1e-4f);
    assert(std::fabs(d[1] - 4.0f * 0.70710678f) < 1e-3f);
    assert(std::fabs(d[2] - 4.0f * 0.70710678f) < 1e-3f);
    // Fast (Shift, 24 m/s) strafe right for 0.25s -> +6.0m on X
    BbCheats::ComputeFlightDelta(fwd_up45, right_x, 0.0f, 1.0f, 0.0f, true, false, 0.25f, d);
    assert(std::fabs(d[0] - 6.0f) < 1e-3f && std::fabs(d[1]) < 1e-4f && std::fabs(d[2]) < 1e-4f);
    // Slow (Alt/Walk, 2.4 m/s) vertical up for 0.5s -> +1.2m on Y
    BbCheats::ComputeFlightDelta(fwd_up45, right_x, 0.0f, 0.0f, 1.0f, false, true, 0.5f, d);
    assert(std::fabs(d[0]) < 1e-4f && std::fabs(d[1] - 1.2f) < 1e-3f && std::fabs(d[2]) < 1e-4f);
    // Diagonal input normalized (magnitude == 8.0 * 1.0 == 8.0m, not 8*sqrt(2))
    const float fwd_z[3] = {0.0f, 0.0f, 1.0f};
    BbCheats::ComputeFlightDelta(fwd_z, right_x, 1.0f, 1.0f, 0.0f, false, false, 1.0f, d);
    const float diag_len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    assert(std::fabs(diag_len - 8.0f) < 1e-3f);

    // Unlock All Lamps (Portals) filter: accepts all 44 playable lamps + 5 headstone flags, rejects non-lamp flags.
    BbCheats::ToggleState lt{};
    lt.unlock_all_lamps = true;
    assert(lt.AnyActive());
    assert(BbCheats::ComputeDesiredChrFlags(lt) == 0u);
    for (std::int32_t hf = 12105030; hf <= 12105034; ++hf) {
        assert(BbCheats::IsUnlockableLampOrHeadstoneFlag(hf));
    }
    assert(!BbCheats::IsUnlockableLampOrHeadstoneFlag(12105029));
    assert(!BbCheats::IsUnlockableLampOrHeadstoneFlag(12105035));
    // Sample lamps across all 5 Headstones (Yharnam, Frontier, Unseen, Nightmare, DLC):
    for (std::int32_t lf : {12417810, 12417870, 12407810, 12207810, 12707810, 12807870,
                            12507810, 12117810, 12607810, 13307810, 13407810, 13407870, 13607850}) {
        assert(BbCheats::IsUnlockableLampOrHeadstoneFlag(lf));
    }
    // Reject non-lamp flags (quest/boss/blocked-lamp/warp-trigger/chalice):
    for (std::int32_t bad : {-1, 0, 6899, 9801, 12417811, 12417820, 12417890, 12907810, 72102413}) {
        assert(!BbCheats::IsUnlockableLampOrHeadstoneFlag(bad));
    }

    // Coordinate Teleport parser & packed-map -> default bonfire resolution:
    assert(BbCheats::ParseMapCodeString("m22_00") == 0x16000000u);
    assert(BbCheats::ParseMapCodeString("[Loc] Central Yharnam [m24_01] | Pos=(1,2,3)") == 0x18010000u);
    assert(BbCheats::ParseMapCodeString("no map here") == 0u);
    assert(BbCheats::ParseMapCodeString("room22_00") == 0u);

    BbCheats::TeleportTarget tp{};
    // Full real `[Loc]` line from Issue #54 (with Cam yaw/pitch):
    assert(BbCheats::ParseTeleportInput(
        "[Loc] Hemwick Charnel Lane - Witch's Abode [m22_00] | Pos=(-329.8, 11.4, 678.7) Cam=(yaw=-139.8, pitch=+0.0)",
        tp));
    assert(tp.has_map && tp.packed_map == 0x16000000u);
    assert(std::fabs(tp.x - (-329.8f)) < 1e-3f && std::fabs(tp.y - 11.4f) < 1e-3f &&
           std::fabs(tp.z - 678.7f) < 1e-3f);
    assert(tp.has_cam && std::fabs(tp.cam_yaw_deg - (-139.8f)) < 1e-3f &&
           std::fabs(tp.cam_pitch_deg - 0.0f) < 1e-3f);
    assert(BbCheats::FindDefaultBonfireForPackedMap(tp.packed_map, tp.x, tp.y, tp.z) == 2202951);

    // Central Yharnam benchmark `[Loc]` with reversed pitch/yaw order (without rot):
    assert(BbCheats::ParseTeleportInput(
        "[m24_01] | Pos=(-233.0, -37.4, 2.0) Cam=(pitch=+24.9, yaw=65.8)", tp));
    assert(tp.has_map && tp.packed_map == 0x18010000u);
    assert(tp.has_cam && !tp.has_char_rot && std::fabs(tp.cam_yaw_deg - 65.8f) < 1e-3f &&
           std::fabs(tp.cam_pitch_deg - 24.9f) < 1e-3f);

    // Centimeter-exact Copy string with Cam yaw/pitch + Hunter body facing rot:
    assert(BbCheats::ParseTeleportInput(
        "[m24_01] | Pos=(-252.14, -35.21, 37.82) Cam=(yaw=125.72, pitch=+7.91, rot=-54.35)", tp));
    assert(tp.has_map && tp.packed_map == 0x18010000u);
    assert(std::fabs(tp.x - (-252.14f)) < 1e-3f && std::fabs(tp.y - (-35.21f)) < 1e-3f &&
           std::fabs(tp.z - 37.82f) < 1e-3f);
    assert(tp.has_cam && std::fabs(tp.cam_yaw_deg - 125.72f) < 1e-3f &&
           std::fabs(tp.cam_pitch_deg - 7.91f) < 1e-3f);
    assert(tp.has_char_rot && std::fabs(tp.char_rot_deg - (-54.35f)) < 1e-3f);

    // Bare space-separated coordinates (no map, no camera):
    assert(BbCheats::ParseTeleportInput("-193.4 -28.6 68.5", tp));
    assert(!tp.has_map && tp.packed_map == 0u && !tp.has_cam);
    assert(std::fabs(tp.x - (-193.4f)) < 1e-3f && std::fabs(tp.y - (-28.6f)) < 1e-3f &&
           std::fabs(tp.z - 68.5f) < 1e-3f);

    // Map code + bare coordinates without Pos=:
    assert(BbCheats::ParseTeleportInput("[m36_00] -645.2, 1614.6, -867.2", tp));
    assert(tp.has_map && tp.packed_map == 0x24000000u && !tp.has_cam);
    assert(std::fabs(tp.x - (-645.2f)) < 1e-3f && std::fabs(tp.y - 1614.6f) < 1e-3f &&
           std::fabs(tp.z - (-867.2f)) < 1e-3f);
    assert(BbCheats::FindDefaultBonfireForPackedMap(tp.packed_map, tp.x, tp.y, tp.z) == 3602950);
    assert(BbCheats::FindDefaultBonfireForPackedMap(0x15000000u) == 2102950);
    assert(BbCheats::FindDefaultBonfireForPackedMap(0x20000000u, -508.9f, -271.2f, 371.0f) == 3202952);
    assert(BbCheats::FindDefaultBonfireForPackedMap(0x20000000u, -472.3f, -185.2f, 594.9f) == 3202951);
    assert(BbCheats::FindDefaultBonfireForPackedMap(0x1D000000u) == 0); // Chalice dungeon has no static lamp

    // Invalid inputs must fail cleanly (and never swallow Cam= numbers):
    assert(!BbCheats::ParseTeleportInput("Pos=(1.0, 2.0) Cam=(yaw=90.0, pitch=0.0)", tp));
    assert(!BbCheats::ParseTeleportInput("hello world", tp));

    std::printf("Cheats: ChrDataModule bitmask, Flight 3D math, Lamp unlock filter, Teleport parser & friendly-NPC checks PASS\n");
}

} // namespace

int main() {
    TestUtf8FoldingAndSearch();
    TestCheatsPureSafety();
    TestRealGameAssetsIfPresent();
    std::printf("PASS: BbItemSpawner, BbGemStudio, BbRespec, and BbCheats checks\n");
    return 0;
}

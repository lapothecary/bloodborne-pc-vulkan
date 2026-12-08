// SPDX-License-Identifier: GPL-2.0-or-later
// Native offline Character Respec & Origin switcher for Bloodborne 1.09 (CUSA03173).
// Parses all 9 Origins from the player's local dvdroot_ps4 CharaInitParam + FMG tables
// at runtime, enforces Bloodborne's exact level-up Blood Echoes cost curve from
// CalcCorrectGraph row 200, and applies stat/Origin updates strictly on the game's
// main simulation thread with native derived-stat recalculation.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace BbRespec {

// Sealed Bloodborne v1.09 (CUSA03173) VMA layout verified directly from eboot.bin.
namespace Vma {
inline constexpr std::uint64_t GameDataManPtr    = 0x0553B130; // GameDataMan** (+0x08 -> PlayerGameData)
inline constexpr std::uint64_t WorldChrManPtr    = 0x0553E878; // WorldChrMan** (+0x60 -> LocalPlayer)
inline constexpr std::uint64_t GlobalStatePtr    = 0x05556678; // GlobalState** (+0x08 != 0 while loading)

inline constexpr std::uint64_t RecalcStats       = 0x014F54C0; // void(PlayerGameData*)
inline constexpr std::uint64_t AddSouls          = 0x018FC600; // void(PlayerIns*, s32, s32, bool)

// Verified PlayerGameData offsets (from 0x1F151FD, 0x14E9099, 0x15E2DC8, 0x18FC530, 0x18FC600).
inline constexpr std::uint64_t PlayerGameDataOff = 0x08;
inline constexpr std::uint64_t LocalPlayerOff    = 0x60;
inline constexpr std::uint64_t LoadingFlagOff    = 0x08;
inline constexpr std::uint64_t ChrModulesOff     = 0x3B0;
inline constexpr std::uint64_t ChrDataModuleOff  = 0x20;
inline constexpr std::uint64_t ChrHpOff          = 0xF8;
inline constexpr std::uint64_t ChrMaxHpOff       = 0xFC;
inline constexpr std::uint64_t ChrStaminaOff     = 0x134;
inline constexpr std::uint64_t ChrMaxStaminaOff  = 0x138;

inline constexpr std::uint64_t PgdHpOff          = 0x14;
inline constexpr std::uint64_t PgdSavedHpOff     = 0x18;
inline constexpr std::uint64_t PgdBaseMaxHpOff   = 0x1C;
inline constexpr std::uint64_t PgdBaseMaxStamOff = 0x38;
inline constexpr std::uint64_t PgdVitOff         = 0x40;
inline constexpr std::uint64_t PgdEndOff         = 0x48;
inline constexpr std::uint64_t PgdStrOff         = 0x58;
inline constexpr std::uint64_t PgdSklOff         = 0x60;
inline constexpr std::uint64_t PgdBltOff         = 0x68;
inline constexpr std::uint64_t PgdArcOff         = 0x70;
inline constexpr std::uint64_t PgdInsightOff     = 0x84;
inline constexpr std::uint64_t PgdSoulLvOff      = 0x90;
inline constexpr std::uint64_t PgdEchoesOff      = 0x94;
inline constexpr std::uint64_t PgdOriginOff      = 0xCE; // 0..8 -> CharaInitParam 3000 + origin
} // namespace Vma

enum StatIndex : std::size_t {
    StatVit = 0,
    StatEnd = 1,
    StatStr = 2,
    StatSkl = 3,
    StatBlt = 4,
    StatArc = 5,
    StatCount = 6,
};

inline constexpr std::size_t kOriginCount = 9;
inline constexpr std::int32_t kMaxStatValue = 99;
inline constexpr std::int32_t kMinBloodLevel = 4;
inline constexpr std::int32_t kMaxBloodLevel = 544; // 6 * 99 - 50
inline constexpr std::int32_t kMaxEchoes = 999'999'999;

struct OriginInfo {
    std::uint8_t index = 0; // 0..8 (CharaInitParam row 3000 + index)
    std::int32_t base_level = 10;
    std::array<std::int32_t, StatCount> base_stats = {10, 10, 10, 10, 10, 10};
    std::string name_en;
    std::string name_ru;
    std::string desc_en;
    std::string desc_ru;
};

struct LevelCostParams {
    float coeff_a = 0.1f;   // CalcCorrectGraph[200] +0x3C
    float coeff_b = 1.0f;   // CalcCorrectGraph[200] +0x40
    float coeff_c = 0.02f;  // CalcCorrectGraph[200] +0x44
    float knee_x  = 92.0f;  // CalcCorrectGraph[200] +0x48
};

struct HpGraphParams {
    std::array<float, 5> stage_max_val = {1.0f, 15.0f, 30.0f, 50.0f, 99.0f};
    std::array<float, 5> stage_max_grow = {400.0f, 682.0f, 1100.0f, 1500.0f, 1900.0f};
    std::array<float, 5> adj_pt_grow = {1.1f, 1.2f, -1.2f, -1.1f, 1.0f};
};

struct OriginCatalog {
    bool loaded = false;
    std::vector<OriginInfo> origins;
    LevelCostParams level_cost{};
    HpGraphParams hp_graph{};
};

enum class Mode : std::uint8_t {
    HonestEchoes = 0, // Exact Blood Echoes refund on drop, exact cost on level-up (0 at same BL)
    FreeEdit,         // Unrestricted sandbox edit: any Origin & any stats [OriginBase..99], 0 Echoes
};

struct LiveSnapshot {
    bool hooks_ready = false;
    bool in_world = false;
    bool online_blocked = false;
    std::uint8_t origin = 0;
    std::int32_t level = 0;
    std::int32_t echoes = 0;
    std::int32_t insight = 0;
    std::array<std::int32_t, StatCount> stats = {10, 10, 10, 10, 10, 10};
    std::int32_t hp = 0;
    std::int32_t max_hp = 0;
    std::int32_t base_max_hp = 0;
    std::int32_t stamina = 0;
    std::int32_t max_stamina = 0;
    std::int32_t base_max_stamina = 0;
    std::uint64_t generation = 0; // Bumped whenever a respec completes or character changes
    std::string last_message_en;
    std::string last_message_ru;
    bool last_error = false;
};

struct RespecPlan {
    bool valid = false;
    std::int32_t new_level = 0;
    std::int64_t echo_delta = 0; // >0 refund to player, <0 cost deducted from player
    std::int32_t points_remaining = 0; // In KeepLevel mode: target_bl - new_level
    std::int32_t preview_base_hp = 0;
    std::int32_t preview_base_stamina = 0;
    std::string error_en;
    std::string error_ru;
};

// Called once during bbgpu_patch_image() to record image bounds and verify 1.09 prologues.
void PatchImage(unsigned char* image, std::uint64_t size);

// Single relaxed atomic check for BbFrameRate::FrameStep() (zero overhead when idle).
bool NeedsTick() noexcept;

// Signals the game thread to refresh the live character snapshot on the next frame.
void RequestSnapshotRefresh() noexcept;

// Executes queued respec commits & snapshot refreshes strictly on the game's main thread.
void TickOnGameThread() noexcept;

// Lazy-loads the 9 Origins + CalcCorrectGraph curves from the player's local dvdroot_ps4 files.
const OriginCatalog& GetCatalog();

// Queues a validated respec commit; executed atomically on the next game-thread frame.
bool QueueApplyRespec(Mode mode, std::uint8_t target_origin,
                      const std::array<std::int32_t, StatCount>& target_stats);

// Returns the most recently sampled live character state & feedback message.
LiveSnapshot GetSnapshot();

// ---- Pure calculation & parsing helpers (also unit-tested directly) ----

// Exact Bloodborne v1.09 cost to level up from `bl` to `bl + 1` (eboot 0x169C8F9).
std::int64_t CostToLevelUp(std::int32_t bl, const LevelCostParams& params = {}) noexcept;

// Exact net Blood Echoes delta when changing from `old_bl` to `new_bl`
// (>0 = exact refund for lowered levels, <0 = exact cost for added levels).
std::int64_t EchoDeltaBetweenLevels(std::int32_t old_bl, std::int32_t new_bl,
                                    const LevelCostParams& params = {}) noexcept;

// Exact Bloodborne VIT -> Base Max HP (CalcCorrectGraph row 100).
std::int32_t ComputeBaseMaxHp(std::int32_t vit, const HpGraphParams& graph = {}) noexcept;

// Exact Bloodborne END -> Base Max Stamina (eboot 0x14E916C..0x14E922F).
std::int32_t ComputeBaseMaxStamina(std::int32_t end) noexcept;

// Validates a proposed respec against the chosen Origin's minimums, 99 caps, mode, and Echoes.
RespecPlan EvaluatePlan(const OriginCatalog& catalog, Mode mode, std::int32_t current_level,
                        std::int32_t current_echoes, std::uint8_t target_origin,
                        const std::array<std::int32_t, StatCount>& target_stats);

// Offline parser for unit testing (reads CharaInitParam 3000..3008, CalcCorrectGraph 100/200,
// and EN/RU Origin names/descriptions from menu.msgbnd).
OriginCatalog BuildCatalogFromBuffers(std::span<const std::uint8_t> gameparam_bnd,
                                      std::span<const std::uint8_t> en_menu_bnd,
                                      std::span<const std::uint8_t> ru_menu_bnd);

} // namespace BbRespec

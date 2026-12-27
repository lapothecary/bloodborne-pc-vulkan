// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Game Engine (C++20)
// File: gpu/game_engine/game_engine_registry.h
// ============================================================================
#pragma once

#include <cstddef>
#include <cstdint>

namespace BbGameEngine {

/// Live-switchable CPU 1 native decompilation execution mode (`BB_GAME_ENGINE=0 / 1 / 2`, default `2`).
enum class GameEngineMode : int {
    Off = 0,        ///< Baseline stock eboot.bin execution
    Parity1to1 = 1, ///< Mode 1: 1:1 faithful C++20 decompilation (zero stubs)
    NativeOpt = 2,  ///< Mode 2: Architectural C++20 optimizations enabled (default)
};

struct GameEngineEntry {
    std::uint64_t vma;
    std::uint32_t ps4_size;
    void* func_ptr;
    const char* name;
    const char* module_name;
    bool detour_guest_entry; ///< false for intra-module helpers called directly from C++20
};

/// Installs non-destructive Zydis trampolines + live-switchable dispatch stubs across all
/// registered native CPU 1 functions. Default mode is Mode 2 (`NativeOpt`) unless `BB_GAME_ENGINE` overrides it.
void PatchImage(unsigned char* image, std::uint64_t size) noexcept;

/// Live mode control (safe to switch on the fly for instant A/B comparisons).
void SetMode(GameEngineMode mode) noexcept;
GameEngineMode GetMode() noexcept;
bool Enabled() noexcept;
bool IsParityMode() noexcept;
bool IsNativeOptMode() noexcept;

/// Live index-range bisection (`[min_idx .. max_idx]` inclusive among registered entries).
void SetActiveRange(int min_idx, int max_idx) noexcept;
void GetActiveRange(int& out_min_idx, int& out_max_idx) noexcept;

/// Live Developer Debug skip-range, multi-pin bitset (logical OR with skip-range), & per-module bisection.
/// `-1` disables skip range; all indices are 0-based.
void SetLiveSkipRange(int skip_min_0based, int skip_max_0based) noexcept;
void GetLiveSkipRange(int& out_skip_min_0based, int& out_skip_max_0based) noexcept;
void TogglePinnedSkip(int idx_0based) noexcept;
void SetPinnedSkip(int idx_0based, bool pinned) noexcept;
void PinSkipRange(int lo_0based, int hi_0based) noexcept;
void ClearPinnedSkips() noexcept;
[[nodiscard]] bool IsPinnedSkip(int idx_0based) noexcept;
[[nodiscard]] std::size_t GetPinnedSkipCount() noexcept;
void SetLiveDisabledModuleMask(std::uint32_t mask) noexcept;
std::uint32_t GetLiveDisabledModuleMask() noexcept;
std::size_t ModuleCount() noexcept;
const char* ModuleName(std::size_t mod_idx) noexcept;

/// Introspection for HUD/diagnostics & `tools/verify_game_engine_asm.py`.
std::size_t EntryCount() noexcept;
std::size_t InstalledHookCount() noexcept;
const GameEngineEntry* GetEntries() noexcept;
int FindEntryIndexByVma(std::uint64_t vma) noexcept;
bool IsEntryActive(std::size_t idx) noexcept;
void* GetOriginalTrampoline(std::size_t idx) noexcept;
void* GetOriginalTrampolineByVma(std::uint64_t vma) noexcept;

} // namespace BbGameEngine

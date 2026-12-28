// SPDX-License-Identifier: GPL-2.0-or-later
// bbport BB_HEAP_SITES=1: live allocations of the game's heap per call site (diagnostics).
#pragma once

#ifndef BB_DIAG_TRACERS
#define BB_DIAG_TRACERS 0
#endif

namespace BbHeapSites {
#if BB_DIAG_TRACERS
/// Wraps the game's malloc replacement once libc.prx has set it up (BB_HEAP_SITES=1).
void Install();
/// Prints the call sites whose live bytes grew since the last report.
void Report();
/// The result of the game's release check (0xbf0790) seen at 0xbb5fb0.
void NoteReleaseCheck(unsigned result);
/// The counters alone (frame overlap leak watch): allocations minus frees since installed.
void InstallCounters();
bool Counting();
long long LiveAllocations();
#else
inline void Install() noexcept {}
inline void Report() noexcept {}
inline void NoteReleaseCheck(unsigned) noexcept {}
inline void InstallCounters() noexcept {}
inline constexpr bool Counting() noexcept { return false; }
inline constexpr long long LiveAllocations() noexcept { return 0; }
#endif
} // namespace BbHeapSites

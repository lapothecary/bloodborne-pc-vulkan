// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// Bloodborne Native CPU 1 Game Engine — High-FPS Parity & Fast Memcpy Pack (D1)
// File: gpu/game_engine/game_engine_highfps.h
//
// Zero host TLS (`PT_TLS <= 0x124e8` preserved).
// Covers:
//   - M4-2: GX torch/brazier/candle 30 Hz blink hold (`0x00ea25f0`)
//   - M5-2: Havok ragdoll keyframe controller dynamic `frame_dt` (`0x006e4600`)
//   - M5-3: Bloodstain/ghost `ReplayManipulator` (`0x0152c390`) & `ChrSync` (`0x01529470`)
//   - M5-4: SFX Wobble (`0x02a89d10`/`0x02a8e430`/`0x02a896f0`), FFX Light flicker (`0x00f1e660`),
//           Wind receiver settle countdown (`0x023174e0`), FFX Ribbon insert/smoothing &
//           StandardParticle/Spark 30 Hz emission-cap window (`0x028bcf50`)
//   - M5-5: Native host `memmove` + write-watch bulk release (`0x0261a1b0`)
// ============================================================================
#pragma once

#include <cstddef>
#include <cstdint>

#include "game_engine/game_engine_runtime.h"

namespace BbGameEngine {

extern "C" {

// M4-2: GX light blink update (`0x00ea25f0`) — holds cycle rollover between 30 Hz ticks.
void PS4_SYSV_ABI GameEngine_GxBlink_Update(void* blink, float step) noexcept;

// M5-2: Havok ragdoll keyframe controller drive (`0x006e4600`) — dynamic `frame_dt` drive step.
void PS4_SYSV_ABI GameEngine_Ragdoll_Drive(void* self) noexcept;

// M5-3: Bloodstain/ghost ReplayManipulator (`0x0152c390`) & local ChrSync (`0x01529470`).
std::uint64_t PS4_SYSV_ABI GameEngine_ReplayManipulator_Update(void* self, void* chr,
                                                               float step) noexcept;
std::uint64_t PS4_SYSV_ABI GameEngine_ChrSync_Update(void* self, void* chr) noexcept;

// M5-4: High-FPS SFX Wobble, FFX Light flicker, Wind receiver settle & GX Record updates.
void PS4_SYSV_ABI GameEngine_SfxWobbleA_Update(void* motion, void* node, const float* step,
                                               void* local) noexcept;
void PS4_SYSV_ABI GameEngine_SfxWobbleB_Update(void* motion, void* node, const float* step,
                                               void* local) noexcept;
void PS4_SYSV_ABI GameEngine_SfxWobbleFollow_Update(void* motion, void* node, const float* step,
                                                    void* local) noexcept;
void PS4_SYSV_ABI GameEngine_SfxLight_Update(void* module, void* params, void* context) noexcept;
void PS4_SYSV_ABI GameEngine_SfxWindReceivers_Update(void* system, float step) noexcept;
void PS4_SYSV_ABI GameEngine_SfxGxRecord_Update(void* record, void* item) noexcept;

// M5-5: Guest `memcpy` (`0x0261a1b0`) -> host AVX2/ERMS `memmove` + >=16 KiB write-watch release.
void* PS4_SYSV_ABI GameEngine_FastMemcpy(void* dst, const void* src, std::size_t n) noexcept;

// M6-8: Snappy menu close (`0x01ad7580`) — skips close fade-out wait while keeping loading screen fade.
std::uint64_t PS4_SYSV_ABI GameEngine_Menu_StillFading(void* functor) noexcept;

} // extern "C"

} // namespace BbGameEngine

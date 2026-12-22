// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the game's frame rate set free by hooks in its code (BB_FPS=uncap, the default), not by
// patches: its frame pacer no longer waits for a 30 FPS frame, its step gets the frame's real time,
// and what it ties to a frame (a 30 FPS frame's time, a per-frame step, smoothing and damping) reads
// values the hooks recompute from that time every frame (bbport_frame_rate.cpp).
#pragma once

#include <cstdint>

namespace BbFrameRate {
/// Installs the hooks (at load, before the game runs: bbgpu_patch_image).
void PatchImage(unsigned char* image, std::uint64_t size);
/// Whether the hooks run the game's frame rate: the video out then shows a frame as soon as the
/// game submits it (the game's own flip rate asks for 30 FPS).
bool Unlocked();
/// Controlled by BB_CLEAN_PACER (default 1): disables PS4's 5 ms Main busy-spin and avoids
/// redundant VideoOut double-limiting when the unlocked guest pacer already enforces BB_FPS_LIMIT.
bool CleanPacerEnabled() noexcept;
/// A frame rate limit while the game runs (15..5000; 0: the launched mode and limit). The game's
/// frame pacer waits for it itself. Lowers a running game to 30 FPS for what the unlocked rate
/// breaks (the cinematic of Laurence, the optional boss: a hang above 30 FPS, as with the
/// community 60 FPS patch).
void SetLimit(int fps);
int Limit();
/// Background frame rate limit when the game window is unfocused or minimized (0 = Off / same as
/// foreground limit, or 15..5000).
void SetBackgroundLimit(int fps);
int BackgroundLimit() noexcept;
/// Called by the window layer when input focus or minimized state changes.
void SetWindowFocused(bool focused) noexcept;
/// True while the window is unfocused/minimized and a non-zero background FPS limit is active.
bool IsBackgroundThrottled() noexcept;
/// Currently active effective FPS cap (foreground limit when focused, or min(fg, bg) when unfocused).
int EffectiveLimit() noexcept;
/// Monotonic clock in nanoseconds (CLOCK_MONOTONIC on Linux, QPC steady_clock on Win32).
std::uint64_t NowMonotonicNs() noexcept;
/// High-precision deadline wait (TIMER_ABSTIME / high-res waitable timer + short _mm_pause tail).
/// `timer_slot`: 0 for Main pacer, 1 for Present pacer (zero thread_local / PT_TLS cost).
void SleepUntilMonotonicNs(std::uint64_t deadline_ns, int timer_slot = 0) noexcept;
/// Active target frame period in nanoseconds when unlocked and capped, or 0 when uncapped.
std::uint64_t TargetPeriodNs() noexcept;
/// Increments whenever SetLimit() changes the frame rate target.
std::uint64_t PacerEpoch() noexcept;
/// Requests a smooth multi-frame phase shift (+`step_ns` per frame up to `total_ns`) on the main
/// simulation deadline pacer so `MainThread` and `bb:Present` move off a Mailbox VBlank cliff in
/// lockstep without accumulating present-queue backlog.
void RequestPhaseNudgeNs(std::uint64_t total_ns, std::uint64_t step_ns) noexcept;
/// Cancels any pending simulation phase nudge (called on epoch change / swapchain recreate).
void ClearPhaseNudge() noexcept;
/// Controlled by BB_PRESENT_PACE (default 1): paces vkQueuePresentKHR delivery on bb:Present
/// when capped in Mailbox/Immediate so variable render durations (2.4..4.8 ms) do not cause
/// early burst presents (172-175 FPS) or 2.5 ms phase jitter.
bool PresentPacingEnabled() noexcept;
/// Latest simulation frame delta in 30 FPS units (`dt * 30.0f`: 1.0 at 30 FPS, ~0.176 at 170 FPS).
float CurrentFramesPer30() noexcept;
/// Number of 30 Hz game-time ticks crossed on the latest simulation frame (0 on sub-30 Hz frames
/// between ticks, >= 1 when a 1/30 s boundary is crossed; always 1 when frame-rate unlock is off).
std::uint32_t Ticks30() noexcept;
/// True on an unlocked high-FPS frame that does not start a new 30 Hz game-time tick.
bool BetweenTicks30() noexcept;
/// Exact live frame delta time in seconds (`Live::dt`, used by `LIVE(dt)` redirects such as
/// `0x1f77d4a`; returns `1/30 s` when frame-rate unlock is inactive).
float LiveDt() noexcept;
/// Monotonic simulation frame sequence counter (increments once per FrameStep).
std::uint64_t FrameSeq() noexcept;
/// Synchronizes cloth world timing & 30 Hz smooth wind seeds when `ClothExp_FD4HavokCloth_step` runs.
void NotifyClothWorldStep(float dt) noexcept;
/// Queries current 30 Hz smooth wind seeds, cubic blend `[0..1]`, and `cloth_frames` for `ClothExp`.
void GetClothWindSmoothParams(std::uint32_t& out_seed0, std::uint32_t& out_seed1,
                              float& out_smooth, float& out_frames) noexcept;
/// Non-mutating peek: true if the upcoming `OnClothWorldStep(dt)` call will execute a
/// Fixed-30 interpolated frame (zero Havok Cloth physics simulation, rigid interpolation only).
bool WillClothFixed30InterpolateNext(float dt) noexcept;
} // namespace BbFrameRate

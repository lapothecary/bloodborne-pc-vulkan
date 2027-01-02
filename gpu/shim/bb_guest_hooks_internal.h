// SPDX-License-Identifier: GPL-2.0-or-later
// Private internal declarations shared strictly between the modular BbGuestHooks TUs:
//   - bbport_guest_hooks.cpp     (detour engine, boot/job/cache/GParam/FxInit/profiler core, Install)
//   - bb_hooks_camera_input.cpp  (aspect, FOV/distance, follow/snap, ladder, look/analog/stick, HUD/markers)
//   - bb_hooks_dyn_shadows.cpp   (dynamic shadow tracking, PreShadowLoopHook, ext-face pool, Hi-Z)
//   - bb_hooks_lighting_fx.cpp   (clustered light capture, torch extinguish, hand lantern, fire flicker, urn FX, XeGTAO)
//   - bb_hooks_moon_phase.cpp    (visual-only Moon Phase & Hunter's Dream Fire hooks and tick)
#pragma once

#include "bb_guest_mem.h"
#include "bb_world_state.h"
#include "bbport_guest_code.h"
#include "bbport_guest_code_hooks.h"
#include "bbport_guest_hooks.h"
#include "common/types.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

extern "C" int runtime_memory_is_mapped(uintptr_t address, uint64_t size);
extern "C" int runtime_pad_prompt_device(void);
extern "C" void runtime_re_watch(uint64_t address);

namespace BbGuestHooks::Detail {

using u64 = std::uint64_t;
using u32 = std::uint32_t;
using u8 = std::uint8_t;
using BbGuestCode::Emitter;

inline constexpr u64 ImageBase = 0x800000000ull;

struct NearbyNpcLanternCandidate {
    float chr_pos[3]{0.0f, 0.0f, 0.0f};
    u64 disp_entity = 0ull;
};

// ---- Core detour utilities (defined in bbport_guest_hooks.cpp) ----
bool HasStubPage() noexcept;
u64 PlaceStub(const Emitter& e);
bool Rel32To(u64 from_next, u64 to, std::uint32_t& rel);
void WriteJumpOverTrap(u64 address, u8 opcode, std::uint32_t rel);
bool Patch(u64 address, const unsigned char* expected, std::size_t size);

// ---- Shared lightweight timing & readability helpers ----
inline u64 SteadyNowMsLoc() noexcept {
    return static_cast<u64>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

inline u64 SteadyNowUsDyn() noexcept {
    return static_cast<u64>(
        std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

inline bool IsReadableGuestRange(u64 addr, u64 size) noexcept {
    if (addr < 0x10000ull || (addr >> 48) != 0ull || size == 0ull || addr + size < addr) {
        return false;
    }
    return runtime_memory_is_mapped(static_cast<std::uintptr_t>(addr), size) != 0;
}

// ---- Camera, input, HUD & player location module (bb_hooks_camera_input.cpp) ----
extern std::atomic<u32> g_loc_packed_map;
extern std::atomic<float> g_loc_px;
extern std::atomic<float> g_loc_py;
extern std::atomic<float> g_loc_pz;
extern std::atomic<bool> g_loc_has_pos;
extern std::atomic<u64> g_loc_last_ms;
extern std::atomic<bool> hud_anchor_on;
extern std::atomic<bool> look_installed;
extern bool g_re_camera_enabled;

struct LocalPlayerModelEntities {
    u64 primary_disp_entity = 0ull; // SprjFD4ModelDispEntity* of PlayerIns+0x48
    u32 extra_disp_count = 0u;
    u32 model_ins_count = 0u;
    std::array<u64, BbGuestHooks::kMaxPlayerLanternExtraDispEntities> extra_disp_entities{};
    std::array<u64, 32> gx_model_ins{}; // All GXModelIns* (body + 24 EquipModelHolder slots)
};

u32 ReadCurrentPackedMapForHooks() noexcept;
bool ReadLocalPlayerPhysicsPosForHooks(float& out_x, float& out_y, float& out_z,
                                       float* out_rot_deg = nullptr,
                                       bool* out_has_rot = nullptr) noexcept;
u64 ReadLocalPlayerDispEntityForHooks() noexcept;
void ReadLocalPlayerModelEntitiesForHooks(LocalPlayerModelEntities& out) noexcept;
void RefreshLocalPlayerModelEntitiesForHooks() noexcept;
std::size_t CollectNearbyHumanoidNpcsForHooks(const float ref_pos[3],
                                              NearbyNpcLanternCandidate* out,
                                              std::size_t cap) noexcept;
std::size_t CameraParamStoreCount() noexcept;
std::size_t MarkerSiteCount() noexcept;

bool InstallFreeCameraProbe();
int InstallCameraAspectHooks();
int InstallMarkerHooks();
bool InstallViewportHook();
bool InstallHudHook();
bool InstallLookHook();
bool InstallAnalogProbe();
bool InstallStickProbe();
bool InstallLadderSmoothHook();
bool InstallCameraAngleSnapHook();
bool InstallCameraFovAndDistanceHooks();
bool InstallCameraFollowHooks();
bool InstallCameraProbe();

// ---- Dynamic shadows module (bb_hooks_dyn_shadows.cpp) ----
extern std::atomic<bool> g_dyn_preloop_installed;

struct RtShadowSidecarEntry {
    u64 packed_addr{0u};
    float shadow_dens{0.88f};
};

/// Thread-local 0x22a5c9a -> 0x22a5ccd handoff for Stage 3A RT Local Shadows cubemap bypass.
void ClearRtShadowPreLoopSidecar() noexcept;
bool ConsumeRtShadowPreLoopSidecar(u64 rbp, std::vector<RtShadowSidecarEntry>& out_entries,
                                   u32& out_cubemaps_bypassed) noexcept;

bool ComputeAdaptiveLightGridImpl(u32& out_w, u32& out_h) noexcept;
bool InstallDynamicShadowHooks();

// ---- Lighting & FX module (bb_hooks_lighting_fx.cpp) ----
bool InstallClusteredLightCaptureHooks();
bool InstallTorchInstantExtinguishHooks();
bool InstallPlayerLightControlHook();
bool InstallOrganicFireFlickerHook();
bool InstallUrnResidentFxHook();
bool InstallXeGtaoUpscaleHook();

// ---- Visual Moon Phase & Hunter's Dream Fire module (bb_hooks_moon_phase.cpp) ----
bool InstallVisualMoonPhaseHook();
bool InstallSunMoonAlignHooks();

} // namespace BbGuestHooks::Detail

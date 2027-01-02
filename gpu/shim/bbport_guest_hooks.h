// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: hooks in the game's code that write GPU memory (BB_GUEST_IN_PLACE). Where the game
// copies resource data into memory the GPU uses, the GPU side is told once the data is there, as a
// driver is told of a resource update; the write needs no page protection to be seen. Each site
// is checked byte for byte against the expected code (another game version: not installed).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace BbGuestHooks {
/// [address, address + size) of GPU memory the game has just handed out again: its old contents
/// are dead and whatever writes it next may be code the GPU side does not hear of.
using RangeCallback = void (*)(std::uint64_t address, std::uint64_t size);

/// Installs the hooks once (GPU side, after the game is loaded).
void Install(RangeCallback on_gpu_range_allocated);

/// The output's aspect ratio (the upscaler, when its size changes): the camera's from its next
/// update (wider: more to the sides, taller: more above and below), and the HUD markers' places
/// in the UI the port draws in the middle of the output at its height (width). 16:9: the game's.
void SetDisplayAspect(float aspect);
/// Whether the game's HUD is anchored to the outer edges on ultrawide displays (BB_HUD_ANCHOR!=0).
bool HudEdgeAnchor();
void HudEdgeShift(float& dx, float& dy);
/// The current camera's state the hooks above write (its projection at +0x50), 0 until known.
std::uint64_t CameraState();
/// The free camera (community patch) is on: the mouse drives it, not the follow camera.
bool FreeCameraActive();
/// The game effects chosen in the settings take effect now (a no-op when nothing changed, or
/// when the effects are only set by the startup patches, BB_HOT_EFFECTS=0).
void ApplyGameEffects();
/// Keeps Bloodborne's global FLVER LOD bias clamped to <= 0 on low-draw menu/load screens
/// (Title, Load Game portraits, Character Creation) so positive model_lod (Low / Ultra Low)
/// never forces close-up FaceGen/portrait models onto broken distant LOD 2 meshes.
void SyncFrameModelLod(std::uint64_t frame_draws) noexcept;

/// True when the local player is down on Rom's Moonside Lake arena (m32_00_00_00, Y < -120 m).
bool InMoonsideLake() noexcept;
/// Formats an in-game location string from packed map ID (mAA_BB_00_00) and player world XYZ.
std::string FormatLocationLabel(std::uint32_t packed_map, bool has_pos, float px, float py,
                                float pz, bool in_moonside_lake);
/// Thread-safe snapshot of the player's current in-game area/sub-zone (or "Title / Menu").
std::string CurrentLocationLabel();
/// Thread-safe anonymous in-game coordinate/camera suffix for telemetry logs
/// (e.g. " | Pos=(-213.4, -42.8, 188.1) Cam=(yaw=142.3, pitch=+31.5)"), or empty in menus.
std::string CurrentLocationTelemetrySuffix();
/// Native mouse look (BB_NATIVE_MOUSE, on by default): whether the camera hook is in, and a turn
/// (radians: pitch, yaw) for the camera's next update; false while the camera does not take the
/// turns (lock-on, menus: the caller drives the stick instead).
bool CameraLookAvailable();
bool CameraLookAdd(float pitch, float yaw);
/// Returns the latest live follow-camera angles in degrees (`yaw`, `pitch`, matching `[Loc]` logs).
bool GetCurrentCameraAnglesDeg(float& out_yaw_deg, float& out_pitch_deg) noexcept;
/// Computes desired adaptive deferred local-light grid tile size (default 4x4 of max(render, output),
/// or BB_LIGHT_GRID_RES override). Returns false when stock 128x128 + 3x3 is explicitly requested.
bool ComputeAdaptiveLightGrid(std::uint32_t& out_w, std::uint32_t& out_h) noexcept;
/// Arms an immediate follow-camera pivot & arm-length snap (no spring lag even on <5 m teleports).
void SnapCameraPivot() noexcept;
/// Arms an exact camera angle snap (degrees, matching `[Loc]` telemetry) for the next few
/// `ChrExFollowCam::Update` frames (used by offline Coordinate Teleport; zero cost when idle).
void SnapCameraAnglesDeg(float yaw_deg, float pitch_deg) noexcept;

/// Snapshot entry for the live Point Light Inspector in Insert -> Developer Debug (0 cost when OFF).
struct PointLightInspectEntry {
    std::uint64_t key = 0;
    float pos[3]{0.0f, 0.0f, 0.0f};
    float d_player = 0.0f;
    float horiz_d = 0.0f;
    float dy = 0.0f;
    float radius = 0.0f;
    float rgb[3]{0.0f, 0.0f, 0.0f};
    float luma = 0.0f;
    std::uint8_t is_warm = 0;
    std::uint8_t kind = 0; // 0 = NativeShadow, 1 = Promoted, 2 = Unshadowed/Skipped
    std::uint8_t muted = 0;
    char status[24]{};
};
std::size_t GetPointLightInspectSnapshot(PointLightInspectEntry* out, std::size_t cap) noexcept;

/// Thread-safe multi-mute light key set for Insert -> Developer Debug -> Point Light Inspector.
inline constexpr std::size_t kMaxMutedLightKeys = 64u;
/// Toggles a light key in the muted set (returns true if now muted, false if unmuted/full/invalid).
bool ToggleMutedLightKey(std::uint64_t key) noexcept;
bool IsMutedLightKey(std::uint64_t key) noexcept;
void ClearMutedLightKeys() noexcept;
std::size_t GetMutedLightKeyCount() noexcept;
std::uint64_t GetMutedLightKeysEpoch() noexcept;
std::size_t SnapshotMutedLightKeys(std::uint64_t* out, std::size_t cap) noexcept;

inline constexpr std::uint32_t kMaxNpcLanternCarriers = 4u;
inline constexpr std::uint32_t kMaxPlayerLanternExtraDispEntities = 24u;

struct NpcLanternCarrier {
    float lantern_pos[3]{0.0f, 0.0f, 0.0f};
    float chr_pos[3]{0.0f, 0.0f, 0.0f};
    std::uint64_t disp_entity = 0ull; // SprjFD4ModelDispEntity* of NPC carrier (0 if unavailable)
};

/// Lock-free snapshot published every frame by `PreShadowLoopHook` for staggered ~60 Hz
/// local shadow time-slicing (only distant lights > 4.5 m from the Hunter, never player torch)
/// and waist-mounted Hand Lantern self-shadow exclusion (local player + equipped weapons + NPCs).
struct LocalShadowTimeSliceInfo {
    float player_pos[3]{0.0f, 0.0f, 0.0f};
    float player_torch_pos[3]{0.0f, 0.0f, 0.0f};
    std::uint32_t stride = 1u; // 1 = off / <87 FPS, 2 = 87..145 FPS, 3 = >145 FPS
    std::uint32_t flags = 0u;  // bit 0 = has_player_pos, bit 1 = has_player_torch, bit 2 = shadow_bisect_bypass, bit 3 = force_legacy_mdi, bit 4 = has_player_lantern
    float player_lantern_pos[3]{0.0f, 0.0f, 0.0f};
    std::uint32_t npc_lantern_count = 0u; // 0..kMaxNpcLanternCarriers active waist-lantern NPCs
    std::uint64_t player_disp_entity = 0ull; // SprjFD4ModelDispEntity* of local PlayerIns (0 if unavailable)
    NpcLanternCarrier npc_lanterns[kMaxNpcLanternCarriers]{};
    std::uint32_t player_extra_disp_count = 0u; // 0..kMaxPlayerLanternExtraDispEntities equipped weapons/attire (#33)
    std::uint32_t player_extra_disp_pad = 0u;
    std::uint64_t player_extra_disp_entities[kMaxPlayerLanternExtraDispEntities]{};
};
void GetLocalShadowTimeSliceInfo(LocalShadowTimeSliceInfo& out) noexcept;

/// Lock-free query for Hardware RT (`VkGpuSkinning` / `VkRtAccelManager`) to tag the local player's
/// body, cloth, and equipped weapons with `RtInstanceMask::Player` (`0x10`, #33).
bool IsLocalPlayerModelIns(std::uint64_t gx_model_ins_addr) noexcept;

/// Lock-free snapshot of the local player's active waist Hand Lantern world position (`w=1` active,
/// `w=0` inactive) for ReSTIR DI / Path Tracing emissive-bulb self-shadow exclusion (#33).
void PublishRtPlayerHandLanternPos(bool active, const float pos[3]) noexcept;
bool GetRtPlayerHandLanternPos(float out_pos[3]) noexcept;

/// Consumes and clears the thread-local clustered-light snapshot `seq` published by CPU 1 inside
/// `sub_22a0a30` (`0x22a5ccd`/`0x22a6037`) so `dantelion_gx` can emit an exact per-frame
/// `DirectVk::Op::ClusteredLightBind` packet into the command queue before `LightAcc`.
std::uint64_t ConsumeLastClusteredLightSnapSeqOnThread() noexcept;

/// Phase 2 Enhanced Dynamic Shadows: GPU Hi-Z Point-Light Sphere Occlusion Culling mailbox
/// between CPU 1 (`PreShadowLoopHook`) and CPU 3 (`VkGbufMdiPass`).
inline constexpr std::size_t kDynShadowHizMaxLights = 64u;

struct DynShadowHizQueryBatch {
    std::uint64_t query_gen = 0ull; // Monotonic PreShadowLoopHook frame ID (`fid`)
    std::uint32_t count = 0u;       // <= kDynShadowHizMaxLights
    std::array<float, kDynShadowHizMaxLights * 4u> spheres{}; // [i*4 + 0..3] = {x, y, z, r_test}
    std::array<std::uint16_t, kDynShadowHizMaxLights> slot_ids{};
};

struct DynShadowHizResult {
    std::uint64_t query_gen = 0ull; // Echoed `fid` from matching query batch
    std::uint64_t vis_mask = ~0ull; // Bit `i` == 1 -> sphere `i` is VISIBLE (0 -> OCCLUDED)
    std::uint32_t count = 0u;       // <= kDynShadowHizMaxLights
    std::array<std::uint16_t, kDynShadowHizMaxLights> slot_ids{};
};

void PublishDynShadowHizQuery(const DynShadowHizQueryBatch& batch) noexcept;
bool ConsumeDynShadowHizQuery(DynShadowHizQueryBatch& out) noexcept;
void PublishDynShadowHizResult(const DynShadowHizResult& result) noexcept;
bool ReadDynShadowHizResult(DynShadowHizResult& out) noexcept;

/// Visual-only Moon Phase / Time-of-Day override tick (refs #62).
/// Fast-path atomic guard on idle frames (~1 ns); runs on the guest main thread from
/// TickMainThreadTools() to trigger Bloodborne's native live GParam/lightmap reload
/// ([CurrentMapListPtr + 0x81] = 1) and apply verified visual-only skybox MapPieces.
bool NeedsVisualMoonPhaseTick() noexcept;
void TickVisualMoonPhaseOnGameThread() noexcept;

/// Snapshot live telemetry for the experimental Sun/Moon directional light alignment toggle.
void GetSunMoonAlignTelemetry(bool& hooks_installed, bool& active, bool& matched,
                              bool& used_parallax, std::uint32_t& map_id, int& visual_phase,
                              float& vanilla_az, float& vanilla_el,
                              float& aligned_az, float& aligned_el,
                              std::uint64_t& aligned_calls) noexcept;

/// Called directly from native C++20 `dantelion_gx` `sub_229cb70` (CSM) to align `lightDir`.
bool AlignCsmSunDirOnCpu1(float dir4[4]) noexcept;

/// Returns the current frame's live unit directional light vector pointing TOWARD the Sun/Moon
/// on the sky (works both when `Align Sun/Moon` is ON and OFF).
bool GetLiveSunMoonDir(float out_dir[3], bool& out_aligned) noexcept;
} // namespace BbGuestHooks

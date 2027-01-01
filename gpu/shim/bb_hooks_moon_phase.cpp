// SPDX-License-Identifier: GPL-2.0-or-later
// Visual-Only Moon Phase / Time-of-Day & Hunter's Dream Fire override hooks and game-thread tick.
#include "bb_guest_hooks_internal.h"
#include "bb_golden_engine.h"
#include "bbport_moon_align.h"
#include "bbport_moon_phase.h"
#include "bbport_settings.h"
#include "render/vk_static_mesh_registry.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace BbGuestHooks {
namespace Detail {

// =================================================================================================
// Visual-Only Moon Phase / Time-of-Day & Hunter's Dream Fire Override (Issue #62)
//
// Strictly visual: NEVER mutates EventFlagMan story flags (9800..9802, 9462, 9900, 12101852) or saves.
//   1. Hooks GetEventFlagRange (0x013CFD80) via Core::InstallGuestFunctionResult and overrides
//      the returned 3-bit flag mask ONLY when (base_flag == 0x2648 && bit_count == 3) AND the
//      guest return address (*r->rsp - ImageBase) matches one of the 8 verified visual-only
//      callers in BbMoonPhase::Vma::kVisualReturnVmas (MapBlockLoader GParam/BTAB/BTL/BTPB,
//      WorldMapPieceBlock, WorldObjBlock, RapidReentry). EMEVD, TalkESD, and saves read real flags.
//   2. On the guest main thread (TickVisualMoonPhaseOnGameThread, always active when hook installed),
//      live changes poke Bloodborne's native TimeZone reload flag ([CurrentMapListPtr + 0x81] = 1 ->
//      0x1549290 -> 0x155f790), update the 28 verified skybox MapPieces via SetEntityDisp (0x013CA580,
//      EMEVD 2012[1]), 5 sky Objects via SetObjEnable (0x013CABD0) + SetEntityDisp (0x013CA580,
//      EMEVD 2005[3]), 23 sky lightshaft SFX and 9 m21_00 Workshop fire SFX via DeleteMapSfx
//      (0x01315E50, 2006[1]) / CreateMapSfx (0x01315FA0, 2006[2]), and trigger StaticMeshRegistry
//      entity resync so Tier 2 Static G-Buffer MDI immediately samples fresh .btab lightmaps.
// =================================================================================================
std::atomic<bool> g_moon_phase_hook_installed{false};
std::atomic<int> g_visual_hook_override_phase{-1};        // -1 = pass-through to real story flags, 0..3 = force
std::atomic<int> g_moon_phase_last_loaded_phase{-1};      // -1 = real story phase loaded; 0..3 = overridden phase loaded
std::atomic<std::uint64_t> g_moon_phase_hook_hits{0ull};  // total visual overrides returned by 0x013CFD80 hook

bool PS4_SYSV_ABI VisualMoonPhaseEventFlagRangeHook(u64 /*tag*/, Core::GuestRegisterSnapshot* r) {
    if (!r) {
        return false;
    }
    if (static_cast<std::uint32_t>(r->rsi) != BbMoonPhase::Vma::MoonPhaseFlagBase ||
        static_cast<std::uint32_t>(r->rdx) != BbMoonPhase::Vma::MoonPhaseBitCount) {
        return false;
    }
    if (r->rsp < 0x10000ull) {
        return false;
    }
    const u64 ret_addr = *reinterpret_cast<const u64*>(r->rsp);
    if (ret_addr < ImageBase || ret_addr >= ImageBase + 0x5800000ull) {
        return false;
    }
    const u64 ret_vma = ret_addr - ImageBase;
    if (!BbMoonPhase::IsVisualMoonPhaseReturnVma(ret_vma)) {
        return false;
    }
    const int forced_phase = g_visual_hook_override_phase.load(std::memory_order_acquire);
    const bool is_map_load = (ret_vma == BbMoonPhase::Vma::MapBlockLoadRet0 ||
                              ret_vma == BbMoonPhase::Vma::MapBlockLoadRet1);
    if (forced_phase < 0 || forced_phase > 3) {
        if (is_map_load) {
            g_moon_phase_last_loaded_phase.store(-1, std::memory_order_relaxed);
        }
        return false;
    }
    if (is_map_load) {
        g_moon_phase_last_loaded_phase.store(forced_phase, std::memory_order_relaxed);
    }
    r->rax = static_cast<u64>(BbMoonPhase::VisualPhaseToFlagBits(forced_phase));
    g_moon_phase_hook_hits.fetch_add(1ull, std::memory_order_relaxed);
    return true;
}

bool InstallVisualMoonPhaseHook() {
    // Prime the hook override phase before the very first MapBlockLoader::Load so saved
    // moon_phase_override in bbport.ini takes effect directly during initial map load.
    const int init_moon = BbSettings::ClampMoonPhaseOverride(
        BbSettings::Get().moon_phase_override.load(std::memory_order_relaxed));
    g_visual_hook_override_phase.store(
        (init_moon >= BbSettings::MoonPhaseMorning && init_moon <= BbSettings::MoonPhaseBloodMoon)
            ? (init_moon - 1)
            : -1,
        std::memory_order_release);
    const bool ok = Core::InstallGuestFunctionResult(
        reinterpret_cast<void*>(ImageBase + BbMoonPhase::Vma::GetEventFlagRange),
        BbMoonPhase::Vma::kGetEventFlagRangePrologue, 0, VisualMoonPhaseEventFlagRangeHook);
    if (ok) {
        g_moon_phase_hook_installed.store(true, std::memory_order_release);
    }
    return ok;
}

// =================================================================================================
// Experimental Upstream Sun / Moon Directional Light Alignment (Developer Test Toggle)
//
// Hooks `sub_22e0860` post-loop (`0x22e0b03`, LightSet::UpdateDirVectors) and the CSM shadow light
// direction merge (`0x229cf4d`) to align L0_dir to Bloodborne's visual 3D skybox Sun/Moon disc.
// Vanilla GPARAM angles `[LightSet+0x70/+0x74]` are never modified (0.00 ms when OFF, instant live
// toggle ON/OFF in Insert -> Developer Debug).
// =================================================================================================
std::atomic<bool> g_sun_align_hooks_installed{false};
std::atomic<bool> g_sun_align_matched{false};
std::atomic<bool> g_sun_align_parallax{false};
std::atomic<u32> g_sun_align_map_id{0u};
std::atomic<int> g_sun_align_live_phase{-1};      // updated lock-free from TickVisualMoonPhaseOnGameThread
std::atomic<int> g_sun_align_telemetry_phase{-1}; // last phase published with active CSM telemetry
std::atomic<float> g_sun_align_vaz{0.0f};
std::atomic<float> g_sun_align_vel{0.0f};
std::atomic<float> g_sun_align_aaz{0.0f};
std::atomic<float> g_sun_align_ael{0.0f};
std::atomic<u64> g_sun_align_calls{0ull};
std::atomic<float> g_live_csm_dir_x{0.0f};
std::atomic<float> g_live_csm_dir_y{1.0f};
std::atomic<float> g_live_csm_dir_z{0.0f};
std::atomic<bool> g_live_csm_dir_valid{false};
std::atomic<bool> g_live_csm_dir_aligned{false};

inline void PublishLiveSunMoonDir(const float dir[3], bool aligned) noexcept {
    const float len = std::sqrt(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
    if (!(len > 1e-4f) || !std::isfinite(len)) {
        return;
    }
    const float inv = 1.0f / len;
    g_live_csm_dir_x.store(dir[0] * inv, std::memory_order_relaxed);
    g_live_csm_dir_y.store(dir[1] * inv, std::memory_order_relaxed);
    g_live_csm_dir_z.store(dir[2] * inv, std::memory_order_relaxed);
    g_live_csm_dir_aligned.store(aligned, std::memory_order_relaxed);
    g_live_csm_dir_valid.store(true, std::memory_order_release);
}

struct RecentAlignedSlot {
    std::atomic<u32> map_id{0u};
    std::atomic<int> phase{-1};
    std::atomic<bool> valid{false};
    std::atomic<bool> parallax{false};
    std::atomic<float> dx{0.0f};
    std::atomic<float> dy{1.0f};
    std::atomic<float> dz{0.0f};
    std::atomic<float> vaz{0.0f};
    std::atomic<float> vel{0.0f};
    std::atomic<float> aaz{0.0f};
    std::atomic<float> ael{0.0f};
};
constexpr std::size_t kRecentAlignedCount = 8u;
std::array<RecentAlignedSlot, kRecentAlignedCount> g_sun_align_recent{};
std::atomic<u32> g_sun_align_recent_cursor{0u};

std::atomic<std::uint32_t> g_sun_align_stable_packed_map{0u};

inline u32 ResolveActiveAreaIdForSunAlign() noexcept {
    u32 packed = g_sun_align_stable_packed_map.load(std::memory_order_relaxed);
    if (packed == 0u) {
        packed = g_loc_packed_map.load(std::memory_order_relaxed);
    }
    if (packed == 0u) {
        packed = ReadCurrentPackedMapForHooks();
    }
    return BbMoonAlign::PackedMapToAreaId(packed);
}

inline int ResolveActiveVisualPhaseForSunAlign() noexcept {
    const int ov = BbSettings::ClampMoonPhaseOverride(
        BbSettings::Get().moon_phase_override.load(std::memory_order_relaxed));
    if (ov >= BbSettings::MoonPhaseMorning && ov <= BbSettings::MoonPhaseBloodMoon) {
        return ov - 1;
    }
    return g_sun_align_live_phase.load(std::memory_order_relaxed);
}

inline bool ResolveActiveEyeForSunAlign(float out_eye[3]) noexcept {
    if (g_loc_has_pos.load(std::memory_order_relaxed)) {
        out_eye[0] = g_loc_px.load(std::memory_order_relaxed);
        out_eye[1] = g_loc_py.load(std::memory_order_relaxed);
        out_eye[2] = g_loc_pz.load(std::memory_order_relaxed);
        return std::isfinite(out_eye[0]) && std::isfinite(out_eye[1]) && std::isfinite(out_eye[2]);
    }
    return ReadLocalPlayerPhysicsPosForHooks(out_eye[0], out_eye[1], out_eye[2]);
}

void RecordAlignedLightSetSlot(u32 map_id, int visual_phase,
                               const BbMoonAlign::ResolveResult& res) noexcept {
    const u32 idx = g_sun_align_recent_cursor.fetch_add(1u, std::memory_order_relaxed) %
                    static_cast<u32>(kRecentAlignedCount);
    auto& slot = g_sun_align_recent[idx];
    slot.valid.store(false, std::memory_order_release);
    slot.map_id.store(map_id, std::memory_order_relaxed);
    slot.phase.store(visual_phase, std::memory_order_relaxed);
    slot.parallax.store(res.used_parallax, std::memory_order_relaxed);
    slot.dx.store(res.aligned_dir[0], std::memory_order_relaxed);
    slot.dy.store(res.aligned_dir[1], std::memory_order_relaxed);
    slot.dz.store(res.aligned_dir[2], std::memory_order_relaxed);
    slot.vaz.store(res.vanilla_az_deg, std::memory_order_relaxed);
    slot.vel.store(res.vanilla_el_deg, std::memory_order_relaxed);
    slot.aaz.store(res.aligned_az_deg, std::memory_order_relaxed);
    slot.ael.store(res.aligned_el_deg, std::memory_order_relaxed);
    slot.valid.store(true, std::memory_order_release);
    g_sun_align_calls.fetch_add(1ull, std::memory_order_relaxed);
}

void PublishCsmActiveTelemetry(u32 map_id, int visual_phase, bool matched, bool parallax, float vaz,
                               float vel, float aaz, float ael) noexcept {
    g_sun_align_map_id.store(map_id, std::memory_order_relaxed);
    g_sun_align_telemetry_phase.store(visual_phase, std::memory_order_relaxed);
    g_sun_align_matched.store(matched, std::memory_order_relaxed);
    g_sun_align_parallax.store(parallax, std::memory_order_relaxed);
    g_sun_align_vaz.store(vaz, std::memory_order_relaxed);
    g_sun_align_vel.store(vel, std::memory_order_relaxed);
    g_sun_align_aaz.store(aaz, std::memory_order_relaxed);
    g_sun_align_ael.store(ael, std::memory_order_relaxed);
}

void PS4_SYSV_ABI SunMoonLightSetHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!BbSettings::EffectiveAlignSunMoon()) {
        return;
    }
    if (!r || r->r14 < 0x10000ull || !IsReadableGuestRange(r->r14 + 0x40ull, 0x50u)) {
        return;
    }
    auto* ls = reinterpret_cast<u8*>(r->r14);
    float game_dir[4]{};
    std::memcpy(game_dir, ls + BbMoonAlign::Vma::kLightSetDir0Off, sizeof(game_dir));

    const u32 map_id = ResolveActiveAreaIdForSunAlign();
    const int visual_phase = ResolveActiveVisualPhaseForSunAlign();
    float eye[3]{0.0f, 0.0f, 0.0f};
    const bool has_eye = ResolveActiveEyeForSunAlign(eye);

    const float az_off = BbSettings::Get().dbg_rt_align_sun_az_offset.load(std::memory_order_relaxed);
    const float el_off = BbSettings::Get().dbg_rt_align_sun_el_offset.load(std::memory_order_relaxed);
    const auto res = BbMoonAlign::ResolveAlignedDirection(map_id, game_dir, has_eye, eye, az_off,
                                                          el_off, visual_phase);
    if (!res.matched) {
        return;
    }
    const float aligned_v4[4] = {res.aligned_dir[0], res.aligned_dir[1], res.aligned_dir[2], 0.0f};
    std::memcpy(ls + BbMoonAlign::Vma::kLightSetDir0Off, aligned_v4, sizeof(aligned_v4));
    std::memcpy(ls + BbMoonAlign::Vma::kLightSetDir0XOff, &res.aligned_dir[0], sizeof(float));
    std::memcpy(ls + BbMoonAlign::Vma::kLightSetDir0ZOff, &res.aligned_dir[2], sizeof(float));
    std::memcpy(ls + BbMoonAlign::Vma::kLightSetDir0YOff, &res.aligned_dir[1], sizeof(float));
    RecordAlignedLightSetSlot(map_id, visual_phase, res);
}

bool AlignCsmSunDirImpl(float csm_dir[4]) noexcept {
    if (!csm_dir || !std::isfinite(csm_dir[0]) || !std::isfinite(csm_dir[1]) ||
        !std::isfinite(csm_dir[2])) {
        return false;
    }
    if (!BbSettings::EffectiveAlignSunMoon()) {
        PublishLiveSunMoonDir(csm_dir, false);
        return false;
    }

    const u32 map_id = ResolveActiveAreaIdForSunAlign();
    const int visual_phase = ResolveActiveVisualPhaseForSunAlign();

    // Non-blended CSM copied `[rax+0x40]` directly: check if `SunMoonLightSetHook` already
    // aligned this exact vector for the same map & phase so we never double-align and always
    // react in 1 frame when the player switches Moon Phase live.
    for (const auto& slot : g_sun_align_recent) {
        if (!slot.valid.load(std::memory_order_acquire)) {
            continue;
        }
        if (slot.map_id.load(std::memory_order_relaxed) != map_id ||
            slot.phase.load(std::memory_order_relaxed) != visual_phase) {
            continue;
        }
        const float lx = slot.dx.load(std::memory_order_relaxed);
        const float ly = slot.dy.load(std::memory_order_relaxed);
        const float lz = slot.dz.load(std::memory_order_relaxed);
        const float d = csm_dir[0] * lx + csm_dir[1] * ly + csm_dir[2] * lz;
        if (d > 0.9998f) {
            PublishLiveSunMoonDir(csm_dir, true);
            PublishCsmActiveTelemetry(map_id, visual_phase, true,
                                      slot.parallax.load(std::memory_order_relaxed),
                                      slot.vaz.load(std::memory_order_relaxed),
                                      slot.vel.load(std::memory_order_relaxed),
                                      slot.aaz.load(std::memory_order_relaxed),
                                      slot.ael.load(std::memory_order_relaxed));
            return true;
        }
    }

    // Blended CSM (or unmatched LightSet): resolve directly against the real active CSM vector.
    float eye[3]{0.0f, 0.0f, 0.0f};
    const bool has_eye = ResolveActiveEyeForSunAlign(eye);
    const float az_off = BbSettings::Get().dbg_rt_align_sun_az_offset.load(std::memory_order_relaxed);
    const float el_off = BbSettings::Get().dbg_rt_align_sun_el_offset.load(std::memory_order_relaxed);
    const auto res = BbMoonAlign::ResolveAlignedDirection(map_id, csm_dir, has_eye, eye, az_off,
                                                          el_off, visual_phase);
    if (res.matched) {
        csm_dir[0] = res.aligned_dir[0];
        csm_dir[1] = res.aligned_dir[1];
        csm_dir[2] = res.aligned_dir[2];
        csm_dir[3] = 0.0f;
        PublishLiveSunMoonDir(csm_dir, true);
        RecordAlignedLightSetSlot(map_id, visual_phase, res);
        PublishCsmActiveTelemetry(map_id, visual_phase, true, res.used_parallax, res.vanilla_az_deg,
                                  res.vanilla_el_deg, res.aligned_az_deg, res.aligned_el_deg);
        return true;
    }
    PublishLiveSunMoonDir(csm_dir, false);
    PublishCsmActiveTelemetry(map_id, visual_phase, false, false, res.vanilla_az_deg,
                              res.vanilla_el_deg, res.vanilla_az_deg, res.vanilla_el_deg);
    return false;
}

void PS4_SYSV_ABI SunMoonCsmHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rbp < BbMoonAlign::Vma::kCsmStackDirNegOff + 0x10000ull) {
        return;
    }
    auto* csm_dir_ptr = reinterpret_cast<float*>(r->rbp - BbMoonAlign::Vma::kCsmStackDirNegOff);
    float csm_dir[4]{};
    std::memcpy(csm_dir, csm_dir_ptr, sizeof(csm_dir));
    if (AlignCsmSunDirImpl(csm_dir)) {
        std::memcpy(csm_dir_ptr, csm_dir, sizeof(csm_dir));
    }
}

bool InstallSunMoonAlignHooks() {
    const bool ok_ls = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + BbMoonAlign::Vma::kLightSetPostLoopVma),
        BbMoonAlign::Vma::kLightSetPostLoopCode, 0, SunMoonLightSetHook);
    const bool ok_csm = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + BbMoonAlign::Vma::kCsmSunDirPostStoreVma),
        BbMoonAlign::Vma::kCsmSunDirPostStoreCode, 0, SunMoonCsmHook);
    const bool ok = ok_ls && ok_csm;
    g_sun_align_hooks_installed.store(ok, std::memory_order_release);
    return ok;
}

template <typename T>
bool SafeReadMoon(u64 addr, T& out) noexcept {
    return BbGuestMem::SafeRead(static_cast<std::uintptr_t>(addr), out,
                                static_cast<std::uintptr_t>(ImageBase), 0x5800000ull);
}

template <typename T>
bool SafeWriteMoon(u64 addr, const T& val) noexcept {
    return BbGuestMem::SafeWrite(static_cast<std::uintptr_t>(addr), val,
                                 static_cast<std::uintptr_t>(ImageBase), 0x5800000ull);
}

std::uint32_t QueryRealStoryFlagRange(std::uint32_t flag_base, std::uint32_t bit_count) noexcept {
    u64 efm = 0;
    if (!SafeReadMoon(ImageBase + BbMoonPhase::Vma::EventFlagManPtr, efm) || efm < 0x10000ull) {
        return 0u;
    }
    using GetEventFlagRangeFn = std::uint32_t PS4_SYSV_ABI (*)(void*, std::int32_t, std::int32_t);
    auto fn = reinterpret_cast<GetEventFlagRangeFn>(ImageBase + BbMoonPhase::Vma::GetEventFlagRange);
    // Called from host code (return address outside ImageBase), so our hook passes straight
    // through and reads untouched real story flags.
    return fn(reinterpret_cast<void*>(efm), static_cast<std::int32_t>(flag_base),
              static_cast<std::int32_t>(bit_count));
}

int QueryRealStoryMoonPhase() noexcept {
    return BbMoonPhase::FlagBitsToVisualPhase(
        QueryRealStoryFlagRange(BbMoonPhase::Vma::MoonPhaseFlagBase,
                                BbMoonPhase::Vma::MoonPhaseBitCount));
}

bool QueryRealStoryDreamFire() noexcept {
    return QueryRealStoryFlagRange(BbMoonPhase::Vma::DreamFireStoryFlag, 1u) != 0u;
}

bool QueryRealStoryDreamEndgameSky() noexcept {
    return QueryRealStoryFlagRange(BbMoonPhase::Vma::DreamEndgameSkyStoryFlag, 1u) != 0u;
}

std::uint32_t ReadCurrentPackedMapForMoon() noexcept {
    u64 map_list = 0;
    std::int32_t active_idx = -1;
    u64 list_obj = 0;
    std::int32_t count = 0;
    u64 entries = 0;
    std::uint32_t packed = 0xFFFFFFFFu;
    if (!SafeReadMoon(ImageBase + BbMoonPhase::Vma::CurrentMapListPtr, map_list) ||
        map_list < 0x10000ull ||
        !SafeReadMoon(map_list + 0x20ull, active_idx) || active_idx < 0 || active_idx > 256 ||
        !SafeReadMoon(map_list + 0x10ull, list_obj) || list_obj < 0x10000ull ||
        !SafeReadMoon(list_obj + 0x18ull, count) || active_idx >= count ||
        !SafeReadMoon(list_obj + 0x20ull, entries) || entries < 0x10000ull ||
        !SafeReadMoon(entries + static_cast<u64>(active_idx) * 0xA0ull + 0x08ull, packed)) {
        return 0xFFFFFFFFu;
    }
    return packed;
}

struct VisualWorldApplyCounts {
    int sky_toggled = 0;
    int obj_toggled = 0;
    int sfx_toggled = 0;
    int fire_toggled = 0;
};

VisualWorldApplyCounts ApplyVisualWorldOverrides(std::uint32_t packed_map, int sky_phase,
                                                 int dream_sky_phase, int dream_fire_mode,
                                                 bool apply_sky, bool apply_fire) noexcept {
    VisualWorldApplyCounts out{};

    u64 map_list = 0;
    u64 map_piece_man = 0;
    u64 obj_man = 0;
    u64 sfx_man = 0;
    const bool have_map_list =
        SafeReadMoon(ImageBase + BbMoonPhase::Vma::CurrentMapListPtr, map_list) &&
        map_list >= 0x10000ull;
    const bool have_map_piece =
        SafeReadMoon(ImageBase + BbMoonPhase::Vma::WorldMapPieceManPtr, map_piece_man) &&
        map_piece_man >= 0x10000ull;
    const bool have_obj =
        SafeReadMoon(ImageBase + BbMoonPhase::Vma::WorldObjManPtr, obj_man) &&
        obj_man >= 0x10000ull;
    const bool have_sfx =
        have_map_list &&
        SafeReadMoon(ImageBase + BbMoonPhase::Vma::WorldSfxManPtr, sfx_man) &&
        sfx_man >= 0x10000ull;

    using SetEntityDispFn = bool PS4_SYSV_ABI (*)(std::int32_t, std::int32_t);
    using SetObjEnableFn  = bool PS4_SYSV_ABI (*)(std::int32_t, std::int32_t);
    using DeleteMapSfxFn  = bool PS4_SYSV_ABI (*)(void*, std::int32_t, std::int32_t);
    using CreateMapSfxFn  = bool PS4_SYSV_ABI (*)(void*, std::int32_t);

    auto set_entity_disp =
        reinterpret_cast<SetEntityDispFn>(ImageBase + BbMoonPhase::Vma::SetEntityDisp);
    auto set_obj_enable =
        reinterpret_cast<SetObjEnableFn>(ImageBase + BbMoonPhase::Vma::SetObjEnable);
    auto delete_map_sfx =
        reinterpret_cast<DeleteMapSfxFn>(ImageBase + BbMoonPhase::Vma::DeleteMapSfx);
    auto create_map_sfx =
        reinterpret_cast<CreateMapSfxFn>(ImageBase + BbMoonPhase::Vma::CreateMapSfx);

    if (apply_sky && sky_phase >= 0 && sky_phase <= 3) {
        // 1. Skybox & distant-vista MapPieces (EMEVD 2012[1] -> 0x013CA580).
        // 0x013CA580 reads both WorldObjMan (0x553b168) and WorldMapPieceMan (0x553b158).
        if (have_map_piece && have_obj) {
            for (const auto& rule : BbMoonPhase::kVisualSkyboxRules) {
                const std::int32_t enable =
                    BbMoonPhase::ShouldEnableSkyboxRule(rule, sky_phase) ? 1 : 0;
                if (set_entity_disp(rule.entity_id, enable)) {
                    ++out.sky_toggled;
                }
            }
            // 2. Sky / Moon Objects (EMEVD 2005[3] -> 0x013CABD0 + 0x013CA580).
            for (const auto& rule : BbMoonPhase::kVisualSkyObjectRules) {
                const int rule_phase =
                    (rule.packed_map == BbMoonPhase::Vma::PackedMapHuntersDream) ? dream_sky_phase
                                                                                  : sky_phase;
                const std::int32_t enable =
                    BbMoonPhase::ShouldEnableSkyboxRule(rule, rule_phase) ? 1 : 0;
                (void)set_obj_enable(rule.entity_id, enable);
                if (set_entity_disp(rule.entity_id, enable)) {
                    ++out.obj_toggled;
                }
            }
        }
        // 3. Sky lightshaft MapSFX emitters (EMEVD 2006[1]/[2] -> 0x01315E50 / 0x01315FA0).
        if (have_sfx) {
            for (const auto& rule : BbMoonPhase::kVisualSkySfxRules) {
                const bool enable = BbMoonPhase::ShouldEnableSkyboxRule(rule, sky_phase);
                const bool hit = enable ? create_map_sfx(nullptr, rule.entity_id)
                                        : delete_map_sfx(nullptr, rule.entity_id, 0);
                if (hit) {
                    ++out.sfx_toggled;
                }
            }
        }
    }

    // 4. Hunter's Dream (m21_00) Workshop fire & ash MapSFX emitters (EV 12100300).
    if (apply_fire && have_sfx && packed_map == BbMoonPhase::Vma::PackedMapHuntersDream) {
        const bool fire_on = (dream_fire_mode == BbSettings::DreamFireOn) ||
                             (dream_fire_mode == BbSettings::DreamFireStoryDefault &&
                              QueryRealStoryDreamFire());
        for (const std::int32_t eid : BbMoonPhase::kDreamFireSfxIds) {
            const bool hit = fire_on ? create_map_sfx(nullptr, eid)
                                     : delete_map_sfx(nullptr, eid, 0);
            if (hit) {
                ++out.fire_toggled;
            }
        }
    }

    return out;
}


} // namespace Detail

using namespace Detail;

bool NeedsVisualMoonPhaseTick() noexcept {
    // Always tick while the visual hook is installed (~3 pointer reads/frame) so map entry,
    // loading transitions, and actual loaded phase stay tracked even while overrides are Default.
    return g_moon_phase_hook_installed.load(std::memory_order_acquire);
}

void TickVisualMoonPhaseOnGameThread() noexcept {
    static bool was_loading_or_menu = true;
    static std::uint32_t last_packed_map = 0xFFFFFFFFu;
    static std::uint32_t pending_seam_map = 0xFFFFFFFFu;
    static int pending_seam_ticks = 0;
    static int applied_gparam_phase = -1; // effective visual phase 0..3 currently loaded in map
    static int last_moon_mode = BbSettings::MoonPhaseStoryDefault;
    static int last_fire_mode = BbSettings::DreamFireStoryDefault;
    static bool tz_reload_waiting = false;
    static bool tz_reload_saw_busy = false;
    static int tz_reload_wait_frames = 0;
    static std::uint64_t tz_reload_hits_before = 0ull;
    static int post_load_apply_ticks = 0;
    static bool post_load_from_loading_screen = false;
    static int periodic_apply_ticks = 0;

    if (!g_moon_phase_hook_installed.load(std::memory_order_acquire)) {
        return;
    }

    const int desired_moon = BbSettings::ClampMoonPhaseOverride(
        BbSettings::Get().moon_phase_override.load(std::memory_order_relaxed));
    const int desired_fire = BbSettings::ClampDreamFireOverride(
        BbSettings::Get().dream_fire_override.load(std::memory_order_relaxed));

    const bool loading = BbWorldState::IsLoadingScreenActiveNow(
        static_cast<std::uintptr_t>(ImageBase), 0x5800000ull);

    u64 world_chr_man = 0;
    u64 local_player = 0;
    const bool in_world =
        !loading &&
        SafeReadMoon(ImageBase + BbMoonPhase::Vma::WorldChrManPtr, world_chr_man) &&
        world_chr_man >= 0x10000ull &&
        SafeReadMoon(world_chr_man + 0x60ull, local_player) && local_player >= 0x10000ull;

    if (!in_world) {
        // Keep hook synced to global moon_phase_override during loading screens (do not leak
        // m21_00's dream_fire_override onto the destination map during MapBlockLoader::Load).
        g_visual_hook_override_phase.store(
            (desired_moon >= BbSettings::MoonPhaseMorning &&
             desired_moon <= BbSettings::MoonPhaseBloodMoon)
                ? (desired_moon - 1)
                : -1,
            std::memory_order_release);
        was_loading_or_menu = true;
        pending_seam_map = 0xFFFFFFFFu;
        pending_seam_ticks = 0;
        tz_reload_waiting = false;
        tz_reload_saw_busy = false;
        tz_reload_wait_frames = 0;
        post_load_apply_ticks = 0;
        post_load_from_loading_screen = false;
        periodic_apply_ticks = 0;
        return;
    }

    u64 map_list = 0;
    if (!SafeReadMoon(ImageBase + BbMoonPhase::Vma::CurrentMapListPtr, map_list) ||
        map_list < 0x10000ull) {
        return;
    }
    const std::uint32_t packed_map = ReadCurrentPackedMapForMoon();
    if (packed_map == 0xFFFFFFFFu) {
        return;
    }

    u8 tz_busy = 0u;
    SafeReadMoon(map_list + BbMoonPhase::Vma::MapListTzBusyOff, tz_busy);

    const int desired_hook_phase =
        BbMoonPhase::ComputeDesiredGparamHookPhase(desired_moon, desired_fire, packed_map);
    const int real_story_phase = QueryRealStoryMoonPhase();
    const int eff_gparam_phase = (desired_hook_phase >= 0) ? desired_hook_phase : real_story_phase;
    const int eff_sky_phase =
        (desired_moon >= BbSettings::MoonPhaseMorning &&
         desired_moon <= BbSettings::MoonPhaseBloodMoon)
            ? (desired_moon - 1)
            : real_story_phase;
    const int eff_dream_sky_phase =
        (desired_moon >= BbSettings::MoonPhaseMorning &&
         desired_moon <= BbSettings::MoonPhaseBloodMoon)
            ? (desired_moon - 1)
            : (QueryRealStoryDreamEndgameSky() ? 3 : 0);
    g_sun_align_live_phase.store(
        (packed_map == BbMoonPhase::Vma::PackedMapHuntersDream) ? eff_dream_sky_phase
                                                                : eff_sky_phase,
        std::memory_order_relaxed);

    // Debounce seamless adjacent-map seam oscillations (e.g. Tomb of Oedon m24_01 <-> Cathedral
    // Ward m24_00 staircase where packed_map bounces 3x in 58 ms): require 20 stable ticks before
    // treating a non-loading map ID flip as a real zone transition, and NEVER wipe StaticMeshRegistry
    // on seamless walking (wiping StaticMeshRegistry mid-walk empties TLAS/GbufMDI and causes chaotic
    // RT shadow/GI/reflection strobing + 15 ms hitches!).
    bool seamless_map_changed = false;
    if (!was_loading_or_menu && packed_map != last_packed_map) {
        if (packed_map == pending_seam_map) {
            if (++pending_seam_ticks >= 20) {
                seamless_map_changed = true;
                pending_seam_map = 0xFFFFFFFFu;
                pending_seam_ticks = 0;
            }
        } else {
            pending_seam_map = packed_map;
            pending_seam_ticks = 1;
        }
    } else {
        pending_seam_map = 0xFFFFFFFFu;
        pending_seam_ticks = 0;
    }

    const bool entered_from_load = was_loading_or_menu;
    const bool entered_or_changed_map = entered_from_load || seamless_map_changed;
    if (entered_or_changed_map) {
        was_loading_or_menu = false;
        last_packed_map = packed_map;
        g_sun_align_stable_packed_map.store(packed_map, std::memory_order_relaxed);
        const int loaded_ov = g_moon_phase_last_loaded_phase.load(std::memory_order_relaxed);
        applied_gparam_phase = (loaded_ov >= 0 && loaded_ov <= 3) ? loaded_ov : real_story_phase;
        last_moon_mode = desired_moon;
        last_fire_mode = desired_fire;
        tz_reload_waiting = false;
        tz_reload_saw_busy = false;
        tz_reload_wait_frames = 0;
        const bool any_override =
            (desired_moon != BbSettings::MoonPhaseStoryDefault) ||
            (packed_map == BbMoonPhase::Vma::PackedMapHuntersDream &&
             desired_fire != BbSettings::DreamFireStoryDefault);
        post_load_apply_ticks = any_override ? (entered_from_load ? 65 : 20) : 0;
        post_load_from_loading_screen = entered_from_load;
        periodic_apply_ticks = 0;
        if (any_override && applied_gparam_phase == eff_gparam_phase) {
            const auto counts = ApplyVisualWorldOverrides(
                packed_map, eff_sky_phase, eff_dream_sky_phase, desired_fire,
                desired_moon != BbSettings::MoonPhaseStoryDefault,
                desired_fire != BbSettings::DreamFireStoryDefault);
            if (entered_from_load) {
                if (counts.obj_toggled > 0) {
                    Vulkan::StaticMeshRegistry::RequestAllEntitiesResyncGlobal();
                }
                BbGoldenEngine::NoteDolStreamBurst(240u);
            }
            std::fprintf(stderr,
                         "[bb-moon] Map enter (%s): mode=%s dream_fire=%s eff_phase=%d map=0x%08x "
                         "hook_hits=%llu sky_toggled=%d obj_toggled=%d sfx_toggled=%d fire_toggled=%d\n",
                         entered_from_load ? "load" : "seam",
                         BbSettings::MoonPhaseOverrideIniValue(desired_moon),
                         BbSettings::DreamFireOverrideIniValue(desired_fire), eff_gparam_phase,
                         packed_map,
                         static_cast<unsigned long long>(
                             g_moon_phase_hook_hits.load(std::memory_order_relaxed)),
                         counts.sky_toggled, counts.obj_toggled, counts.sfx_toggled,
                         counts.fire_toggled);
        }
    }

    if (tz_reload_waiting) {
        if (tz_busy != 0u) {
            tz_reload_saw_busy = true;
        }
        ++tz_reload_wait_frames;
        const bool finished = (tz_reload_saw_busy && tz_busy == 0u) ||
                              (!tz_reload_saw_busy && tz_reload_wait_frames >= 12) ||
                              tz_reload_wait_frames >= 180;
        if (finished) {
            const bool saw_busy = tz_reload_saw_busy;
            const int waited = tz_reload_wait_frames;
            const std::uint64_t hits_now = g_moon_phase_hook_hits.load(std::memory_order_relaxed);
            tz_reload_waiting = false;
            tz_reload_saw_busy = false;
            tz_reload_wait_frames = 0;
            const auto counts = ApplyVisualWorldOverrides(
                packed_map, eff_sky_phase, eff_dream_sky_phase, desired_fire, true,
                packed_map == BbMoonPhase::Vma::PackedMapHuntersDream);
            Vulkan::StaticMeshRegistry::RequestAllEntitiesResyncGlobal();
            BbGoldenEngine::NoteDolStreamBurst(240u);
            std::fprintf(stderr,
                         "[bb-moon] TimeZone reload done: mode=%s dream_fire=%s eff_phase=%d "
                         "map=0x%08x hook_hits=%llu (+%llu) tz_busy_seen=%d wait_frames=%d "
                         "sky_toggled=%d obj_toggled=%d sfx_toggled=%d fire_toggled=%d\n",
                         BbSettings::MoonPhaseOverrideIniValue(desired_moon),
                         BbSettings::DreamFireOverrideIniValue(desired_fire), eff_gparam_phase,
                         packed_map, static_cast<unsigned long long>(hits_now),
                         static_cast<unsigned long long>(hits_now - tz_reload_hits_before),
                         saw_busy ? 1 : 0, waited, counts.sky_toggled, counts.obj_toggled,
                         counts.sfx_toggled, counts.fire_toggled);
        }
    }

    const bool gparam_needs_reload = (eff_gparam_phase != applied_gparam_phase);
    const bool moon_changed = (desired_moon != last_moon_mode);
    const bool fire_changed = (desired_fire != last_fire_mode);

    if ((gparam_needs_reload || moon_changed || fire_changed) && !tz_reload_waiting &&
        tz_busy == 0u) {
        g_visual_hook_override_phase.store(desired_hook_phase, std::memory_order_release);
        const bool apply_sky = gparam_needs_reload || moon_changed;
        const bool apply_fire =
            (packed_map == BbMoonPhase::Vma::PackedMapHuntersDream) &&
            (fire_changed || gparam_needs_reload ||
             desired_fire != BbSettings::DreamFireStoryDefault);
        const auto counts = ApplyVisualWorldOverrides(packed_map, eff_sky_phase,
                                                      eff_dream_sky_phase, desired_fire, apply_sky,
                                                      apply_fire);
        if (counts.sky_toggled > 0 || counts.obj_toggled > 0) {
            Vulkan::StaticMeshRegistry::RequestAllEntitiesResyncGlobal();
        }
        const std::uint64_t hits_before = g_moon_phase_hook_hits.load(std::memory_order_relaxed);
        if (gparam_needs_reload) {
            const u8 req_one = 1u;
            SafeWriteMoon(map_list + BbMoonPhase::Vma::MapListTzRequestOff, req_one);
            tz_reload_waiting = true;
            tz_reload_saw_busy = false;
            tz_reload_wait_frames = 0;
            tz_reload_hits_before = hits_before;
            applied_gparam_phase = eff_gparam_phase;
        }
        last_moon_mode = desired_moon;
        last_fire_mode = desired_fire;
        std::fprintf(stderr,
                     "[bb-moon] Apply: mode=%s dream_fire=%s eff_phase=%d (tz_req=%d) map=0x%08x "
                     "hook_hits=%llu sky_toggled=%d obj_toggled=%d sfx_toggled=%d fire_toggled=%d "
                     "(story flags untouched)\n",
                     BbSettings::MoonPhaseOverrideIniValue(desired_moon),
                     BbSettings::DreamFireOverrideIniValue(desired_fire), eff_gparam_phase,
                     gparam_needs_reload ? 1 : 0, packed_map,
                     static_cast<unsigned long long>(hits_before), counts.sky_toggled,
                     counts.obj_toggled, counts.sfx_toggled, counts.fire_toggled);
    }

    const bool any_active_override =
        (desired_moon != BbSettings::MoonPhaseStoryDefault) ||
        (packed_map == BbMoonPhase::Vma::PackedMapHuntersDream &&
         desired_fire != BbSettings::DreamFireStoryDefault);

    if (post_load_apply_ticks > 0) {
        --post_load_apply_ticks;
        if (any_active_override &&
            (post_load_apply_ticks == 63 || post_load_apply_ticks == 45 ||
             post_load_apply_ticks == 0)) {
            const auto counts = ApplyVisualWorldOverrides(
                packed_map, eff_sky_phase, eff_dream_sky_phase, desired_fire,
                desired_moon != BbSettings::MoonPhaseStoryDefault,
                desired_fire != BbSettings::DreamFireStoryDefault);
            if (post_load_from_loading_screen && counts.obj_toggled > 0) {
                Vulkan::StaticMeshRegistry::RequestAllEntitiesResyncGlobal();
            }
            if (post_load_from_loading_screen) {
                BbGoldenEngine::NoteDolStreamBurst(240u);
            }
            periodic_apply_ticks = 0;
        }
    } else if (any_active_override && !tz_reload_waiting) {
        // Re-apply idempotently every ~120 ticks (~1-2 s) so seamlessly streamed adjacent map
        // blocks (e.g. Tomb of Oedon -> Cathedral Ward -> Hemwick / Old Yharnam) also pick up
        // the visual skybox, sky objects, and lightshaft SFX right after map-init EMEVD runs.
        if (++periodic_apply_ticks >= 120) {
            periodic_apply_ticks = 0;
            (void)ApplyVisualWorldOverrides(
                packed_map, eff_sky_phase, eff_dream_sky_phase, desired_fire,
                desired_moon != BbSettings::MoonPhaseStoryDefault,
                desired_fire != BbSettings::DreamFireStoryDefault);
        }
    } else {
        periodic_apply_ticks = 0;
    }
}

void GetSunMoonAlignTelemetry(bool& hooks_installed, bool& active, bool& matched,
                              bool& used_parallax, std::uint32_t& map_id, int& visual_phase,
                              float& vanilla_az, float& vanilla_el,
                              float& aligned_az, float& aligned_el,
                              std::uint64_t& aligned_calls) noexcept {
    hooks_installed = Detail::g_sun_align_hooks_installed.load(std::memory_order_acquire);
    active = hooks_installed && BbSettings::EffectiveAlignSunMoon();
    matched = Detail::g_sun_align_matched.load(std::memory_order_relaxed);
    used_parallax = Detail::g_sun_align_parallax.load(std::memory_order_relaxed);
    map_id = Detail::g_sun_align_map_id.load(std::memory_order_relaxed);
    visual_phase = Detail::g_sun_align_telemetry_phase.load(std::memory_order_relaxed);
    vanilla_az = Detail::g_sun_align_vaz.load(std::memory_order_relaxed);
    vanilla_el = Detail::g_sun_align_vel.load(std::memory_order_relaxed);
    aligned_az = Detail::g_sun_align_aaz.load(std::memory_order_relaxed);
    aligned_el = Detail::g_sun_align_ael.load(std::memory_order_relaxed);
    aligned_calls = Detail::g_sun_align_calls.load(std::memory_order_relaxed);
}

bool AlignCsmSunDirOnCpu1(float dir4[4]) noexcept {
    return Detail::AlignCsmSunDirImpl(dir4);
}

bool GetLiveSunMoonDir(float out_dir[3], bool& out_aligned) noexcept {
    if (!out_dir || !Detail::g_live_csm_dir_valid.load(std::memory_order_acquire)) {
        out_aligned = false;
        return false;
    }
    out_dir[0] = Detail::g_live_csm_dir_x.load(std::memory_order_relaxed);
    out_dir[1] = Detail::g_live_csm_dir_y.load(std::memory_order_relaxed);
    out_dir[2] = Detail::g_live_csm_dir_z.load(std::memory_order_relaxed);
    out_aligned = Detail::g_live_csm_dir_aligned.load(std::memory_order_relaxed);
    return true;
}

} // namespace BbGuestHooks

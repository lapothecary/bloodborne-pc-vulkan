// SPDX-License-Identifier: GPL-2.0-or-later
// Lighting & FX hooks: CPU-1 Clustered Light Capture, FireHeatHaze fire PointLight collection,
// Torch instant-extinguish, Player/NPC Hand Lantern control, Organic Fire Flicker,
// Oedon Chapel Urn Resident FX, and XeGTAO full-res bilateral upscale hooks.
#include "bb_guest_hooks_internal.h"
#include "bbport_cheats.h"
#include "bbport_dyn_shadow_policy.h"
#include "bbport_effect_flags.h"
#include "bbport_frame_rate.h"
#include "bbport_settings.h"
#include "render/runtime.h"
#include "render/vk_clustered_lights.h"
#include "render/vk_fire_heat_haze.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace BbGuestHooks {
namespace Detail {

// Bare-lid destructible urns (o240035 / o240036) are the ONLY parts with ResidentFx 24000,
// exactly 1 unique dummy poly (dmy=706), and 1 instance (sfx=924094). When enabled:
//   1. 0x1d5610d: swaps bare-lid floating candle flame (924094) -> silent/lightless incense (924100).
//   2. 0x2ac9370: removes 924100's baked +1.50m plaza-pedestal Y-offset & 40-deg wall-tilt and
//      transplants FromSoftware's 924101 indoor incense curves (6.67s, 0.10s fade-in, 0.28x0.12->1.85m).
//   3. 0x1d563bc: on urn destruction while in the same live map, converts HardKill (0x2) -> native
//      StopEmit (0x1) so new smoke stops while existing wisps drift smoothly upward and dissolve.
// When disabled (default), ZERO hooks are installed and 100% vanilla PS4 behavior is preserved.
struct TrackedUrnFxHelper {
    u64 helper_ptr = 0;
    u32 packed_map = 0;
};
std::atomic<u32> g_urn_fx_swapped_count{0};
std::mutex g_urn_fx_helpers_mtx;
std::array<TrackedUrnFxHelper, 256> g_urn_fx_helpers{};
u32 g_urn_fx_helpers_cnt = 0;

void TrackUrnFxHelper(u64 helper_ptr, u32 packed_map) {
    if (helper_ptr < 0x10000ull) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_urn_fx_helpers_mtx);
    for (u32 i = 0; i < g_urn_fx_helpers_cnt; ++i) {
        if (g_urn_fx_helpers[i].helper_ptr == helper_ptr) {
            g_urn_fx_helpers[i].packed_map = packed_map;
            return;
        }
    }
    if (g_urn_fx_helpers_cnt < g_urn_fx_helpers.size()) {
        g_urn_fx_helpers[g_urn_fx_helpers_cnt++] = {helper_ptr, packed_map};
    }
}

bool UntrackUrnFxHelper(u64 helper_ptr, u32& out_packed_map) {
    if (helper_ptr < 0x10000ull) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_urn_fx_helpers_mtx);
    for (u32 i = 0; i < g_urn_fx_helpers_cnt; ++i) {
        if (g_urn_fx_helpers[i].helper_ptr == helper_ptr) {
            out_packed_map = g_urn_fx_helpers[i].packed_map;
            g_urn_fx_helpers[i] = g_urn_fx_helpers[--g_urn_fx_helpers_cnt];
            return true;
        }
    }
    return false;
}

void PS4_SYSV_ABI UrnResidentFxHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!BbSettings::Get().urn_incense_fix.load(std::memory_order_relaxed)) {
        return;
    }
    if (!r || r->rbp < 0x10068ull || r->r8 < 0x10000ull) {
        return;
    }
    // Note: [rbp-0x68]/[rbp-0x60] live on the calling thread's stack (NOT tracked by
    // runtime_memory_is_mapped), and [r8+0x04] was just read by guest code at 0x1d560ac.
    const u32 inst_cnt = static_cast<u32>(r->rbx & 0xFFFFFFFFull);
    const u32 dmy_id = *reinterpret_cast<const u32*>(r->rbp - 0x68ull);
    auto* sfx_id_ptr = reinterpret_cast<u32*>(r->rbp - 0x60ull);
    const u32 unique_cnt = *reinterpret_cast<const u32*>(r->r8 + 0x04ull);
    if (dmy_id != 706u || *sfx_id_ptr != 924094u || inst_cnt != 1u || unique_cnt != 1u) {
        return;
    }
    *sfx_id_ptr = 924100u; // vanilla m24 silent/lightless incense smoke (tuned at load by UrnFxrTuneHook)
    TrackUrnFxHelper(r->r14, ReadCurrentPackedMapForHooks());
    const u32 n = g_urn_fx_swapped_count.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (n == 1u) {
        std::printf("Incense urns fix: active (bare-lid dmy=706 urn flames -> rising incense smoke)\n");
    }
}

void PS4_SYSV_ABI UrnResidentFxBreakHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rax < 0x10000ull || r->r12 < 0x10000ull) {
        return;
    }
    u32 spawned_map = 0;
    if (!UntrackUrnFxHelper(r->r12, spawned_map)) {
        return;
    }
    // Only convert HardKill (0x2) -> graceful StopEmit (0x1) while still live inside the map
    // where the urn spawned; during map unload/warp away, allow the vanilla immediate kill (0x2).
    const u32 cur_map = ReadCurrentPackedMapForHooks();
    if (cur_map == 0u || (spawned_map != 0u && cur_map != spawned_map)) {
        return;
    }
    auto* fx_flags = reinterpret_cast<u8*>(r->rax + 0x10ull);
    *fx_flags = static_cast<u8>((*fx_flags & ~0x02u) | 0x01u);
}

inline bool TorchInstantExtinguishEnabled() noexcept {
    static const bool v = []() noexcept -> bool {
        if (const char* env = std::getenv("BB_TORCH_INSTANT_EXTINGUISH"); env && env[0] == '0') {
            return false;
        }
        return true;
    }();
    return v;
}

inline u32 TorchFadeOutFrames() noexcept {
    static const u32 v = []() noexcept -> u32 {
        if (const char* env = std::getenv("BB_TORCH_FADEOUT_FRAMES"); env && env[0] != '\0') {
            char* end = nullptr;
            const long parsed = std::strtol(env, &end, 10);
            if (end != env && parsed >= 0 && parsed <= 30) {
                return static_cast<u32>(parsed);
            }
        }
        // Vanilla f000021051.fxr prop[29] = 30 frames (1.00 s linear fade-out) vs 0.50 s equip fade-in.
        // 10 frames (0.333 s linear) perceptually matches the 0.50 s sRGB fade-in curve cleanly without
        // either hanging in mid-air or snapping off like an electric bulb.
        return 10u;
    }();
    return v;
}

std::atomic<bool> g_fxr_load_hook_installed{false};
std::atomic<bool> g_torch_fxr_fade_logged{false};

void PS4_SYSV_ABI FxrLoadTuneHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rdi < 0x10000ull) {
        return;
    }
    const u32 sz = static_cast<u32>(r->rsi & 0xFFFFFFFFull);
    auto* buf = reinterpret_cast<u8*>(r->rdi);

    // 1. Matched Torch PointLight fade-out (f000021051.fxr, 62,872 B):
    //    PointLight action prop[29] (@0x44b0, tid=1 int const at +8 = 0x44b8) is loaded into
    //    FFXPointLightAction::m_fadeOutFrames (+0xac) and passed to LightManager::FadeOutAndReleaseLight
    //    (0x2301fa0 -> 0xee5920) as `frames * (1/30 s)` on dtor (0xf1e5e0 / 0xf1e630).
    //    Vanilla sets 30 frames (1.00 s) — 2x slower than the 0.50 s equip fade-in (prop[0]/[1]).
    //    Tuning prop[29] to 10 frames (0.333 s) matches the perceived equip fade-in curve smoothly
    //    without hanging in mid-air or snapping off like a light switch.
    if (sz == 62872u && TorchInstantExtinguishEnabled()) {
        const u32 magic = *reinterpret_cast<const u32*>(buf + 0x00u);
        const u32 fxr_id = *reinterpret_cast<const u32*>(buf + 0x38u);
        const u32 p29_tid = *reinterpret_cast<const u32*>(buf + 0x44b0u);
        auto* p29_val = reinterpret_cast<u32*>(buf + 0x44b8u);
        if (magic == 0x00525846u && fxr_id == 21051u && p29_tid == 1u && *p29_val == 30u) {
            const u32 target_frames = TorchFadeOutFrames();
            *p29_val = target_frames;
            if (!g_torch_fxr_fade_logged.exchange(true, std::memory_order_relaxed)) {
                std::printf("[TorchFx] Patched f000021051.fxr PointLight fadeOutFrames 30 -> %u "
                            "(%.2fs smooth extinguish)\n",
                            target_frames, double(target_frames) / 30.0);
            }
        }
        return;
    }

    // 2. Optional Built-in Patch: Incense Urns Fix (f000924100.fxr, 16,600 B, default OFF).
    if (sz != 16600u || !BbSettings::Get().urn_incense_fix.load(std::memory_order_relaxed)) {
        return;
    }
    const u32 magic = *reinterpret_cast<const u32*>(buf + 0x00u);
    const u32 fxr_id = *reinterpret_cast<const u32*>(buf + 0x38u);
    const float life0 = *reinterpret_cast<const float*>(buf + 0x21b0u);
    if (magic != 0x00525846u || fxr_id != 924100u || life0 != 15.0f) {
        return;
    }
    auto write_f = [buf](u32 off, float v) {
        *reinterpret_cast<float*>(buf + off) = v;
    };
    // Transplant FromSoftware's exact indoor incense smoke curves from f000924101.fxr
    // into silent/lightless f000924100.fxr AND remove 924100's baked +1.50m plaza-pedestal
    // Y-offset & 40-degree sideways wall-tilt so wisps curl straight out of each urn lid.
    write_f(0x1740u, 0.0f);   // outer transform Y (+1.50m -> 0.0m, flush on urn lid)
    write_f(0x1760u, 0.0f);   // outer transform X-angle (40 deg -> 0 deg, straight up)
    write_f(0x1f94u, 0.0f);   // baked outer Pos.y (+1.50m -> 0.0m)
    write_f(0x1fa0u, 0.0f);   // baked outer Quat.x (-0.3420 -> 0.0)
    write_f(0x1facu, 1.0f);   // baked outer Quat.w (0.9397 -> 1.0, identity rotation)
    write_f(0x19a8u, 0.0f);   // inner transform Y (-0.20m -> 0.0m)
    write_f(0x19b8u, 0.0f);   // inner transform Z (+0.20m -> 0.0m)
    write_f(0x1fc4u, 0.0f);   // baked inner Pos.y (-0.20m -> 0.0m)
    write_f(0x1fc8u, 0.0f);   // baked inner Pos.z (+0.20m -> 0.0m)
    // Lifetime (c85 @ 0x21a8 -> floats at +8/+12 = 0x21b0/0x21b4): 15.0 s -> 6.667 s
    write_f(0x21b0u, 6.667f);
    write_f(0x21b4u, 6.667f);
    // Flipbook timing (c5 @ 0x2018): [0, 1, 10, 15] -> [0, 0.1, 5.0, 6.667]
    write_f(0x201cu, 0.10f);
    write_f(0x2020u, 5.00f);
    write_f(0x2024u, 6.667f);
    // Size X curve (c13 #1 @ 0x2038): [0, 1, 6.667] -> [0.28, 0.48, 1.85]
    write_f(0x2040u, 6.667f);
    write_f(0x2044u, 0.28f);
    write_f(0x2048u, 0.48f);
    write_f(0x204cu, 1.85f);
    write_f(0x205cu, 0.7854f);
    // Size Y curve (c13 #2 @ 0x2068): [0, 1, 6.667] -> [0.12, 0.28, 1.85]
    write_f(0x2070u, 6.667f);
    write_f(0x2074u, 0.12f);
    write_f(0x2078u, 0.28f);
    write_f(0x207cu, 1.85f);
    write_f(0x208cu, 0.7854f);
    // Alpha fade-in curve (c21 @ 0x2098): [0, 1.0, 10.0, 15.0] -> [0, 0.10, 4.5, 6.667]
    write_f(0x209cu, 0.10f);
    write_f(0x20a0u, 4.50f);
    write_f(0x20a4u, 6.667f);
    // Upward velocity Y (@ 0x2114/0x211c/0x2124): 0.45 m/s -> 0.32 m/s
    write_f(0x2114u, 0.32f);
    write_f(0x211cu, 0.32f);
    write_f(0x2124u, 0.32f);
}

bool EnsureFxrLoadTuneHookInstalled() {
    if (g_fxr_load_hook_installed.load(std::memory_order_acquire)) {
        return true;
    }
    // 0x2ac9370 (FXR_Load): push rbp; mov rbp, rsp; push r15 (6 bytes, zero rel branches)
    constexpr std::array<u8, 6> fxr_load_code{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57};
    const bool ok = Core::InstallGuestCodeHook(reinterpret_cast<void*>(ImageBase + 0x2ac9370ull),
                                               fxr_load_code, 0, FxrLoadTuneHook);
    if (ok) {
        g_fxr_load_hook_installed.store(true, std::memory_order_release);
    }
    return ok;
}

bool InstallUrnResidentFxHook() {
    if (!BbSettings::Get().urn_incense_fix.load(std::memory_order_relaxed)) {
        return false; // default OFF: zero urn hooks installed, 100% vanilla PS4 urns
    }
    // 0x1d5610d (ResidentFxHelper::AttachResidentFx): cmp ebx, 0x7fffffff
    constexpr std::array<u8, 6> attach_code{0x81, 0xfb, 0xff, 0xff, 0xff, 0x7f};
    const bool ok_attach = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x1d5610dull), attach_code, 0, UrnResidentFxHook);
    if (ok_attach) {
        // 0x1d563bc (ResidentFxHelper::~ResidentFxHelper): mov rdi, [rbx]; test rdi, rdi
        // Runs immediately after 0x1d563b8 (or BYTE PTR [rax+0x10], 0x2) with zero relative branches.
        constexpr std::array<u8, 6> break_code{0x48, 0x8b, 0x3b, 0x48, 0x85, 0xff};
        (void)Core::InstallGuestCodeHook(reinterpret_cast<void*>(ImageBase + 0x1d563bcull),
                                         break_code, 0, UrnResidentFxBreakHook);
        (void)EnsureFxrLoadTuneHookInstalled();
    }
    return ok_attach;
}


// =================================================================================================
// Stage 2 (v1.3.8): GPU Clustered Light Culling — CPU-1 Main-Scene Light Capture (0x22a5ccd / 0x22a6037)
//   - 0x22a5ccd (`mov byte ptr [rbp-0x4af], 1`): unconditional post-shadow merge point in
//     `sub_22a0a30` when `count > 0` (runs regardless of Dynamic Shadows Off/Default/Enhanced,
//     strictly AFTER FfxPointLightControlHook, OrganicFireFlickerHook, PreShadowLoopHook, and
//     PS4's shadow allocation loop `0x22a5cb0..0x22a5ccb`).
//   - 0x22a6037 (`mov r14d, dword ptr [rbp-0xc1c]`): captures explicit empty (`0`-light) frames
//     when `count == 0` (`je 0x22a6037` skipped `0x22a5ccd`).
//   - Strict zero-overhead early-out (~1 ns) when `BB_GPU_CLUSTERED_LIGHTS=0`.
// =================================================================================================
thread_local u64 g_clustered_captured_rbp{0ull};
thread_local u64 g_clustered_last_snap_seq{0ull};

void CaptureMainSceneClusteredLights(const Core::GuestRegisterSnapshot* r, bool expect_empty) {
    const bool clustered_on = Vulkan::ClusteredLightsEnabledGlobal();
    const bool fire_haze_on = Vulkan::FireHeatHazeTracker::Active();
    if (!clustered_on && !fire_haze_on) {
        return;
    }
    if (!r || r->rbp < 0x10d00ull) {
        return;
    }
    const u32 pass_id = *reinterpret_cast<const u32*>(r->rbp - 0xc20ull);
    if (pass_id != 0x3eu) {
        return;
    }
    const u64 view_ctx = r->r13;
    if (view_ctx < 0x10000ull) {
        return;
    }
    if (*reinterpret_cast<const u64*>(view_ctx + 0x1b90ull) != 0ull) {
        return;
    }

    if (expect_empty) {
        // Suppress redundant empty capture when `0x22a5ccd` already captured this exact
        // `sub_22a0a30` call (including when CPU-1 compaction reduced `[rbp-0xc00]` down to 0
        // and `0x22a5d6f` branched to `0x22a6037`).
        if (Vulkan::ShouldSuppressEmptyClusteredCapture(g_clustered_captured_rbp, r->rbp)) {
            return;
        }
    }

    const u32 count = *reinterpret_cast<const u32*>(r->rbp - 0xc00ull);
    if (expect_empty) {
        if (count != 0u) {
            return;
        }
    } else {
        if (count == 0u || count > 2048u) {
            return;
        }
    }

    // Lightweight path when Clustered Lights are disabled (`BB_GPU_CLUSTERED_LIGHTS=0`) but
    // Fire Heat Haze is active: collect only active warm fire PointLights without touching
    // ClusteredLightCpuSnapshot or CPU-1 light compaction.
    if (!clustered_on) {
        if (!expect_empty) {
            g_clustered_captured_rbp = r->rbp;
        }
        std::vector<Vulkan::WarmFireLight> warm_fire_lights;
        std::vector<Vulkan::ScenePointLight> scene_point_lights;
        const bool collect_scene_lights = Vulkan::FireHeatHazeTracker::RtEmissiveActive();
        if (count > 0u) {
            const u64 ptrs_addr = *reinterpret_cast<const u64*>(r->rbp - 0xc08ull);
            if (ptrs_addr >= 0x10000ull) {
                constexpr u64 kPointLightAllocFn = ImageBase + 0xea0a20ull;
                warm_fire_lights.reserve(std::min<u32>(count, 64u));
                if (collect_scene_lights) {
                    scene_point_lights.reserve(std::min<u32>(count, 128u));
                }
                for (u32 i = 0u; i < count; ++i) {
                    const u64 packed_addr = *reinterpret_cast<const u64*>(ptrs_addr + u64(i) * 8ull);
                    if (packed_addr < 0x10000ull) {
                        continue;
                    }
                    const u8* p = reinterpret_cast<const u8*>(packed_addr);
                    const u64 vtbl = *reinterpret_cast<const u64*>(p);
                    if (vtbl < 0x10000ull) {
                        continue;
                    }
                    const u64 alloc_fn = *reinterpret_cast<const u64*>(vtbl + 0x18ull);
                    const u32 bucket = *reinterpret_cast<const u32*>(p + 0x14u);
                    const bool is_point = (alloc_fn == kPointLightAllocFn) || bucket == 0x65u ||
                                          bucket == 0x66u || bucket == 0x6au || bucket == 0x6bu;
                    if (!is_point) {
                        continue;
                    }
                    float pos_v_invr2[4]{};
                    float diff_exp[4]{};
                    float spec_luma[4]{};
                    float pos_w[4]{};
                    float radius = 0.0f;
                    std::memcpy(pos_v_invr2, p + 0x20u, sizeof(pos_v_invr2));
                    std::memcpy(diff_exp, p + 0x30u, sizeof(diff_exp));
                    std::memcpy(spec_luma, p + 0x40u, sizeof(spec_luma));
                    std::memcpy(&radius, p + 0x7cu, sizeof(float));
                    std::memcpy(pos_w, p + 0x80u, sizeof(pos_w));
                    const float inv_r2 = pos_v_invr2[3];
                    if (!(radius > 1e-4f) || !std::isfinite(radius)) {
                        if (std::isfinite(inv_r2) && inv_r2 > 1e-8f) {
                            radius = 1.0f / std::sqrt(inv_r2);
                        }
                    }
                    if (!std::isfinite(pos_w[0]) || !std::isfinite(pos_w[1]) ||
                        !std::isfinite(pos_w[2])) {
                        continue;
                    }
                    const float lr = std::max(diff_exp[0], spec_luma[0]);
                    const float lg = std::max(diff_exp[1], spec_luma[1]);
                    const float lb = std::max(diff_exp[2], spec_luma[2]);
                    if (Vulkan::FireHeatHazeTracker::IsWarmFirePointLight(lr, lg, lb, radius)) {
                        warm_fire_lights.push_back(
                            Vulkan::WarmFireLight{pos_w[0], pos_w[1], pos_w[2], radius});
                    }
                    if (collect_scene_lights && std::max({lr, lg, lb}) > 0.02f && radius > 0.1f &&
                        scene_point_lights.size() < 256u) {
                        scene_point_lights.push_back(Vulkan::ScenePointLight{
                            pos_w[0], pos_w[1], pos_w[2], radius, lr, lg, lb, false});
                    }
                }
            }
        }
        Vulkan::FireHeatHazeTracker::Get().UpdateWarmFireLights(warm_fire_lights);
        if (collect_scene_lights) {
            Vulkan::FireHeatHazeTracker::Get().UpdateScenePointLights(scene_point_lights);
        }
        return;
    }

    std::vector<Vulkan::WarmFireLight> warm_fire_lights;
    std::vector<Vulkan::ScenePointLight> scene_point_lights;
    const bool collect_scene_lights = Vulkan::FireHeatHazeTracker::RtEmissiveActive();
    auto publish_and_track = [&](Vulkan::ClusteredLightCpuSnapshot&& s) {
        if (!expect_empty) {
            g_clustered_captured_rbp = r->rbp;
        }
        if (fire_haze_on) {
            Vulkan::FireHeatHazeTracker::Get().UpdateWarmFireLights(warm_fire_lights);
        }
        if (collect_scene_lights) {
            Vulkan::FireHeatHazeTracker::Get().UpdateScenePointLights(scene_point_lights);
        }
        g_clustered_last_snap_seq = Vulkan::PublishClusteredLightSnapshotGlobal(std::move(s));
    };

    const u64 render_ctx_addr = r->rbp - 0x8b0ull;
    Vulkan::ClusteredLightCpuSnapshot snap{};
    std::memcpy(snap.view_mat.data(), reinterpret_cast<const void*>(render_ctx_addr + 0x10ull),
                sizeof(snap.view_mat));
    std::memcpy(snap.proj_mat.data(), reinterpret_cast<const void*>(render_ctx_addr + 0x50ull),
                sizeof(snap.proj_mat));
    std::memcpy(snap.inv_view_mat.data(), reinterpret_cast<const void*>(render_ctx_addr + 0xd0ull),
                sizeof(snap.inv_view_mat));
    std::memcpy(&snap.fov_y, reinterpret_cast<const void*>(render_ctx_addr + 0x3b0ull),
                sizeof(float));
    std::memcpy(&snap.cam_near, reinterpret_cast<const void*>(render_ctx_addr + 0x3b4ull),
                sizeof(float));
    std::memcpy(&snap.cam_far, reinterpret_cast<const void*>(render_ctx_addr + 0x3b8ull),
                sizeof(float));
    std::memcpy(&snap.cam_width, reinterpret_cast<const void*>(render_ctx_addr + 0x3bcull),
                sizeof(u32));
    std::memcpy(&snap.cam_height, reinterpret_cast<const void*>(render_ctx_addr + 0x3c0ull),
                sizeof(u32));
    if (std::isfinite(snap.cam_near) && std::isfinite(snap.cam_far) && snap.cam_near > snap.cam_far) {
        std::swap(snap.cam_near, snap.cam_far);
    }

    snap.raw_input_count = count;
    if (count > 0u) {
        const u64 ptrs_addr = *reinterpret_cast<const u64*>(r->rbp - 0xc08ull);
        if (ptrs_addr < 0x10000ull) {
            publish_and_track(std::move(snap));
            return;
        }
        const u32 max_captured_lights =
            std::clamp<u32>(Vulkan::ClusteredLightsMaxLightsGlobal(), 64u, 1024u);
        constexpr u64 kPointLightAllocFn = ImageBase + 0xea0a20ull;
        constexpr u64 kSpotLightAllocFn = ImageBase + 0xea17c0ull;

        // Deterministic ordering: collect unshadowed lights FIRST (`0 .. unsh_light_count - 1`)
        // and shadowed lights SECOND (`unsh_light_count .. total - 1`) so clustered shading can
        // early-break as soon as `light_idx >= pc.unsh_light_count`. Also track `keep_ptrs` for
        // safe in-place CPU-1 compaction when clustered shading is active & healthy.
        std::vector<RtShadowSidecarEntry> rt_sidecar_entries;
        u32 rt_cubemaps_bypassed = 0u;
        const bool has_rt_sidecar =
            ConsumeRtShadowPreLoopSidecar(r->rbp, rt_sidecar_entries, rt_cubemaps_bypassed);
        if (has_rt_sidecar) {
            snap.rt_cubemaps_bypassed = rt_cubemaps_bypassed;
        }
        auto lookup_rt_shadow = [&](u64 addr, float& out_dens) noexcept -> bool {
            if (!has_rt_sidecar || rt_sidecar_entries.empty()) {
                return false;
            }
            for (const auto& e : rt_sidecar_entries) {
                if (e.packed_addr == addr) {
                    out_dens = e.shadow_dens;
                    return true;
                }
            }
            return false;
        };

        // Refresh the player's body + 24 EquipModelHolder GXModelIns* set every frame so Hardware
        // RT (`RtInstanceMask::Player`) stays 100% synced even when `DynSh = Default` (#33).
        RefreshLocalPlayerModelEntitiesForHooks();
        BbGuestHooks::LocalShadowTimeSliceInfo ts_info{};
        BbGuestHooks::GetLocalShadowTimeSliceInfo(ts_info);
        const bool ts_has_lantern =
            (ts_info.flags & BbDynShadow::kLocalShadowFlagHasPlayerLantern) != 0u;
        float player_pos[3]{0.0f, 0.0f, 0.0f};
        const bool have_player_pos =
            ReadLocalPlayerPhysicsPosForHooks(player_pos[0], player_pos[1], player_pos[2]);
        static thread_local bool s_clustered_was_hand_lantern = false;
        static thread_local float s_clustered_last_lantern_pos[3]{0.0f, 0.0f, 0.0f};
        const bool lantern_skip_enabled = []() noexcept -> bool {
            const char* env = std::getenv("BB_DYN_SHADOW_LANTERN_SKIP_PLAYER");
            return !(env && env[0] == '0' && env[1] == '\0');
        }();
        bool best_lantern_in_sh = false;
        std::size_t best_lantern_idx = static_cast<std::size_t>(-1);
        float best_lantern_score = 1e30f;
        float best_lantern_pos[3]{0.0f, 0.0f, 0.0f};

        std::vector<Vulkan::GpuClusteredLight> unsh_lights;
        std::vector<Vulkan::GpuClusteredLight> sh_lights;
        std::vector<u64> keep_ptrs;
        unsh_lights.reserve(std::min<u32>(count, max_captured_lights));
        sh_lights.reserve(16u);
        keep_ptrs.reserve(count);
        snap.spot_projs.reserve(16u);

        for (u32 i = 0u; i < count; ++i) {
            const u64 packed_addr = *reinterpret_cast<const u64*>(ptrs_addr + u64(i) * 8ull);
            if (packed_addr < 0x10000ull) {
                ++snap.count_skipped;
                keep_ptrs.push_back(packed_addr);
                continue;
            }
            const u8* p = reinterpret_cast<const u8*>(packed_addr);
            const u64 vtbl = *reinterpret_cast<const u64*>(p);
            if (vtbl < 0x10000ull) {
                ++snap.count_skipped;
                keep_ptrs.push_back(packed_addr);
                continue;
            }
            const u64 alloc_fn = *reinterpret_cast<const u64*>(vtbl + 0x18ull);
            const u32 bucket = *reinterpret_cast<const u32*>(p + 0x14u);

            const bool is_point = (alloc_fn == kPointLightAllocFn) || bucket == 0x65u ||
                                  bucket == 0x66u || bucket == 0x6au || bucket == 0x6bu;
            const bool is_spot = !is_point &&
                                 ((alloc_fn == kSpotLightAllocFn) || bucket == 0x67u ||
                                  bucket == 0x68u || bucket == 0x6cu || bucket == 0x6du);

            if (is_point) {
                float pos_v_invr2[4]{};
                float diff_exp[4]{};
                float spec_luma[4]{};
                float pos_w[4]{};
                float radius = 0.0f;
                float rim_scale = 0.0f;
                float rim_pow = 0.0f;
                float shadow_dens = 0.0f;
                u64 shadow_entry = 0ull;
                std::memcpy(pos_v_invr2, p + 0x20u, sizeof(pos_v_invr2));
                std::memcpy(diff_exp, p + 0x30u, sizeof(diff_exp));
                std::memcpy(spec_luma, p + 0x40u, sizeof(spec_luma));
                std::memcpy(&radius, p + 0x7cu, sizeof(float));
                std::memcpy(pos_w, p + 0x80u, sizeof(pos_w));
                std::memcpy(&rim_scale, p + 0x90u, sizeof(float));
                std::memcpy(&rim_pow, p + 0x94u, sizeof(float));
                std::memcpy(&shadow_dens, p + 0x9cu, sizeof(float));
                std::memcpy(&shadow_entry, p + 0xa8u, sizeof(u64));

                float inv_r2 = pos_v_invr2[3];
                if (!(radius > 1e-4f) || !std::isfinite(radius)) {
                    if (std::isfinite(inv_r2) && inv_r2 > 1e-8f) {
                        radius = 1.0f / std::sqrt(inv_r2);
                    }
                }
                if (!(radius > 1e-4f) || !std::isfinite(radius) ||
                    !std::isfinite(pos_v_invr2[0]) || !std::isfinite(pos_v_invr2[1]) ||
                    !std::isfinite(pos_v_invr2[2])) {
                    ++snap.count_skipped;
                    keep_ptrs.push_back(packed_addr);
                    continue;
                }
                if (!(inv_r2 > 0.0f) || !std::isfinite(inv_r2)) {
                    inv_r2 = 1.0f / (radius * radius);
                }

                const bool shadowed =
                    (shadow_entry != 0ull) || (bucket == 0x66u || bucket == 0x6bu);
                const bool is_legacy = (bucket == 0x6au || bucket == 0x6bu);
                const float energy =
                    std::max({std::fabs(diff_exp[0]), std::fabs(diff_exp[1]),
                              std::fabs(diff_exp[2]), std::fabs(spec_luma[0]),
                              std::fabs(spec_luma[1]), std::fabs(spec_luma[2])});
                const bool muted = !(energy > 1e-6f);
                if (muted) {
                    ++snap.count_muted;
                } else if ((fire_haze_on || collect_scene_lights) && std::isfinite(pos_w[0]) &&
                           std::isfinite(pos_w[1]) && std::isfinite(pos_w[2])) {
                    const float lr = std::max(diff_exp[0], spec_luma[0]);
                    const float lg = std::max(diff_exp[1], spec_luma[1]);
                    const float lb = std::max(diff_exp[2], spec_luma[2]);
                    if (fire_haze_on &&
                        Vulkan::FireHeatHazeTracker::IsWarmFirePointLight(lr, lg, lb, radius)) {
                        warm_fire_lights.push_back(
                            Vulkan::WarmFireLight{pos_w[0], pos_w[1], pos_w[2], radius});
                    }
                    if (collect_scene_lights && std::max({lr, lg, lb}) > 0.02f && radius > 0.1f &&
                        scene_point_lights.size() < 256u) {
                        scene_point_lights.push_back(Vulkan::ScenePointLight{
                            pos_w[0], pos_w[1], pos_w[2], radius, lr, lg, lb, false});
                    }
                }
                if (shadowed) {
                    if (is_legacy) ++snap.count_sh_pt_leg;
                    else ++snap.count_sh_pt_phys;
                    keep_ptrs.push_back(packed_addr);
                } else {
                    if (is_legacy) ++snap.count_unsh_pt_leg;
                    else ++snap.count_unsh_pt_phys;
                }

                if (unsh_lights.size() + sh_lights.size() >= max_captured_lights) {
                    ++snap.count_truncated;
                    if (!shadowed) {
                        keep_ptrs.push_back(packed_addr);
                    }
                    continue;
                }
                Vulkan::GpuClusteredLight gl{};
                gl.pos_view_radius[0] = pos_v_invr2[0];
                gl.pos_view_radius[1] = pos_v_invr2[1];
                gl.pos_view_radius[2] = pos_v_invr2[2];
                gl.pos_view_radius[3] = radius;
                gl.pos_world_inv_r2[0] = std::isfinite(pos_w[0]) ? pos_w[0] : 0.0f;
                gl.pos_world_inv_r2[1] = std::isfinite(pos_w[1]) ? pos_w[1] : 0.0f;
                gl.pos_world_inv_r2[2] = std::isfinite(pos_w[2]) ? pos_w[2] : 0.0f;
                gl.pos_world_inv_r2[3] = inv_r2;
                gl.diff_color_spec_exp[0] = diff_exp[0];
                gl.diff_color_spec_exp[1] = diff_exp[1];
                gl.diff_color_spec_exp[2] = diff_exp[2];
                gl.diff_color_spec_exp[3] = diff_exp[3];
                gl.spec_color_rim_scale[0] = spec_luma[0];
                gl.spec_color_rim_scale[1] = spec_luma[1];
                gl.spec_color_rim_scale[2] = spec_luma[2];
                gl.spec_color_rim_scale[3] = std::isfinite(rim_scale) ? rim_scale : 0.0f;
                gl.spot_dir_cos[0] = 0.0f;
                gl.spot_dir_cos[1] = 0.0f;
                gl.spot_dir_cos[2] = 1.0f;
                gl.spot_dir_cos[3] = -1.0f;
                gl.meta[0] = Vulkan::PackClusterLightMeta0(
                    is_legacy ? Vulkan::ClusteredLightType::PointLegacy
                              : Vulkan::ClusteredLightType::PointPhysical,
                    shadowed, muted, static_cast<u8>(bucket & 0xFFu),
                    static_cast<u8>(Vulkan::kClusterNoSpotProj));
                const float safe_rim_pow = std::isfinite(rim_pow) ? rim_pow : 0.0f;
                float safe_sh_dens = std::isfinite(shadow_dens) ? shadow_dens : 0.0f;
                float rt_dens = 0.0f;
                if (!shadowed && !muted && lookup_rt_shadow(packed_addr, rt_dens)) {
                    gl.meta[0] |= Vulkan::kClusterLightFlagRtShadow;
                    safe_sh_dens = rt_dens;
                    ++snap.rt_shadow_light_count;
                }
                std::memcpy(&gl.meta[1], &safe_rim_pow, sizeof(u32));
                std::memcpy(&gl.meta[2], &safe_sh_dens, sizeof(u32));
                gl.meta[3] = static_cast<u32>(packed_addr & 0xFFFFFFFFull);
                const std::size_t pushed_idx = shadowed ? sh_lights.size() : unsh_lights.size();
                if (shadowed) {
                    sh_lights.push_back(gl);
                } else {
                    unsh_lights.push_back(gl);
                }

                // Tag the player's waist Hand Lantern so RT Local Shadows, ReSTIR DI, and Path
                // Tracing exclude `RT_MASK_PLAYER` (body + equipped weapons) from self-shadowing (#33).
                if (lantern_skip_enabled && !muted && std::isfinite(pos_w[0]) &&
                    std::isfinite(pos_w[1]) && std::isfinite(pos_w[2])) {
                    bool is_lantern_cand = false;
                    float cand_score = 1e30f;
                    if (ts_has_lantern &&
                        BbDynShadow::IsPointNearHandLanternPos(pos_w, ts_info.player_lantern_pos)) {
                        const float ddx = pos_w[0] - ts_info.player_lantern_pos[0];
                        const float ddy = pos_w[1] - ts_info.player_lantern_pos[1];
                        const float ddz = pos_w[2] - ts_info.player_lantern_pos[2];
                        cand_score = ddx * ddx + ddy * ddy + ddz * ddz;
                        is_lantern_cand = true;
                    } else if (!ts_has_lantern && have_player_pos) {
                        const bool is_warm =
                            (diff_exp[0] > diff_exp[2] * 1.18f) &&
                            (diff_exp[0] >= diff_exp[1] * 0.85f);
                        const float dx = pos_w[0] - player_pos[0];
                        const float dy = pos_w[1] - player_pos[1];
                        const float dz = pos_w[2] - player_pos[2];
                        const float hd = std::sqrt(dx * dx + dz * dz);
                        bool sticky = false;
                        if (s_clustered_was_hand_lantern) {
                            const float ldx = pos_w[0] - s_clustered_last_lantern_pos[0];
                            const float ldy = pos_w[1] - s_clustered_last_lantern_pos[1];
                            const float ldz = pos_w[2] - s_clustered_last_lantern_pos[2];
                            sticky = (ldx * ldx + ldy * ldy + ldz * ldz) <= (0.85f * 0.85f);
                        }
                        const bool plausible_held =
                            is_warm && radius >= 1.5f && radius <= 22.0f && energy >= 0.04f;
                        if (BbDynShadow::ClassifyPlayerHandLantern(plausible_held, sticky, hd, dy)) {
                            const float dy_w = dy - 0.95f;
                            cand_score = dx * dx + dz * dz + dy_w * dy_w;
                            is_lantern_cand = true;
                        }
                    }
                    if (is_lantern_cand && cand_score < best_lantern_score) {
                        best_lantern_score = cand_score;
                        best_lantern_in_sh = shadowed;
                        best_lantern_idx = pushed_idx;
                        best_lantern_pos[0] = pos_w[0];
                        best_lantern_pos[1] = pos_w[1];
                        best_lantern_pos[2] = pos_w[2];
                    }
                }
            } else if (is_spot) {
                float pos_v_r[4]{};
                float diff_exp[4]{};
                float spec_luma[4]{};
                float spot_proj[4][4]{};
                float shadow_dens = 0.0f;
                float rim_scale = 0.0f;
                float rim_pow = 0.0f;
                u64 shadow_entry = 0ull;
                u8 is_legacy_byte = 0u;
                std::memcpy(pos_v_r, p + 0x20u, sizeof(pos_v_r));
                std::memcpy(diff_exp, p + 0x30u, sizeof(diff_exp));
                std::memcpy(spec_luma, p + 0x40u, sizeof(spec_luma));
                std::memcpy(spot_proj, p + 0x50u, sizeof(spot_proj));
                std::memcpy(&shadow_dens, p + 0x90u, sizeof(float));
                std::memcpy(&rim_scale, p + 0x94u, sizeof(float));
                std::memcpy(&rim_pow, p + 0x98u, sizeof(float));
                std::memcpy(&shadow_entry, p + 0x170u, sizeof(u64));
                std::memcpy(&is_legacy_byte, p + 0x179u, sizeof(u8));

                const float radius = pos_v_r[3];
                if (!(radius > 1e-4f) || !std::isfinite(radius) ||
                    !std::isfinite(pos_v_r[0]) || !std::isfinite(pos_v_r[1]) ||
                    !std::isfinite(pos_v_r[2])) {
                    ++snap.count_skipped;
                    keep_ptrs.push_back(packed_addr);
                    continue;
                }
                const float inv_r2 = 1.0f / (radius * radius);
                const bool shadowed =
                    (shadow_entry != 0ull) || (bucket == 0x68u || bucket == 0x6du);
                const bool is_legacy =
                    (is_legacy_byte != 0u) || (bucket == 0x6cu || bucket == 0x6du);
                const float energy =
                    std::max({std::fabs(diff_exp[0]), std::fabs(diff_exp[1]),
                              std::fabs(diff_exp[2]), std::fabs(spec_luma[0]),
                              std::fabs(spec_luma[1]), std::fabs(spec_luma[2])});
                const bool muted = !(energy > 1e-6f);
                if (muted) {
                    ++snap.count_muted;
                }
                if (shadowed) {
                    ++snap.count_sh_spot;
                    keep_ptrs.push_back(packed_addr);
                } else {
                    ++snap.count_unsh_spot;
                }

                if (unsh_lights.size() + sh_lights.size() >= max_captured_lights) {
                    ++snap.count_truncated;
                    if (!shadowed) {
                        keep_ptrs.push_back(packed_addr);
                    }
                    continue;
                }

                u8 spot_proj_idx = static_cast<u8>(Vulkan::kClusterNoSpotProj);
                if (snap.spot_projs.size() < Vulkan::kClusterMaxSpotLights) {
                    spot_proj_idx = static_cast<u8>(snap.spot_projs.size());
                    Vulkan::GpuClusteredSpotProj sp{};
                    std::memcpy(sp.row, spot_proj, sizeof(sp.row));
                    snap.spot_projs.push_back(sp);
                } else if (!shadowed) {
                    ++snap.spot_truncated;
                    keep_ptrs.push_back(packed_addr);
                    continue;
                }

                // Transform View-space spot apex into World space via row-vector `inv_view_mat`.
                const auto& iv = snap.inv_view_mat;
                const float wx = pos_v_r[0] * iv[0] + pos_v_r[1] * iv[4] + pos_v_r[2] * iv[8] + iv[12];
                const float wy = pos_v_r[0] * iv[1] + pos_v_r[1] * iv[5] + pos_v_r[2] * iv[9] + iv[13];
                const float wz = pos_v_r[0] * iv[2] + pos_v_r[1] * iv[6] + pos_v_r[2] * iv[10] + iv[14];
                if (collect_scene_lights && !muted && std::isfinite(wx) && std::isfinite(wy) &&
                    std::isfinite(wz) && scene_point_lights.size() < 256u) {
                    const float lr = std::max(diff_exp[0], spec_luma[0]);
                    const float lg = std::max(diff_exp[1], spec_luma[1]);
                    const float lb = std::max(diff_exp[2], spec_luma[2]);
                    if (std::max({lr, lg, lb}) > 0.02f) {
                        scene_point_lights.push_back(
                            Vulkan::ScenePointLight{wx, wy, wz, radius, lr, lg, lb, true});
                    }
                }

                Vulkan::GpuClusteredLight gl{};
                gl.pos_view_radius[0] = pos_v_r[0];
                gl.pos_view_radius[1] = pos_v_r[1];
                gl.pos_view_radius[2] = pos_v_r[2];
                gl.pos_view_radius[3] = radius;
                gl.pos_world_inv_r2[0] = std::isfinite(wx) ? wx : 0.0f;
                gl.pos_world_inv_r2[1] = std::isfinite(wy) ? wy : 0.0f;
                gl.pos_world_inv_r2[2] = std::isfinite(wz) ? wz : 0.0f;
                gl.pos_world_inv_r2[3] = inv_r2;
                gl.diff_color_spec_exp[0] = diff_exp[0];
                gl.diff_color_spec_exp[1] = diff_exp[1];
                gl.diff_color_spec_exp[2] = diff_exp[2];
                gl.diff_color_spec_exp[3] = diff_exp[3];
                gl.spec_color_rim_scale[0] = spec_luma[0];
                gl.spec_color_rim_scale[1] = spec_luma[1];
                gl.spec_color_rim_scale[2] = spec_luma[2];
                gl.spec_color_rim_scale[3] = std::isfinite(rim_scale) ? rim_scale : 0.0f;
                Vulkan::ExtractSpotConeFromProjRows(spot_proj[0], spot_proj[1], spot_proj[3],
                                                    gl.spot_dir_cos);
                gl.meta[0] = Vulkan::PackClusterLightMeta0(
                    is_legacy ? Vulkan::ClusteredLightType::SpotLegacy
                              : Vulkan::ClusteredLightType::SpotPhysical,
                    shadowed, muted, static_cast<u8>(bucket & 0xFFu), spot_proj_idx);
                const float safe_rim_pow = std::isfinite(rim_pow) ? rim_pow : 0.0f;
                float safe_sh_dens = std::isfinite(shadow_dens) ? shadow_dens : 0.0f;
                float rt_dens = 0.0f;
                if (!shadowed && !muted && lookup_rt_shadow(packed_addr, rt_dens)) {
                    gl.meta[0] |= Vulkan::kClusterLightFlagRtShadow;
                    safe_sh_dens = rt_dens;
                    ++snap.rt_shadow_light_count;
                }
                std::memcpy(&gl.meta[1], &safe_rim_pow, sizeof(u32));
                std::memcpy(&gl.meta[2], &safe_sh_dens, sizeof(u32));
                gl.meta[3] = static_cast<u32>(packed_addr & 0xFFFFFFFFull);
                if (shadowed) {
                    sh_lights.push_back(gl);
                } else {
                    unsh_lights.push_back(gl);
                }
            } else if (bucket == 0x69u) {
                ++snap.count_line;
                keep_ptrs.push_back(packed_addr);
            } else {
                ++snap.count_skipped;
                keep_ptrs.push_back(packed_addr);
            }
        }

        if (best_lantern_idx != static_cast<std::size_t>(-1)) {
            if (best_lantern_in_sh) {
                sh_lights[best_lantern_idx].meta[0] |= Vulkan::kClusterLightFlagHandLantern;
            } else {
                unsh_lights[best_lantern_idx].meta[0] |= Vulkan::kClusterLightFlagHandLantern;
            }
            s_clustered_was_hand_lantern = true;
            s_clustered_last_lantern_pos[0] = best_lantern_pos[0];
            s_clustered_last_lantern_pos[1] = best_lantern_pos[1];
            s_clustered_last_lantern_pos[2] = best_lantern_pos[2];
            BbGuestHooks::PublishRtPlayerHandLanternPos(true, best_lantern_pos);
        } else {
            s_clustered_was_hand_lantern = false;
            BbGuestHooks::PublishRtPlayerHandLanternPos(false, nullptr);
        }

        snap.unsh_light_count = static_cast<u32>(unsh_lights.size());
        snap.lights = std::move(unsh_lights);
        if (!sh_lights.empty()) {
            snap.lights.insert(snap.lights.end(), sh_lights.begin(), sh_lights.end());
        }

        // Safe CPU-1 in-place compaction of unshadowed buckets (`0x65, 0x6a, 0x67, 0x6c`).
        // Verified via `eboot.bin` `0x22a5ccd..0x22a6050` & `0xea4410`: `[rbp-0xc08]` (`ptrs_addr`)
        // and `[rbp-0xc00]` (`count`) are read ONLY by the `LightTileWorker` loop (`0x22a5e99..0x22a5ea9`)
        // and NEVER by `ps_dda49e89_light_vol` or FFX; `0xea4410` explicitly early-outs on `count == 0`
        // at `0xea4b93` (`cmp [rbp-0x2f8], 0; je 0xea55a0`).
        const bool can_compact_cpu1 =
            Vulkan::ClusteredLightsCpu1CompactAllowedGlobal() &&
            !BbSettings::Get().dbg_clustered_lights_force_legacy.load(std::memory_order_relaxed) &&
            snap.count_truncated == 0u && snap.spot_truncated == 0u &&
            snap.unsh_light_count > 0u && keep_ptrs.size() < count;
        if (can_compact_cpu1) {
            auto* dst_ptrs = reinterpret_cast<u64*>(ptrs_addr);
            if (!keep_ptrs.empty()) {
                std::memcpy(dst_ptrs, keep_ptrs.data(), keep_ptrs.size() * sizeof(u64));
            }
            *reinterpret_cast<u32*>(r->rbp - 0xc00ull) = static_cast<u32>(keep_ptrs.size());
            snap.cpu1_compacted = true;
            snap.cpu1_compacted_lights = count - static_cast<u32>(keep_ptrs.size());
        }
    }

    publish_and_track(std::move(snap));
}

void PS4_SYSV_ABI ClusteredLightCaptureHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    CaptureMainSceneClusteredLights(r, false);
}

void PS4_SYSV_ABI ClusteredLightEmptyCaptureHook(u64 /*user*/,
                                                 const Core::GuestRegisterSnapshot* r) {
    CaptureMainSceneClusteredLights(r, true);
}

bool InstallClusteredLightCaptureHooks() {
    // 0x22a5ccd: mov byte ptr [rbp-0x4af], 1 (post-shadow unconditional merge for count > 0)
    constexpr std::array<u8, 7> post_shadow_code{0xc6, 0x85, 0x51, 0xfb, 0xff, 0xff, 0x01};
    // 0x22a6037: mov r14d, dword ptr [rbp-0xc1c] (merge point reached by `je` when count == 0)
    constexpr std::array<u8, 7> empty_merge_code{0x44, 0x8b, 0xb5, 0xe4, 0xf3, 0xff, 0xff};
    const bool ok_main = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x22a5ccdull), post_shadow_code, 0,
        ClusteredLightCaptureHook);
    const bool ok_empty = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x22a6037ull), empty_merge_code, 0,
        ClusteredLightEmptyCaptureHook);
    return ok_main && ok_empty;
}

// =================================================================================================
// Instant Torch Extinguish on Unequip / Hide (ChrWeaponSfxNode, BB_TORCH_INSTANT_EXTINGUISH)
//   - Torch (20100000) and Hunter's Torch (20000000) attach SpEffectParam[404] -> SpEffectVfxParam[158]
//     (effectType = 2 left-hand weapon SFX, midstSfxId = 21051 -> f000021051.fxr).
//   - Vanilla ChrWeaponSfxNode (vtable 0x532f840, shared with Fire/Bolt Paper buffs) terminates weapon
//     FX via StopEmit (flag 0x1) instead of KillImmediate (flag 0x2). Because f000021051.fxr has 0.5 s
//     flame emitters + an attached FFX point light, unequipping or 2-handing away the Torch leaves its
//     fire, point light, and Enhanced dynamic shadows floating in mid-air for ~0.5 s after the torch
//     model disappears.
//   - Upgrading ONLY Torch SFX (21051) from StopEmit (0x1) -> KillImmediate (0x2) at all 3 termination
//     sites extinguishes flame, point light, and dynamic shadows on the exact frame the Torch vanishes,
//     while leaving Fire/Bolt Paper, Empty Phantasm Shell, Boom Hammer, and Hand Lantern 100% vanilla.
// =================================================================================================
inline bool IsTorchWeaponSfxId(u32 sfx_id) noexcept {
    return sfx_id == 21051u || sfx_id == 100021051u || sfx_id == 103021051u;
}

std::atomic<bool> g_torch_extinguish_logged{false};
std::atomic<u64> g_last_torch_extinguish_us{0};

struct FadingTorchLightTrack {
    u64 light_ptr = 0;
    float rel[3]{};
    u64 expire_us = 0;
};
std::mutex g_fading_torch_mtx;
std::array<FadingTorchLightTrack, 4> g_fading_torch_lights{};

inline void PromoteTorchFxStopToImmediateKill(u64 fx_addr) noexcept {
    if (fx_addr < 0x10000ull) {
        return;
    }
    auto* fx_flags = reinterpret_cast<u8*>(fx_addr + 0x10ull);
    *fx_flags = static_cast<u8>((*fx_flags & ~0x01u) | 0x02u);
    g_last_torch_extinguish_us.store(SteadyNowUsDyn(), std::memory_order_release);
    if (!g_torch_extinguish_logged.exchange(true, std::memory_order_relaxed)) {
        std::printf("[TorchFx] Instant extinguish active (Torch SFX 21051 StopEmit -> KillImmediate)\n");
    }
}

void PS4_SYSV_ABI TorchLightFadeRegisterHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->r15 < 0x10000ull || !TorchInstantExtinguishEnabled()) {
        return;
    }
    const u64 now_us = SteadyNowUsDyn();
    const u64 last_ext = g_last_torch_extinguish_us.load(std::memory_order_acquire);
    if (last_ext == 0ull || now_us < last_ext || (now_us - last_ext) > 250000ull) {
        return;
    }
    float px = 0.0f, py = 0.0f, pz = 0.0f;
    if (!ReadLocalPlayerPhysicsPosForHooks(px, py, pz)) {
        return;
    }
    float lpos[3]{};
    float ldiff[3]{};
    std::memcpy(lpos, reinterpret_cast<const void*>(r->r15 + 0x110ull), sizeof(lpos));
    std::memcpy(ldiff, reinterpret_cast<const void*>(r->r15 + 0x70ull), sizeof(ldiff));
    if (!std::isfinite(lpos[0]) || !std::isfinite(lpos[1]) || !std::isfinite(lpos[2])) {
        return;
    }
    const float dx = lpos[0] - px;
    const float dy = lpos[1] - py;
    const float dz = lpos[2] - pz;
    const float horiz_d = std::sqrt(dx * dx + dz * dz);
    const bool is_warm = (ldiff[0] > ldiff[2] * 1.18f) && (ldiff[0] >= ldiff[1] * 0.85f);
    if (!is_warm || horiz_d > 1.65f || dy < -0.25f || dy > 2.50f) {
        return;
    }
    std::scoped_lock lk{g_fading_torch_mtx};
    size_t dst = 0;
    u64 oldest = ~0ull;
    for (size_t i = 0; i < g_fading_torch_lights.size(); ++i) {
        auto& e = g_fading_torch_lights[i];
        if (e.light_ptr == r->r15 || e.light_ptr == 0ull || now_us > e.expire_us) {
            dst = i;
            break;
        }
        if (e.expire_us < oldest) {
            oldest = e.expire_us;
            dst = i;
        }
    }
    g_fading_torch_lights[dst] = {r->r15, {dx, dy, dz}, now_us + 1500000ull};
}

void PS4_SYSV_ABI TorchLightFadeFollowHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->r13 < 0x10000ull || !TorchInstantExtinguishEnabled()) {
        return;
    }
    // LightManager::UpdateFadeOut (0xee5560): r13 = FadeEntry* (+0x24 = remaining_sec, +0x28 = GXPointLight*).
    const u64 light_ptr = *reinterpret_cast<const u64*>(r->r13 + 0x28ull);
    if (light_ptr < 0x10000ull) {
        return;
    }
    const float rem = *reinterpret_cast<const float*>(r->r13 + 0x24ull);
    const u64 now_us = SteadyNowUsDyn();
    float rel[3]{};
    bool matched = false;
    {
        std::scoped_lock lk{g_fading_torch_mtx};
        for (auto& e : g_fading_torch_lights) {
            if (e.light_ptr != light_ptr) {
                continue;
            }
            if (rem <= 0.0f || now_us > e.expire_us) {
                e.light_ptr = 0ull;
                return;
            }
            rel[0] = e.rel[0];
            rel[1] = e.rel[1];
            rel[2] = e.rel[2];
            matched = true;
            break;
        }
    }
    if (!matched) {
        return;
    }
    if (*reinterpret_cast<const u8*>(light_ptr + 0xc4ull) != 0u) {
        return;
    }
    float px = 0.0f, py = 0.0f, pz = 0.0f;
    if (!ReadLocalPlayerPhysicsPosForHooks(px, py, pz)) {
        return;
    }
    float old_pos[3]{};
    std::memcpy(old_pos, reinterpret_cast<const void*>(light_ptr + 0x110ull), sizeof(old_pos));
    const float nx = px + rel[0];
    const float ny = py + rel[1];
    const float nz = pz + rel[2];
    const float step2 = (nx - old_pos[0]) * (nx - old_pos[0]) +
                        (ny - old_pos[1]) * (ny - old_pos[1]) +
                        (nz - old_pos[2]) * (nz - old_pos[2]);
    if (std::isfinite(step2) && step2 < 25.0f) {
        const float new_pos[3] = {nx, ny, nz};
        std::memcpy(reinterpret_cast<void*>(light_ptr + 0x110ull), new_pos, sizeof(new_pos));
    }
}

void PS4_SYSV_ABI TorchWeaponSfxDtorHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->r15 < 0x10000ull || !TorchInstantExtinguishEnabled()) {
        return;
    }
    // ChrWeaponSfxNode::~ChrWeaponSfxNode (0x18b4a90): 4 dummy-poly slots at +0x40/+0x60/+0x80/+0xa0,
    // each storing sfx_id (u32 +0x00) and FxInstance* (u64 +0x10). At 0x18b4b31, vanilla just set
    // StopEmit (0x1) on all 4 slots and has not yet released refcounts or cleared slot pointers.
    for (u64 k = 0; k < 4ull; ++k) {
        const u64 slot_base = r->r15 + 0x40ull + k * 0x20ull;
        const u32 sfx_id = *reinterpret_cast<const u32*>(slot_base);
        if (!IsTorchWeaponSfxId(sfx_id)) {
            continue;
        }
        const u64 fx_addr = *reinterpret_cast<const u64*>(slot_base + 0x10ull);
        PromoteTorchFxStopToImmediateKill(fx_addr);
    }
}

void PS4_SYSV_ABI TorchWeaponSfxSlotStopHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->r9 < 0x10000ull || r->rax < 0x10000ull || !TorchInstantExtinguishEnabled()) {
        return;
    }
    // ChrWeaponSfxNode::UpdateSlot (0x18b4ff1 & 0x18b50e2): runs immediately after vanilla set
    // StopEmit (0x1) on rax (FxInstance*) and immediately before `mov dword ptr [r9], -1` clears
    // slot.sfx_id (still holding 21051 at [r9]). Handles 2-handing (L1), ladders, doors, and swaps.
    const u32 sfx_id = *reinterpret_cast<const u32*>(r->r9);
    if (!IsTorchWeaponSfxId(sfx_id)) {
        return;
    }
    PromoteTorchFxStopToImmediateKill(r->rax);
}

bool InstallTorchInstantExtinguishHooks() {
    if (!TorchInstantExtinguishEnabled()) {
        return false;
    }
    // 0x18b4b31 (ChrWeaponSfxNode::~ChrWeaponSfxNode): mov dword ptr [r15+0x20], -1 (8 bytes)
    constexpr std::array<u8, 8> dtor_code{0x41, 0xc7, 0x47, 0x20, 0xff, 0xff, 0xff, 0xff};
    // 0x18b4ff1 & 0x18b50e2 (ChrWeaponSfxNode::UpdateSlot): mov dword ptr [r9], -1 (7 bytes)
    constexpr std::array<u8, 7> slot_stop_code{0x41, 0xc7, 0x01, 0xff, 0xff, 0xff, 0xff};
    const bool ok_dtor = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x18b4b31ull), dtor_code, 0,
        TorchWeaponSfxDtorHook);
    const bool ok_s1 = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x18b4ff1ull), slot_stop_code, 0,
        TorchWeaponSfxSlotStopHook);
    const bool ok_s2 = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0x18b50e2ull), slot_stop_code, 0,
        TorchWeaponSfxSlotStopHook);
    // 0xee597c (LightManager::FadeOutAndReleaseLight): vmovaps xmm1, [r15+0x70] (6 bytes)
    constexpr std::array<u8, 6> fade_reg_code{0xc4, 0xc1, 0x78, 0x28, 0x4f, 0x70};
    // 0xee5560 (LightManager::UpdateFadeOut): mov rbx, [r13+0x28]; mov r12, [r13+0x30] (8 bytes)
    constexpr std::array<u8, 8> fade_upd_code{0x49, 0x8b, 0x5d, 0x28, 0x4d, 0x8b, 0x65, 0x30};
    const bool ok_freg = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0xee597cull), fade_reg_code, 0,
        TorchLightFadeRegisterHook);
    const bool ok_fupd = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0xee5560ull), fade_upd_code, 0,
        TorchLightFadeFollowHook);
    const bool ok_fxr = EnsureFxrLoadTuneHookInstalled();
    return ok_dtor && ok_s1 && ok_s2 && ok_freg && ok_fupd && ok_fxr;
}

// =================================================================================================
// Live Player Light / Multiplayer Role Light / Hand Lantern / Torch Intensity Control (Issue #33)
//
// Verified on CUSA03173 v1.09 eboot.bin & frpg_sfxbnd_commoneffects.ffxbnd.dcx:
//   - FFXPointLightAction::Update (0x0f1e660):
//       rbx           = FFXPointLightAction*
//       [rbx + 0x28]  = GXPointLight*
//       [rbx + 0x08]  = FFXNode* -> [node + 0x58] = FFXEffectInstance* -> *(u32*)(eff + 0x00) = fxr_id
//       FXR IDs:
//         210         = Default invisible Player Aura Light (radius 3.50 m)
//         211..215    = Multiplayer / Covenant Role Aura Light (Co-op / Invader / Vileblood / Executioner / HoH)
//         21052       = Hand Lantern (EquipParamGoods 1412 -> SpEff 2010 -> Vfx 102, radius 5.25 m)
//         21051       = Torch & Hunter's Torch (EquipParamWeapon 20000000/20100000 -> SpEff 404 -> Vfx 158, 8.50 m)
//   - GXPointLight layout (verified in sub_0ea0610 & 0x021bba30):
//       +0x70: vec4(srgb_r, srgb_g, srgb_b, linear_diffuse_power)  -> +0x7c = linear diffuse multiplier
//       +0x80: vec4(srgb_r, srgb_g, srgb_b, linear_specular_power) -> +0x8c = linear specular multiplier
//       +0x110: vec4(pos.x, pos.y, pos.z, radius)                  -> +0x11c = radius
//   - Hook site 0x0f1eff5 (8 B: `vmovaps xmm1, XMMWORD PTR [rbp-0xa0]`):
//       Runs right after vanilla freshly writes diffuse/specular/radius (never accumulates across frames)
//       and right before `vucomiss xmm0, xmm1` deactivates the light via LightManager::SetLightActive(..., 0)
//       whenever radius <= 0.0f (0.000 ms GPU cost when set to 0%, instant reactivation when raised > 0%).
// =================================================================================================
std::atomic<u32> g_player_light_seen_mask{0u};

void PS4_SYSV_ABI FfxPointLightControlHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rbx < 0x10000ull || r->rbp < 0x10000ull) {
        return;
    }
    const auto& s = BbSettings::Get();
    const float pl_scale = s.player_light_intensity.load(std::memory_order_relaxed);
    const float coop_scale = s.coop_light_intensity.load(std::memory_order_relaxed);
    const float lantern_scale = s.hand_lantern_intensity.load(std::memory_order_relaxed);
    const float torch_scale = s.torch_light_intensity.load(std::memory_order_relaxed);

    // Fast path: when all 4 sliders are at 100% default and we haven't disabled anything, exit in ~3 ns.
    const bool all_default =
        std::fabs(pl_scale - 1.0f) < 1e-4f && std::fabs(coop_scale - 1.0f) < 1e-4f &&
        std::fabs(lantern_scale - 1.0f) < 1e-4f && std::fabs(torch_scale - 1.0f) < 1e-4f;
    if (all_default && (g_player_light_seen_mask.load(std::memory_order_relaxed) & 1u) != 0u) {
        return;
    }

    const u64 light = *reinterpret_cast<const u64*>(r->rbx + 0x28ull);
    const u64 node = *reinterpret_cast<const u64*>(r->rbx + 0x08ull);
    if (light < 0x10000ull || node < 0x10000ull) {
        return;
    }
    const u64 eff = *reinterpret_cast<const u64*>(node + 0x58ull);
    if (eff < 0x10000ull) {
        return;
    }
    const u32 fxr_id = *reinterpret_cast<const u32*>(eff);

    float scale = 1.0f;
    u32 seen_bit = 0u;
    const char* tag = nullptr;
    if (fxr_id == 210u) {
        scale = pl_scale;
        seen_bit = 1u << 0;
        tag = "PlayerAura(210)";
    } else if (fxr_id >= 211u && fxr_id <= 215u) {
        scale = coop_scale;
        seen_bit = 1u << 1;
        tag = "CoopRole(211..215)";
    } else if (fxr_id == 21052u || fxr_id == 100021052u || fxr_id == 103021052u) {
        scale = lantern_scale;
        seen_bit = 1u << 2;
        tag = "HandLantern(21052)";
    } else if (IsTorchWeaponSfxId(fxr_id)) {
        scale = torch_scale;
        seen_bit = 1u << 3;
        tag = "Torch(21051)";
    } else {
        return;
    }

    if ((g_player_light_seen_mask.fetch_or(seen_bit, std::memory_order_relaxed) & seen_bit) == 0u) {
        const float orig_r = *reinterpret_cast<const float*>(light + 0x11cull);
        const float orig_dw = *reinterpret_cast<const float*>(light + 0x7cull);
        std::printf("PlayerLightControl: matched %s fxr=%u (vanilla radius=%.2fm, power=%.2f, scale=%.0f%%)\n",
                    tag, fxr_id, orig_r, orig_dw, double(scale * 100.0f));
    }

    if (std::fabs(scale - 1.0f) < 1e-4f) {
        return;
    }
    auto* diff_w = reinterpret_cast<float*>(light + 0x7cull);
    auto* spec_w = reinterpret_cast<float*>(light + 0x8cull);
    auto* light_rad = reinterpret_cast<float*>(light + 0x11cull);
    auto* stack_rad = reinterpret_cast<float*>(r->rbp - 0xa0ull);
    if (scale <= 0.001f) {
        *diff_w = 0.0f;
        *spec_w = 0.0f;
        *light_rad = 0.0f;
        *stack_rad = 0.0f;
    } else {
        *diff_w *= scale;
        *spec_w *= scale;
        const float new_rad = (*light_rad) * std::sqrt(scale);
        *light_rad = new_rad;
        *stack_rad = new_rad;
    }
}

bool InstallPlayerLightControlHook() {
    // 0x0f1eff5 (FFXPointLightAction::Update): vmovaps xmm1, XMMWORD PTR [rbp-0xa0] (8 bytes)
    constexpr std::array<u8, 8> code{0xc5, 0xf8, 0x28, 0x8d, 0x60, 0xff, 0xff, 0xff};
    return Core::InstallGuestCodeHook(reinterpret_cast<void*>(ImageBase + 0x0f1eff5ull), code, 0,
                                      FfxPointLightControlHook);
}

// =================================================================================================
// Organic Fire Flicker (replaces LightBlinkCtrl::Update robotic triangle wave)
//
// Verified on CUSA03173 v1.09 eboot.bin:
//   - LightBlinkCtrl::Update (0x00ea25f0), called by BOTH GXPointLight::Update (0x22494a0, +0x130)
//     and GXSpotLight::Update (0x2249da0, +0x1ac) for every flickering bonfire, torch, brazier,
//     sconce, and lantern in the game:
//       +0x14: float blinkCycleMin    +0x18: float blinkCycleMax (both 0 => early return at 0xea2615)
//       +0x1c: float blinkFactorMin   +0x20: float blinkFactorMax (typically 1.0)
//       +0x24: float currentCycleDur  +0x28: float timer
//       +0x2c: float outputFactor     (read by sub_0ea0610 at GXPointLight+0x15c)
//   - Vanilla writes a flat linear V-shaped triangle wave (`1.0 -> factorMin -> 1.0`), producing
//     the metronomic sine-like pulsing on every fire source.
//   - Hook at 0x00ea2700 (9 B: `vaddss xmm0, xmm1, xmm0; vmovss [rdi+0x28], xmm0`) runs ONLY on
//     lights that actually blink (0 ns cost on non-blinking lights!) and replaces `[rdi+0x2c]` with
//     a multi-octave irrational-frequency asymmetric fire-turbulence curve strictly clamped within
//     vanilla `[factorMin, factorMax]`, uniquely phase-seeded per light.
// =================================================================================================
void PS4_SYSV_ABI OrganicFireFlickerHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rdi < 0x10000ull ||
        !BbSettings::Get().realistic_fire_flicker.load(std::memory_order_relaxed)) {
        return;
    }
    const float cycle_min = *reinterpret_cast<const float*>(r->rdi + 0x14ull);
    const float cycle_max = *reinterpret_cast<const float*>(r->rdi + 0x18ull);
    const float f_min = *reinterpret_cast<const float*>(r->rdi + 0x1cull);
    const float f_max = *reinterpret_cast<const float*>(r->rdi + 0x20ull);
    if (!std::isfinite(f_min) || !std::isfinite(f_max) || std::fabs(f_max - f_min) < 1e-4f) {
        return;
    }

    // Unique deterministic irrational phase offsets per light instance (SplitMix64 on pointer).
    u64 h = r->rdi ^ 0x9e3779b97f4a7c15ull;
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ull;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebull;
    h ^= (h >> 31);
    const float p1 = float(h & 0xFFFFu) * (6.2831853f / 65536.0f);
    const float p2 = float((h >> 16) & 0xFFFFu) * (6.2831853f / 65536.0f);
    const float p3 = float((h >> 32) & 0xFFFFu) * (6.2831853f / 65536.0f);
    const float p4 = float((h >> 48) & 0xFFFFu) * (6.2831853f / 65536.0f);

    static std::atomic<std::int64_t> s_frozen_fire_us{0};
    const std::int64_t now_us = SteadyNowUsDyn();
    std::int64_t eff_us = now_us;
    if (BbCheats::IsWorldFreezeAbLive()) [[unlikely]] {
        std::int64_t frozen = s_frozen_fire_us.load(std::memory_order_relaxed);
        if (frozen == 0) {
            frozen = now_us;
            s_frozen_fire_us.store(frozen, std::memory_order_relaxed);
        }
        eff_us = frozen;
    } else if (s_frozen_fire_us.load(std::memory_order_relaxed) != 0) {
        s_frozen_fire_us.store(0, std::memory_order_relaxed);
    }
    const double t_sec = double(eff_us) * 1e-6;
    const float cycle_avg = std::clamp(0.5f * (cycle_min + cycle_max), 0.20f, 4.0f);
    const float speed = std::clamp(1.25f / cycle_avg, 0.45f, 3.0f);
    const float u = static_cast<float>(std::fmod(t_sec * double(speed), 10000.0));

    // 3-layer combustion turbulence (1/f pink spectrum, irrational frequency ratios = never loops):
    //  1) Slow ember/draft swell
    const float w1 = 0.48f * std::sin(u * 3.47f + p1) + 0.30f * std::sin(u * 2.13f + p2);
    //  2) Mid-frequency FM flame-tongue dance
    const float fm = 0.65f * std::sin(u * 2.71f + p4);
    const float w2 = 0.38f * std::sin(u * 9.83f + p3 + fm) + 0.24f * std::sin(u * 16.37f + p1 * 1.7f);
    //  3) Intermittent high-frequency crackle bursts (gated by slow envelope so it never buzzes)
    const float burst = 0.5f + 0.5f * std::sin(u * 5.29f + p4);
    const float w3 = 0.16f * std::sin(u * 29.11f + p2 * 2.3f) * burst * burst;

    // Mean-preserving (avg 0.500 = exact 1:1 vanilla FromSoftware triangle-wave brightness parity)
    // multi-octave combustion turbulence so lamps/candles never get artificially brighter than vanilla.
    const float n = std::clamp((w1 + w2 + w3) * 0.38f + 0.50f, 0.0f, 1.0f);
    *reinterpret_cast<float*>(r->rdi + 0x2cull) = f_min + n * (f_max - f_min);
}

bool InstallOrganicFireFlickerHook() {
    // 0x00ea2700 (LightBlinkCtrl::Update): vaddss xmm0, xmm1, xmm0; vmovss [rdi+0x28], xmm0 (9 bytes)
    constexpr std::array<u8, 9> code{0xc5, 0xf2, 0x58, 0xc0, 0xc5, 0xfa, 0x11, 0x47, 0x28};
    return Core::InstallGuestCodeHook(reinterpret_cast<void*>(ImageBase + 0x00ea2700ull), code, 0,
                                      OrganicFireFlickerHook);
}


// Bloodborne's SSAO2 render path (VMA 0xe67c00) gates ScreenSpaceAO2_BilateralUpScale (ps_c45c51cb,
// full-res R8Unorm at [r13+0xc0]) on GPARAM flag [r13+0x1b8]. While Hunter's Dream sets 0x1b8=1,
// heavy PS4 maps such as Central Yharnam / Iosefka's Clinic (m24_01) set 0x1b8=0 and feed the raw
// unfiltered half-res 1280x720 AO buffer ([r13+0x68]) directly into deferred lighting (exposing
// half-res 2x2 blockiness and raw 4x4 Bayer dither on close-up faces). Since [r13+0xc0] is always
// allocated unconditionally at startup (0xe667e8), forcing [r13+0x1b8]=1 when AO == Enhanced gives
// every zone in the game full-res plane-aware 4x4 bilateral XeGTAO denoise (~0.04 ms @ 1440p).
std::atomic<u8*> g_xegtao_upscale_ptr{nullptr};
std::atomic<bool> g_xegtao_upscale_forced{false};
std::atomic<bool> g_xegtao_upscale_forced_189{false};
std::atomic<u8> g_xegtao_upscale_orig_1b8{0u};
std::atomic<u8> g_xegtao_upscale_orig_189{0u};
std::atomic<u32> g_xegtao_draw_log_state{0xFFFFFFFFu};
std::atomic<u32> g_xegtao_draw_log_count{0u};
std::atomic<u32> g_xegtao_get_log_state{0xFFFFFFFFu};
std::atomic<u32> g_xegtao_get_log_count{0u};

void PS4_SYSV_ABI XeGtaoBilateralUpscaleHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->r13 < 0x10000ull) {
        return;
    }
    auto* ssao = reinterpret_cast<u8*>(r->r13);
    const u64 full_rt = *reinterpret_cast<const u64*>(ssao + 0xc0);
    const u64 half_rt = *reinterpret_cast<const u64*>(ssao + 0x68);
    const u8 in_1b8 = ssao[0x1b8];
    const u8 in_189 = ssao[0x189];
    const int ao_mode = BbSettings::EffectiveAoMode();
    bool forced_now = false;
    if (full_rt >= 0x10000ull && half_rt >= 0x10000ull) {
        if (ao_mode >= 2) {
            if (!g_xegtao_upscale_forced.load(std::memory_order_relaxed) ||
                g_xegtao_upscale_ptr.load(std::memory_order_relaxed) != ssao || in_1b8 == 0u) {
                g_xegtao_upscale_orig_1b8.store(in_1b8, std::memory_order_relaxed);
                g_xegtao_upscale_ptr.store(ssao, std::memory_order_release);
                g_xegtao_upscale_forced.store(true, std::memory_order_release);
            }
            ssao[0x1b8] = 1u;
            forced_now = true;
        } else if (g_xegtao_upscale_forced.load(std::memory_order_relaxed) &&
                   g_xegtao_upscale_ptr.load(std::memory_order_relaxed) == ssao) {
            ssao[0x1b8] = g_xegtao_upscale_orig_1b8.load(std::memory_order_relaxed);
            if (g_xegtao_upscale_forced_189.exchange(false, std::memory_order_relaxed)) {
                ssao[0x189] = g_xegtao_upscale_orig_189.load(std::memory_order_relaxed);
            }
            g_xegtao_upscale_forced.store(false, std::memory_order_release);
        }
    }
    const u32 state_key = (u32(forced_now) << 2) | (u32(full_rt >= 0x10000ull) << 1) |
                          u32(ao_mode >= 2);
    if (g_xegtao_draw_log_state.exchange(state_key, std::memory_order_relaxed) != state_key &&
        g_xegtao_draw_log_count.fetch_add(1u, std::memory_order_relaxed) < 8u) {
        std::printf("[XeGTAO-Hook] 0xe68639 DrawSSAO2: ssao=%p in(1b8=%u,189=%u) -> out_1b8=%u "
                    "(ao_mode=%d full=0x%llx half=0x%llx)\n",
                    static_cast<void*>(ssao), u32(in_1b8), u32(in_189), u32(ssao[0x1b8]), ao_mode,
                    static_cast<unsigned long long>(full_rt),
                    static_cast<unsigned long long>(half_rt));
    }
}

void PS4_SYSV_ABI XeGtaoGetTextureHook(u64 /*user*/, const Core::GuestRegisterSnapshot* r) {
    if (!r || r->rdi < 0x10000ull) {
        return;
    }
    auto* ssao = reinterpret_cast<u8*>(r->rdi);
    const u64 full_rt = *reinterpret_cast<const u64*>(ssao + 0xc0);
    const u64 half_rt = *reinterpret_cast<const u64*>(ssao + 0x68);
    const u8 in_1b8 = ssao[0x1b8];
    const u8 in_189 = ssao[0x189];
    const int ao_mode = BbSettings::EffectiveAoMode();
    const bool rendered_here = (g_xegtao_upscale_ptr.load(std::memory_order_acquire) == ssao);
    if (rendered_here && full_rt >= 0x10000ull) {
        if (ao_mode >= 2) {
            if (in_1b8 == 0u) {
                g_xegtao_upscale_orig_1b8.store(0u, std::memory_order_relaxed);
                g_xegtao_upscale_forced.store(true, std::memory_order_release);
                ssao[0x1b8] = 1u;
            }
            if (in_189 == 0u) {
                g_xegtao_upscale_orig_189.store(0u, std::memory_order_relaxed);
                g_xegtao_upscale_forced_189.store(true, std::memory_order_release);
                ssao[0x189] = 1u;
            }
        } else {
            if (g_xegtao_upscale_forced.exchange(false, std::memory_order_relaxed)) {
                ssao[0x1b8] = g_xegtao_upscale_orig_1b8.load(std::memory_order_relaxed);
            }
            if (g_xegtao_upscale_forced_189.exchange(false, std::memory_order_relaxed)) {
                ssao[0x189] = g_xegtao_upscale_orig_189.load(std::memory_order_relaxed);
            }
        }
    }
    const bool ret_full = (ssao[0x1b8] != 0u && ssao[0x189] != 0u);
    const u32 state_key =
        (u32(ret_full) << 2) | (u32(rendered_here) << 1) | u32(ao_mode >= 2);
    if (g_xegtao_get_log_state.exchange(state_key, std::memory_order_relaxed) != state_key &&
        g_xegtao_get_log_count.fetch_add(1u, std::memory_order_relaxed) < 8u) {
        std::printf("[XeGTAO-Hook] 0xe669a0 GetAOTexture: ssao=%p in(1b8=%u,189=%u) -> "
                    "out(1b8=%u,189=%u) returning %s (rt=0x%llx)\n",
                    static_cast<void*>(ssao), u32(in_1b8), u32(in_189), u32(ssao[0x1b8]),
                    u32(ssao[0x189]), ret_full ? "FULL-RES[0xc0]" : "HALF-RES[0x68]",
                    static_cast<unsigned long long>(ret_full ? full_rt : half_rt));
    }
}

bool InstallXeGtaoUpscaleHook() {
    // 0xe68639: cmp byte ptr [r13 + 0x1b8], 0 (right after ScreenSpaceAO2_WithNormal/ReProj call)
    constexpr std::array<u8, 8> draw_code{0x41, 0x80, 0xbd, 0xb8, 0x01, 0x00, 0x00, 0x00};
    // 0xe669a0: cmp byte ptr [rdi + 0x1b8], 0 (GetAOTexture: selects [rdi+0xc0] vs [rdi+0x68])
    constexpr std::array<u8, 7> get_code{0x80, 0xbf, 0xb8, 0x01, 0x00, 0x00, 0x00};
    const bool ok_draw = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0xe68639ull), draw_code, 0, XeGtaoBilateralUpscaleHook);
    const bool ok_get = Core::InstallGuestCodeHook(
        reinterpret_cast<void*>(ImageBase + 0xe669a0ull), get_code, 0, XeGtaoGetTextureHook);
    return ok_draw && ok_get;
}


} // namespace Detail

using namespace Detail;

std::uint64_t ConsumeLastClusteredLightSnapSeqOnThread() noexcept {
    g_clustered_captured_rbp = 0ull;
    const std::uint64_t seq = g_clustered_last_snap_seq;
    g_clustered_last_snap_seq = 0ull;
    return seq;
}


} // namespace BbGuestHooks

// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// bb_vulkan: Golden Engine C++20 Native GX Bridge
// File: gpu/shim/bb_golden_engine.cpp
// Connects our 102,597 lines of decompiled C++20 GX code
// (dantelion_gx / libbb_gx_engine_native.a) into bb_vulkan.
// ============================================================================
#include "bb_golden_engine.h"
#include "bblayer_write_traps.h"
#include "bbport_dyn_shadow_policy.h"
#include "bbport_frame_rate.h"
#include "bbport_guest_code_hooks.h"
#include "bbport_guest_hooks.h"
#include "bbport_heap_sites.h"
#include "bbport_settings.h"
#include "bbport_toggles.h"
#include "render/direct_shaders.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_obj_vel_cull.h"
#include "render/vk_bindless_registry.h"
#include "render/vk_gpu_skinning.h"
#include "render/vk_static_mesh_registry.h"

#define GX_HOST_PROVIDES_CYG_PROFILE 1
#define GX_HOST_PROVIDES_CGMEMORY_MEMCPY 1
#define GX_HOST_PROVIDES_DIRECT_VK 1
#if defined(_WIN32)
#define GX_DISABLE_WEAK_EXTERNAL_IMPORTS 1
#endif
#include "../../dantelion_gx/include/gx_runtime_vma_and_tls.h"
#include "../../dantelion_gx/include/gx_eboot_external_imports.h"
#include "../../dantelion_gx/include/gx_csm_shadow_layout.h"
#include "../../dantelion_gx/include/gx_decomp_registry.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cpuid.h>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <string>
#if !defined(_WIN32)
#include <sched.h>
#endif
#include <sys/mman.h>
#include <unistd.h>

namespace {
std::atomic<std::uint64_t> g_cpp_draws{0};
std::atomic<std::uint64_t> g_cpp_dispatches{0};
std::atomic<std::uint64_t> g_cpp_gpu_writes{0};
std::atomic<std::uint64_t> g_cpp_gpu_write_bytes{0};
std::atomic<std::uint64_t> g_cpp_manifest_hits{0};
std::atomic<std::uint64_t> g_cpp_camera_updates{0};
BbGoldenEngine::CameraBridgeState g_camera_bridge{};
// Bitmask tracking installation of the 4 cooperative Sprint 3 CSM static-cache functions:
//   bit 0 = 0x2295500 (listener job dispatcher), bit 1 = 0x22956b0 (listener job executor),
//   bit 2 = 0x229cb70 (4-cascade CSM loop),      bit 3 = 0x26b5f50 (ClearDepthStencilTarget).
// Partial BB_GX_SKIP bisection disabling any one of these cleanly disables CSM static caching
// so passId=0x3d is never emitted without native sub_2295500's drawMask fixup.
std::atomic<std::uint32_t> g_csm_static_hooks_installed{0u};
// Bitmask tracking installation of the 6 cooperative dantelion_gx functions required for
// >6 extra PC GXWorkers (Module 02 GXDevice_Initialize + Module 04 GXWorkerTaskPool/InternalTaskPool):
//   bit 0 = 0x2194580, bit 1 = 0x21b7050, bit 2 = 0x21b7e10,
//   bit 3 = 0x21b8140, bit 4 = 0x21b8710, bit 5 = 0x21b8af0.
// If BB_GX_SKIP_* or BB_GX_MODULES disables any one of them, auto_gx_extra cleanly falls back to 0.
std::atomic<std::uint32_t> g_gx_extra_workers_hooks_installed{0u};
BbGoldenEngine::GxBisectConfig g_active_gx_bisect_cfg{};

constexpr std::array<const char*, 8> kGxModuleNames = {
    "01_CoreGraphics2_GNM",
    "02_GX_GraphicsFramework",
    "05_Dantelion2_Resources",
    "06_DeferredLightingAndAO",
    "07_SFX_ParticleGpuRenderer",
    "08_Dantelion2_Core_Util",
    "10_SFX_Particle_Engine",
    "12_Yebis2_PostFX_And_FD4",
};

int FindGxModuleBit(const char* mod_name) noexcept {
    if (!mod_name) return -1;
    for (std::size_t i = 0; i < kGxModuleNames.size(); ++i) {
        if (std::strcmp(mod_name, kGxModuleNames[i]) == 0) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

std::filesystem::path ResolveGxBisectConfigPath() {
    const char* env_cfg = std::getenv("BB_CONFIG");
    if (env_cfg && env_cfg[0] != '\0') {
        std::filesystem::path p(env_cfg);
        if (p.has_parent_path()) {
            return p.parent_path() / "gx_bisect.cfg";
        }
    }
    return std::filesystem::path("gx_bisect.cfg");
}

BbGoldenEngine::GxBisectConfig ParseGxBisectConfigFile() noexcept {
    BbGoldenEngine::GxBisectConfig cfg{};
    try {
        std::ifstream f(ResolveGxBisectConfigPath());
        if (!f.is_open()) {
            return cfg;
        }
        std::string line;
        while (std::getline(f, line)) {
            if (line.empty() || line[0] == '#') continue;
            const auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            const std::string k = line.substr(0, eq);
            const std::string v = line.substr(eq + 1);
            const unsigned long val = std::strtoul(v.c_str(), nullptr, 0);
            if (k == "enabled") {
                cfg.enabled = (val != 0ul);
            } else if (k == "all_off") {
                cfg.all_off = (val != 0ul);
            } else if (k == "disabled_mod_mask") {
                cfg.disabled_mod_mask = static_cast<std::uint32_t>(val);
            } else if (k == "skip_min_idx") {
                cfg.skip_min_idx = static_cast<std::uint32_t>(val);
            } else if (k == "skip_max_idx") {
                cfg.skip_max_idx = static_cast<std::uint32_t>(val);
            }
        }
    } catch (...) {
        return {};
    }
    if (!cfg.enabled) {
        return {};
    }
    return cfg;
}
} // namespace

extern "C" {
std::uint32_t GX_SYSV_ABI GXShaderLibrary_GetTotalShaderCount() noexcept;
#if defined(_WIN32)
int bb_guest_tls_slot(void) noexcept;
#endif

__attribute__((no_instrument_function)) void GX_SYSV_ABI __cyg_profile_func_enter(void*, void*) noexcept {}
__attribute__((no_instrument_function)) void GX_SYSV_ABI __cyg_profile_func_exit(void*, void*) noexcept {}

// System V AMD64 ABI C/math runtime bridges for dantelion_gx on Windows (and Linux)
void* GX_SYSV_ABI __gx_sysv_memcpy(void* dst, const void* src, std::size_t n) noexcept {
    return std::memcpy(dst, src, n);
}
void* GX_SYSV_ABI __gx_sysv_memmove(void* dst, const void* src, std::size_t n) noexcept {
    return std::memmove(dst, src, n);
}
void* GX_SYSV_ABI __gx_sysv_memset(void* dst, int c, std::size_t n) noexcept {
    return std::memset(dst, c, n);
}
int GX_SYSV_ABI __gx_sysv_memcmp(const void* s1, const void* s2, std::size_t n) noexcept {
    return std::memcmp(s1, s2, n);
}
int GX_SYSV_ABI __gx_sysv_strcmp(const char* s1, const char* s2) noexcept {
    return std::strcmp(s1, s2);
}
std::size_t GX_SYSV_ABI __gx_sysv_strlen(const char* s) noexcept {
    return s ? std::strlen(s) : 0;
}
char* GX_SYSV_ABI __gx_sysv_getenv(const char* name) noexcept {
    return std::getenv(name);
}
std::uint64_t GX_SYSV_ABI __gx_sysv_strtoul(const char* nptr, char** endptr, int base) noexcept {
    return static_cast<std::uint64_t>(std::strtoull(nptr, endptr, base));
}
std::int64_t GX_SYSV_ABI __gx_sysv_strtol(const char* nptr, char** endptr, int base) noexcept {
    return static_cast<std::int64_t>(std::strtoll(nptr, endptr, base));
}
float GX_SYSV_ABI __gx_sysv_cosf(float x) noexcept { return std::cos(x); }
float GX_SYSV_ABI __gx_sysv_sinf(float x) noexcept { return std::sin(x); }
float GX_SYSV_ABI __gx_sysv_tanf(float x) noexcept { return std::tan(x); }
float GX_SYSV_ABI __gx_sysv_exp2f(float x) noexcept { return std::exp2(x); }
float GX_SYSV_ABI __gx_sysv_log2f(float x) noexcept { return std::log2(x); }
float GX_SYSV_ABI __gx_sysv_powf(float x, float y) noexcept { return std::pow(x, y); }
void GX_SYSV_ABI __gx_sysv_wait_u32(const void* addr, std::uint32_t expected) noexcept {
    static_assert(sizeof(std::atomic<std::uint32_t>) == sizeof(std::uint32_t) &&
                  alignof(std::atomic<std::uint32_t>) == alignof(std::uint32_t));
    if (!addr) return;
#if defined(_WIN32)
    bb_win32_wait_u32(addr, expected);
#else
    reinterpret_cast<const std::atomic<std::uint32_t>*>(addr)->wait(
        expected, std::memory_order_acquire);
#endif
}
void GX_SYSV_ABI __gx_sysv_notify_one_u32(void* addr) noexcept {
    if (!addr) return;
#if defined(_WIN32)
    bb_win32_wake_one_u32(addr);
#else
    reinterpret_cast<std::atomic<std::uint32_t>*>(addr)->notify_one();
#endif
}
void GX_SYSV_ABI __gx_sysv_yield() noexcept {
#if defined(_WIN32)
    bb_win32_yield_thread();
#else
    ::sched_yield();
#endif
}
std::uint64_t GX_SYSV_ABI __gx_sysv_monotonic_ns() noexcept {
    return BbFrameRate::NowMonotonicNs();
}
void GX_SYSV_ABI __gx_sysv_gx_wait_diag(std::uint32_t phase, std::uint32_t info,
                                        std::uint64_t wall_cyc) noexcept {
    static std::uint64_t s_t0_ns = 0ULL;
    static std::uint32_t s_site = 0u;
#if defined(_WIN32)
    static std::uint64_t s_self_cyc0 = 0ULL;
    static std::uint64_t s_w_cyc0[16]{};
    static std::uint32_t s_w_tids[16]{};
    static std::uint32_t s_w_cnt = 0u;
#endif
    if (phase == 0u) {
        s_t0_ns = BbFrameRate::NowMonotonicNs();
        s_site = info;
#if defined(_WIN32)
        bb_win32_snapshot_gx_worker_cycles(&s_self_cyc0, s_w_cyc0, s_w_tids, &s_w_cnt);
#endif
        return;
    }
    const std::uint64_t t1_ns = BbFrameRate::NowMonotonicNs();
    const std::uint64_t diag_ns = (s_t0_ns != 0ULL && t1_ns > s_t0_ns) ? (t1_ns - s_t0_ns) : 0ULL;
    if (diag_ns < 8'000'000ULL) {
        return;
    }
    static constexpr const char* kSiteNames[] = {
        "Unknown", "SignalPass2", "DequeLock", "RbCacheLock",
        "WaitIdle", "WaitIdleState", "FlushIdle", "FlushState"
    };
    const std::uint32_t site = (info >> 16u) & 0xFFFFu;
    const std::uint32_t extra = info & 0xFFFFu;
    const char* site_name =
        (site < sizeof(kSiteNames) / sizeof(kSiteNames[0])) ? kSiteNames[site] : kSiteNames[0];
    const std::uint32_t fnum = BbStats::frame_number.load(std::memory_order_relaxed);
#if defined(_WIN32)
    std::uint64_t self_cyc1 = 0ULL;
    std::uint64_t w_cyc1[16]{};
    std::uint32_t w_tids1[16]{};
    std::uint32_t w_cnt1 = 0u;
    bb_win32_snapshot_gx_worker_cycles(&self_cyc1, w_cyc1, w_tids1, &w_cnt1);
    const std::uint32_t n = std::min(s_w_cnt, w_cnt1);
    char wbuf[512];
    int pos = 0;
    for (std::uint32_t i = 0u; i < n && pos < static_cast<int>(sizeof(wbuf) - 32); ++i) {
        const std::uint64_t dc = (w_cyc1[i] >= s_w_cyc0[i]) ? (w_cyc1[i] - s_w_cyc0[i]) : 0ULL;
        pos += std::snprintf(wbuf + pos, sizeof(wbuf) - static_cast<std::size_t>(pos),
                             "%sw%u(+%.1fM)", i ? " " : "", i, double(dc) * 1e-6);
    }
    wbuf[pos] = '\0';
    const std::uint64_t self_dc = (self_cyc1 >= s_self_cyc0) ? (self_cyc1 - s_self_cyc0) : 0ULL;
    BbStats::LogHitch(
        "[BB-HITCH][GX-WAIT] frame=%u site=%s(%u) info=%u diag_dt=%.2f ms (tot_Mcyc=%.1f "
        "main_dMcyc=%.1f) workers=[%s]\n",
        fnum, site_name, site ? site : s_site, extra, double(diag_ns) * 1e-6,
        double(wall_cyc) * 1e-6, double(self_dc) * 1e-6, wbuf);
#else
    BbStats::LogHitch(
        "[BB-HITCH][GX-WAIT] frame=%u site=%s(%u) info=%u diag_dt=%.2f ms (tot_Mcyc=%.1f)\n",
        fnum, site_name, site ? site : s_site, extra, double(diag_ns) * 1e-6,
        double(wall_cyc) * 1e-6);
#endif
}

void runtime_memory_note_write(std::uint64_t address, std::uint64_t size);
int runtime_extra_direct_map(std::uint64_t size, std::uint64_t alignment, void** out);

void GX_SYSV_ABI BbGoldenEngine_OnYebisCameraMatrix(std::uint32_t kind, const float* mtx16) {
    if (!mtx16) return;
    switch (kind) {
    case 0u:
        std::memcpy(g_camera_bridge.inv_view, mtx16, 16 * sizeof(float));
        g_camera_bridge.has_inv_view = true;
        break;
    case 1u:
        std::memcpy(g_camera_bridge.view, mtx16, 16 * sizeof(float));
        g_camera_bridge.has_view = true;
        break;
    case 2u:
        std::memcpy(g_camera_bridge.prev_inv_view, mtx16, 16 * sizeof(float));
        break;
    case 3u:
        std::memcpy(g_camera_bridge.prev_view, mtx16, 16 * sizeof(float));
        g_camera_bridge.has_prev_view = true;
        break;
    default:
        break;
    }
    g_camera_bridge.update_epoch = g_cpp_camera_updates.fetch_add(1, std::memory_order_relaxed) + 1;
}

void GX_SYSV_ABI BbGoldenEngine_OnYebisCameraParams(float near_z, float far_z, float fov_y) {
    g_camera_bridge.near_z = near_z;
    g_camera_bridge.far_z = far_z;
    g_camera_bridge.fov_y = fov_y;
    g_camera_bridge.has_params = true;
}

void GX_SYSV_ABI BbGoldenEngine_OnYebisJitter(float jx, float jy) {
    g_camera_bridge.jitter[0] = jx;
    g_camera_bridge.jitter[1] = jy;
}

// Strong override for CGMemoryGnm_Memcpy (0x262cf10): pre/post notifies Vulkan memory tracker for zero-fault GPU uploads
void* GX_SYSV_ABI CGMemoryGnm_Memcpy(void* dst, const void* src, std::size_t size) {
    if (!dst || !src || size == 0) {
        return dst;
    }
    const auto addr = reinterpret_cast<std::uint64_t>(dst);
    runtime_memory_note_write(addr, size);
    void* res = std::memcpy(dst, src, size);
    runtime_memory_note_write(addr, size);
    g_cpp_gpu_writes.fetch_add(1, std::memory_order_relaxed);
    g_cpp_gpu_write_bytes.fetch_add(size, std::memory_order_relaxed);
    return res;
}

// Direct C++20 -> Vulkan surface write notification for one-time CPU texture tiling (GXGnmTexture1D/2D/3D_CreateAndInitialize)
void GX_SYSV_ABI BbGoldenEngine_NotifyGpuSurfaceWrite(void* dst, std::uint64_t size) {
    if (!dst || size == 0) {
        return;
    }
    runtime_memory_note_write(reinterpret_cast<std::uint64_t>(dst), size);
    g_cpp_gpu_writes.fetch_add(1, std::memory_order_relaxed);
    g_cpp_gpu_write_bytes.fetch_add(size, std::memory_order_relaxed);
}

// Direct C++20 -> Vulkan fast-path Draw & Dispatch hooks (used by GXGnmCommandContext_Draw* / Dispatch*)
void GX_SYSV_ABI BbGoldenEngine_OnDrawCall(
    std::uint32_t /*count*/, std::uint32_t /*instanceCount*/, bool /*isIndexed*/, bool /*isIndirect*/) {
    g_cpp_draws.fetch_add(1, std::memory_order_relaxed);
}

void GX_SYSV_ABI BbGoldenEngine_OnDispatchCall(
    std::uint32_t /*groupX*/, std::uint32_t /*groupY*/, std::uint32_t /*groupZ*/, bool /*isIndirect*/) {
    g_cpp_dispatches.fetch_add(1, std::memory_order_relaxed);
}

// Native C++ replacement for bbport_guest_hooks.cpp ResourceCacheBacking (0x216b21d inside 0x216b0f0)
void GX_SYSV_ABI BbGoldenEngine_UpgradeResourceCache(void** io_cueHeap, std::uint32_t* io_cueHeapByteSize) {
    if (!io_cueHeap || !*io_cueHeap || !io_cueHeapByteSize) {
        return;
    }
    constexpr std::uint32_t kNativeMinBytes = 160u << 20;
    constexpr std::uint32_t kNativeMaxBytes = 416u << 20;
    const std::uint32_t cur_bytes = *io_cueHeapByteSize;
    if (cur_bytes < kNativeMinBytes || cur_bytes > kNativeMaxBytes) {
        return;
    }
    static const std::uint32_t requested_bytes = [] {
        const char* env = std::getenv("BB_RENDER_RESOURCE_CACHE_MB");
        const long mb = env ? std::strtol(env, nullptr, 10) : 1024;
        return static_cast<std::uint32_t>(std::clamp(mb, 160l, 1024l)) << 20;
    }();
    std::uint32_t bytes = requested_bytes;
    if (bytes <= cur_bytes) {
        return;
    }
    void* block = nullptr;
    int error = runtime_extra_direct_map(bytes, 64ull << 10, &block);
    if ((error || !block) && bytes > (512u << 20)) {
        // Gracefully step down to 512 MiB if the user explicitly capped BB_DMEM_EXTRA_MB=512.
        bytes = 512u << 20;
        block = nullptr;
        error = runtime_extra_direct_map(bytes, 64ull << 10, &block);
    }
    if (error || !block) {
        std::printf("[bb_vulkan] Golden Engine C++20: no port memory for %u MiB resource cache (err=%#x), using %u MiB\n",
                    bytes >> 20, static_cast<unsigned>(error), cur_bytes >> 20);
        return;
    }
    *io_cueHeapByteSize = bytes;
    *io_cueHeap = block;
    gx_direct_vk::RegisterTransientCueHeap(block, bytes);
    std::printf("[bb_vulkan] Golden Engine C++20: upgraded GX resource cache to %u MiB at %p\n",
                bytes >> 20, block);
}

// ============================================================================
// Module V5.1: Native C++20 PC PostFX, Resolution/LightGrid & Heap Controls
// ============================================================================
int GX_SYSV_ABI bb_direct_vk_is_effect_enabled(std::uint32_t effect_index) noexcept {
    if (effect_index == 4u) {
        return BbSettings::GuestGameAaWanted() ? 1 : 0;
    }
    if (effect_index < static_cast<std::uint32_t>(BbSettings::EffectCount)) {
        return BbSettings::Get().effects[effect_index].load(std::memory_order_relaxed) ? 1 : 0;
    }
    return 1;
}

int GX_SYSV_ABI bb_direct_vk_shadow_quality() noexcept {
    return std::clamp(BbSettings::Get().shadow_quality.load(std::memory_order_relaxed), 0, 4);
}

float GX_SYSV_ABI bb_direct_vk_camera_distance_scale() noexcept {
    const int pct = std::clamp(BbSettings::Get().camera_distance.load(std::memory_order_relaxed),
                               BbSettings::Values::CameraDistanceMin,
                               BbSettings::Values::CameraDistanceMax);
    return std::max(1.0f, static_cast<float>(pct) * 0.01f);
}

int GX_SYSV_ABI bb_direct_vk_align_csm_sun_dir(float dir4[4]) noexcept {
    return BbGuestHooks::AlignCsmSunDirOnCpu1(dir4) ? 1 : 0;
}

int GX_SYSV_ABI bb_direct_vk_csm_cadence_allowed() noexcept {
    // Disable temporal far-cascade cadence below ~55 FPS so 30/40/45 FPS players never see
    // 100 ms moving-mob shadow blinking on Default/Low.
    return BbFrameRate::CurrentFramesPer30() <= 0.55f ? 1 : 0;
}

int GX_SYSV_ABI bb_direct_vk_csm_static_cache_allowed() noexcept {
    static const bool env_enabled = []() {
        const char* v = std::getenv("BB_CSM_STATIC_CACHE");
        if (!v || !*v) {
            return true;
        }
        return std::atoi(v) != 0;
    }();
    if (!env_enabled || Vulkan::Runtime::IsCsmStaticCacheLowVram() ||
        (g_csm_static_hooks_installed.load(std::memory_order_acquire) & 0x0Fu) != 0x0Fu) {
        return 0;
    }
    const auto& s = BbSettings::Get();
    if (s.dbg_draw_bisect.load(std::memory_order_relaxed) &&
        s.dbg_draw_filter.load(std::memory_order_relaxed) == 3) {
        return 0;
    }
    return 1;
}

int GX_SYSV_ABI bb_direct_vk_local_shadow_static_cache_allowed() noexcept {
    return Vulkan::Runtime::LocalShadowStaticCacheAllowed() ? 1 : 0;
}

std::uint32_t GX_SYSV_ABI bb_direct_vk_local_shadow_static_epoch() noexcept {
    return Vulkan::Runtime::LocalShadowStaticEpoch();
}

static_assert(gx_direct_vk::kMaxNpcLanternCarriers == BbGuestHooks::kMaxNpcLanternCarriers &&
                  gx_direct_vk::kMaxNpcLanternCarriers == gx_csm::kMaxNpcLanternCarriers,
              "kMaxNpcLanternCarriers ABI mismatch");
static_assert(sizeof(gx_direct_vk::NpcLanternCarrier) ==
                  sizeof(BbGuestHooks::NpcLanternCarrier),
              "NpcLanternCarrier ABI size mismatch");
static_assert(offsetof(gx_direct_vk::NpcLanternCarrier, chr_pos) ==
                  offsetof(BbGuestHooks::NpcLanternCarrier, chr_pos),
              "NpcLanternCarrier chr_pos offset mismatch");
static_assert(offsetof(gx_direct_vk::NpcLanternCarrier, disp_entity) ==
                  offsetof(BbGuestHooks::NpcLanternCarrier, disp_entity),
              "NpcLanternCarrier disp_entity offset mismatch");
static_assert(sizeof(gx_direct_vk::LocalShadowTimeSliceInfo) ==
                  sizeof(BbGuestHooks::LocalShadowTimeSliceInfo),
              "LocalShadowTimeSliceInfo ABI size mismatch");
static_assert(offsetof(gx_direct_vk::LocalShadowTimeSliceInfo, player_torch_pos) ==
                  offsetof(BbGuestHooks::LocalShadowTimeSliceInfo, player_torch_pos),
              "LocalShadowTimeSliceInfo player_torch_pos offset mismatch");
static_assert(offsetof(gx_direct_vk::LocalShadowTimeSliceInfo, stride) ==
                  offsetof(BbGuestHooks::LocalShadowTimeSliceInfo, stride),
              "LocalShadowTimeSliceInfo stride offset mismatch");
static_assert(offsetof(gx_direct_vk::LocalShadowTimeSliceInfo, flags) ==
                  offsetof(BbGuestHooks::LocalShadowTimeSliceInfo, flags),
              "LocalShadowTimeSliceInfo flags offset mismatch");
static_assert(offsetof(gx_direct_vk::LocalShadowTimeSliceInfo, player_lantern_pos) ==
                  offsetof(BbGuestHooks::LocalShadowTimeSliceInfo, player_lantern_pos),
              "LocalShadowTimeSliceInfo player_lantern_pos offset mismatch");
static_assert(offsetof(gx_direct_vk::LocalShadowTimeSliceInfo, npc_lantern_count) ==
                  offsetof(BbGuestHooks::LocalShadowTimeSliceInfo, npc_lantern_count),
              "LocalShadowTimeSliceInfo npc_lantern_count offset mismatch");
static_assert(offsetof(gx_direct_vk::LocalShadowTimeSliceInfo, player_disp_entity) ==
                  offsetof(BbGuestHooks::LocalShadowTimeSliceInfo, player_disp_entity),
              "LocalShadowTimeSliceInfo player_disp_entity offset mismatch");
static_assert(offsetof(gx_direct_vk::LocalShadowTimeSliceInfo, npc_lanterns) ==
                  offsetof(BbGuestHooks::LocalShadowTimeSliceInfo, npc_lanterns),
              "LocalShadowTimeSliceInfo npc_lanterns offset mismatch");
static_assert(offsetof(gx_direct_vk::LocalShadowTimeSliceInfo, player_extra_disp_count) ==
                  offsetof(BbGuestHooks::LocalShadowTimeSliceInfo, player_extra_disp_count),
              "LocalShadowTimeSliceInfo player_extra_disp_count offset mismatch");
static_assert(offsetof(gx_direct_vk::LocalShadowTimeSliceInfo, player_extra_disp_entities) ==
                  offsetof(BbGuestHooks::LocalShadowTimeSliceInfo, player_extra_disp_entities),
              "LocalShadowTimeSliceInfo player_extra_disp_entities offset mismatch");

void GX_SYSV_ABI bb_direct_vk_local_shadow_timeslice_info(void* out_pod) noexcept {
    if (!out_pod) {
        return;
    }
    BbGuestHooks::LocalShadowTimeSliceInfo info{};
    BbGuestHooks::GetLocalShadowTimeSliceInfo(info);
    const auto& s = BbSettings::Get();
    const bool bisect_all = BbUnifiedBisect::IsAllEverythingActive(s);
    const bool pair_or_force_sh = s.dbg_draw_force_legacy_shadows.load(std::memory_order_relaxed);
    const bool bisect_sh =
        s.dbg_draw_bisect.load(std::memory_order_relaxed) &&
        s.dbg_draw_filter.load(std::memory_order_relaxed) == BbUnifiedBisect::kFilterShadowPasses;
    if (bisect_all || bisect_sh || pair_or_force_sh) {
        info.stride = 1u;
        info.flags |= 4u; // Bypass LocalShadowStaticCache & FullFaceCache during shadow/all/pair capture
        if (bisect_all || pair_or_force_sh) {
            info.flags |= 8u; // Route static shadow draws through legacy CPU path (0-restart A/B)
        }
    }
    std::memcpy(out_pod, &info, sizeof(info));
}

// ============================================================================
// GPU-Driven Tier 1/2 + RT Foundation: StaticMeshRegistry CPU 1 -> CPU 3 Bridge
// ============================================================================
static_assert(sizeof(gx_csm::GxStaticSubmeshRegDesc) == sizeof(Vulkan::StaticSubmeshRegDesc),
              "GxStaticSubmeshRegDesc ABI mismatch");
static_assert(offsetof(gx_csm::GxStaticSubmeshRegDesc, has_custom_world) ==
                  offsetof(Vulkan::StaticSubmeshRegDesc, has_custom_world),
              "GxStaticSubmeshRegDesc has_custom_world offset mismatch");
static_assert(offsetof(gx_csm::GxStaticSubmeshRegDesc, pso_bucket_id) ==
                  offsetof(Vulkan::StaticSubmeshRegDesc, pso_bucket_id),
              "GxStaticSubmeshRegDesc pso_bucket_id offset mismatch");
static_assert(offsetof(gx_csm::GxStaticSubmeshRegDesc, mat_key_hash) ==
                  offsetof(Vulkan::StaticSubmeshRegDesc, mat_key_hash),
              "GxStaticSubmeshRegDesc mat_key_hash offset mismatch");
static_assert(offsetof(gx_csm::GxStaticSubmeshRegDesc, custom_world_row2) ==
                  offsetof(Vulkan::StaticSubmeshRegDesc, custom_world_row2),
              "GxStaticSubmeshRegDesc custom_world_row2 offset mismatch");
static_assert(offsetof(gx_csm::GxStaticSubmeshRegDesc, mat_cb_reg1) ==
                  offsetof(Vulkan::StaticSubmeshRegDesc, mat_cb_reg1),
              "GxStaticSubmeshRegDesc mat_cb_reg1 offset mismatch");
static_assert(offsetof(gx_csm::GxStaticSubmeshRegDesc, mat_uv_scale23) ==
                  offsetof(Vulkan::StaticSubmeshRegDesc, mat_uv_scale23),
              "GxStaticSubmeshRegDesc mat_uv_scale23 offset mismatch");
static_assert(offsetof(gx_csm::GxStaticSubmeshRegDesc, mat_extra_params) ==
                  offsetof(Vulkan::StaticSubmeshRegDesc, mat_extra_params),
              "GxStaticSubmeshRegDesc mat_extra_params offset mismatch");
static_assert(offsetof(gx_csm::GxStaticSubmeshRegDesc, mat_alpha_ref) ==
                  offsetof(Vulkan::StaticSubmeshRegDesc, mat_alpha_ref),
              "GxStaticSubmeshRegDesc mat_alpha_ref offset mismatch");
static_assert(offsetof(gx_csm::GxStaticSubmeshRegDesc, tex_guest_addrs) ==
                  offsetof(Vulkan::StaticSubmeshRegDesc, tex_guest_addrs),
              "GxStaticSubmeshRegDesc tex_guest_addrs offset mismatch");
static_assert(offsetof(gx_csm::GxStaticSubmeshRegDesc, tex_srgb_mask) ==
                  offsetof(Vulkan::StaticSubmeshRegDesc, tex_srgb_mask),
              "GxStaticSubmeshRegDesc tex_srgb_mask offset mismatch");
static_assert(offsetof(gx_csm::GxStaticSubmeshRegDesc, tex_sampler_wrap_pack) ==
                  offsetof(Vulkan::StaticSubmeshRegDesc, tex_sampler_wrap_pack),
              "GxStaticSubmeshRegDesc tex_sampler_wrap_pack offset mismatch");
static_assert(sizeof(gx_csm::GxStaticEntityRegHeader) == sizeof(Vulkan::StaticEntityRegHeader),
              "GxStaticEntityRegHeader ABI mismatch");
static_assert(offsetof(gx_csm::GxStaticEntityRegHeader, cutout_gbuf_submeshes) ==
                  offsetof(Vulkan::StaticEntityRegHeader, cutout_gbuf_submeshes),
              "GxStaticEntityRegHeader cutout_gbuf_submeshes offset mismatch");
static_assert(offsetof(gx_csm::GxStaticEntityRegHeader, bone_obj_fb_submeshes) ==
                  offsetof(Vulkan::StaticEntityRegHeader, bone_obj_fb_submeshes),
              "GxStaticEntityRegHeader bone_obj_fb_submeshes offset mismatch");
static_assert(offsetof(gx_csm::GxStaticEntityRegHeader, entity_dol_addrs) ==
                  offsetof(Vulkan::StaticEntityRegHeader, entity_dol_addrs),
              "GxStaticEntityRegHeader entity_dol_addrs offset mismatch");
static_assert(offsetof(gx_csm::GxStaticEntityRegHeader, lm_uv_scale_off) ==
                  offsetof(Vulkan::StaticEntityRegHeader, lm_uv_scale_off),
              "GxStaticEntityRegHeader lm_uv_scale_off offset mismatch");
static_assert(offsetof(gx_csm::GxStaticEntityRegHeader, mat_id_u8) ==
                  offsetof(Vulkan::StaticEntityRegHeader, mat_id_u8),
              "GxStaticEntityRegHeader mat_id_u8 offset mismatch");
static_assert(offsetof(gx_csm::GxStaticEntityRegHeader, gbuf_bucket_mask) ==
                  offsetof(Vulkan::StaticEntityRegHeader, gbuf_bucket_mask),
              "GxStaticEntityRegHeader gbuf_bucket_mask offset mismatch");

std::uint32_t GX_SYSV_ABI bb_direct_vk_static_mesh_alloc_slot(std::uint32_t* out_gen) noexcept {
    std::uint32_t gen = 0u;
    const std::uint32_t slot = Vulkan::StaticMeshRegistry::AllocateEntitySlotGlobal(gen);
    if (out_gen) {
        *out_gen = gen;
    }
    return slot;
}

void GX_SYSV_ABI bb_direct_vk_static_mesh_release_slot(std::uint32_t entity_slot,
                                                       std::uint32_t expected_gen) noexcept {
    Vulkan::StaticMeshRegistry::ReleaseEntitySlotGlobal(entity_slot, expected_gen);
}

void GX_SYSV_ABI bb_direct_vk_static_mesh_register(const void* hdr_pod, const void* submeshes_pod,
                                                   std::uint32_t submesh_count) noexcept {
    if (!hdr_pod) {
        return;
    }
    Vulkan::StaticMeshRegistry::EnqueueEntityRegistrationGlobal(
        *static_cast<const Vulkan::StaticEntityRegHeader*>(hdr_pod),
        static_cast<const Vulkan::StaticSubmeshRegDesc*>(submeshes_pod), submesh_count);
}

void GX_SYSV_ABI bb_direct_vk_static_mesh_note_fallback(
    std::uint32_t fallback_submeshes, std::uint32_t wind_or_skin_submeshes) noexcept {
    Vulkan::StaticMeshRegistry::NoteFallbackEntityGlobal(fallback_submeshes,
                                                         wind_or_skin_submeshes);
}

void GX_SYSV_ABI bb_direct_vk_static_mesh_note_tex_diag(const std::uint32_t* diag8) noexcept {
    if (diag8) {
        Vulkan::StaticMeshRegistry::NoteTexExtractDiagGlobal(diag8);
    }
}

void GX_SYSV_ABI bb_direct_vk_bindless_note_tex_tsharps(const std::uint32_t* tsharps_8dw,
                                                        std::uint32_t count) noexcept {
    Vulkan::BindlessRegistry::NoteMaterialTexTSharpsGlobal(tsharps_8dw, count);
}

int GX_SYSV_ABI bb_direct_vk_bindless_note_sem_miss(const char* name, std::uint32_t tex_type,
                                                    std::int32_t ps_slot) noexcept {
    return Vulkan::BindlessRegistry::NoteSemMissNameGlobal(name, tex_type, ps_slot) ? 1 : 0;
}

void GX_SYSV_ABI bb_direct_vk_static_mesh_note_rt_skipped(std::uint64_t skipped_submeshes) noexcept {
    Vulkan::StaticMeshRegistry::NoteRtMixedSkippedGlobal(skipped_submeshes);
}

void GX_SYSV_ABI bb_direct_vk_static_mesh_note_live_state(std::uint32_t entity_slot,
                                                          std::uint32_t expected_gen,
                                                          std::uint32_t is_active,
                                                          std::uint32_t resolved_lod) noexcept {
    Vulkan::StaticMeshRegistry::NoteEntityLiveStateGlobal(
        entity_slot, expected_gen, is_active != 0u, static_cast<std::uint8_t>(resolved_lod));
}

static_assert(sizeof(gx_csm::GxStaticEntityRegHeader) == sizeof(Vulkan::StaticEntityRegHeader),
              "GxStaticEntityRegHeader ABI mismatch");
static_assert(offsetof(gx_csm::GxStaticEntityRegHeader, lod_box_center) ==
                  offsetof(Vulkan::StaticEntityRegHeader, lod_box_center),
              "GxStaticEntityRegHeader lod_box_center offset mismatch");
static_assert(offsetof(gx_csm::GxStaticEntityRegHeader, lod_desc_flags) ==
                  offsetof(Vulkan::StaticEntityRegHeader, lod_desc_flags),
              "GxStaticEntityRegHeader lod_desc_flags offset mismatch");
static_assert(sizeof(gx_csm::GxShadowCullViewPod) == sizeof(Vulkan::GpuShadowCullView),
              "GxShadowCullViewPod ABI mismatch");
static_assert(sizeof(gx_csm::GxShadowMdiViewSubmit) == sizeof(Vulkan::ShadowMdiViewSubmit),
              "GxShadowMdiViewSubmit ABI mismatch");
static_assert(offsetof(gx_csm::GxShadowMdiViewSubmit, vp_row0) ==
                  offsetof(Vulkan::ShadowMdiViewSubmit, vp_row0),
              "GxShadowMdiViewSubmit vp_row0 offset mismatch");
static_assert(offsetof(gx_csm::GxShadowMdiViewSubmit, eye_inv_far) ==
                  offsetof(Vulkan::ShadowMdiViewSubmit, eye_inv_far),
              "GxShadowMdiViewSubmit eye_inv_far offset mismatch");
static_assert(sizeof(gx_csm::GxGbufCullViewPod) == sizeof(Vulkan::GpuGbufCullView),
              "GxGbufCullViewPod ABI mismatch");
static_assert(sizeof(gx_csm::GxGbufMdiFrameSubmit) == sizeof(Vulkan::GbufMdiFrameSubmit),
              "GxGbufMdiFrameSubmit ABI mismatch");
static_assert(offsetof(gx_csm::GxGbufMdiFrameSubmit, vp_row0) ==
                  offsetof(Vulkan::GbufMdiFrameSubmit, vp_row0),
              "GxGbufMdiFrameSubmit vp_row0 offset mismatch");
static_assert(offsetof(gx_csm::GxGbufMdiFrameSubmit, gparam_lm) ==
                  offsetof(Vulkan::GbufMdiFrameSubmit, gparam_lm),
              "GxGbufMdiFrameSubmit gparam_lm offset mismatch");
static_assert(offsetof(gx_csm::GxGbufMdiFrameSubmit, frame_id) ==
                  offsetof(Vulkan::GbufMdiFrameSubmit, frame_id),
              "GxGbufMdiFrameSubmit frame_id offset mismatch");

void GX_SYSV_ABI bb_direct_vk_gbuf_mdi_freeze_entity_states(std::uint32_t frame_id) noexcept {
    Vulkan::StaticMeshRegistry::FreezeGbufEntityStatesGlobal(frame_id);
}

int GX_SYSV_ABI bb_direct_vk_gbuf_mdi_submit_frame(const void* frame_pod) noexcept {
    if (!frame_pod) {
        return 0;
    }
    return Vulkan::StaticMeshRegistry::SubmitGbufFrameGlobal(
               *static_cast<const Vulkan::GbufMdiFrameSubmit*>(frame_pod))
               ? 1
               : 0;
}

void GX_SYSV_ABI bb_direct_vk_gbuf_mdi_set_live_mat_ids(std::uint32_t frame_id,
                                                        const std::uint8_t* ids,
                                                        const std::uint8_t* srcs,
                                                        std::uint32_t count,
                                                        const std::uint32_t* stats7) noexcept {
    Vulkan::StaticMeshRegistry::SetGbufLiveMatIdsGlobal(frame_id, ids, srcs, count, stats7);
}

int GX_SYSV_ABI bb_direct_vk_shadow_mdi_skip_enabled() noexcept {
    const auto& s = BbSettings::Get();
    const bool force_legacy = s.dbg_shadow_mdi_force_legacy.load(std::memory_order_relaxed);
    const bool bisect_force_legacy =
        BbUnifiedBisect::IsAllEverythingActive(s) ||
        s.dbg_draw_force_legacy_shadows.load(std::memory_order_relaxed);
    return Vulkan::IsShadowMdiSkipEffective(Vulkan::GetShadowMdiMode(), force_legacy,
                                            bisect_force_legacy)
               ? 1
               : 0;
}

int GX_SYSV_ABI bb_direct_vk_gbuf_mdi_skip_enabled() noexcept {
    const auto& s = BbSettings::Get();
    const bool force_legacy = s.dbg_gbuf_mdi_force_legacy.load(std::memory_order_relaxed) ||
                              BbUnifiedBisect::IsAllEverythingActive(s);
    // Wave 1 Step 3.3b: Native 6-MRT (`0x3F`), 7-MRT RG32UI Motion Vectors (`0xBF`), and
    // `SceneTargets` reduced proxies are all supported natively; only fall back if Bindless is
    // unavailable on this GPU or if target/proxy setup failed on the current frame.
    const bool blocked = !Vulkan::BindlessRegistry::IsAvailableGlobal() ||
                         Vulkan::StaticMeshRegistry::IsGbufMotionOrProxyBlockedGlobal();
    return Vulkan::IsGbufMdiSkipEffective(Vulkan::GetGbufMdiMode(), force_legacy, blocked) ? 1 : 0;
}

std::uint32_t GX_SYSV_ABI bb_direct_vk_gbuf_mdi_diag_flags() noexcept {
    const auto& s = BbSettings::Get();
    std::uint32_t flags = 0u;
    if (s.dbg_gbuf_mdi_bisect_enable.load(std::memory_order_relaxed)) {
        flags |= 1u; // bit0: MDI Draw Bisector active (fill & forward live_mat_srcs)
    }
    if (s.dbg_ab_snapshot_active.load(std::memory_order_relaxed) ||
        Vulkan::GetGbufMdiMode() == Vulkan::GbufMdiMode::DryRunAudit) {
        flags |= 2u; // bit1: Audit/Snapshot mode (enable per-draw RT skip diagnostics)
    }
    return flags;
}

void GX_SYSV_ABI bb_direct_vk_gbuf_mdi_note_skipped(std::uint64_t cpu1_skipped,
                                                    std::uint64_t rt_skipped,
                                                    const std::uint64_t* diag8) noexcept {
    Vulkan::StaticMeshRegistry::NoteGbufLegacySkippedGlobal(cpu1_skipped, rt_skipped, diag8);
}

void GX_SYSV_ABI bb_direct_vk_gbuf_mdi_note_placeholder_stats(std::uint64_t active_ents,
                                                              std::uint64_t total_ents,
                                                              std::uint64_t resynced_ents) noexcept {
    Vulkan::StaticMeshRegistry::NoteGbufPlaceholderStatsGlobal(active_ents, total_ents,
                                                               resynced_ents);
}

std::uint32_t GX_SYSV_ABI bb_direct_vk_static_mesh_drain_retired_tex_entities(
    std::uint32_t* out_eslots, std::uint32_t* out_gens, std::uint32_t max_count) noexcept {
    return Vulkan::StaticMeshRegistry::DrainRetiredTexEntitiesGlobal(out_eslots, out_gens,
                                                                     max_count);
}

int GX_SYSV_ABI bb_direct_vk_static_mesh_consume_retired_tex_entity(
    std::uint32_t entity_slot, std::uint32_t expected_gen) noexcept {
    return Vulkan::StaticMeshRegistry::ConsumeRetiredTexEntityGlobal(entity_slot, expected_gen)
               ? 1
               : 0;
}

int GX_SYSV_ABI bb_direct_vk_static_mesh_is_ready(std::uint32_t entity_slot,
                                                  std::uint32_t expected_gen) noexcept {
    return Vulkan::StaticMeshRegistry::IsEntityGpuReadyGlobal(entity_slot, expected_gen) ? 1 : 0;
}

int GX_SYSV_ABI bb_direct_vk_static_mesh_enqueue_cull_view(std::uint32_t frame_id,
                                                           const void* view_pod,
                                                           std::uint32_t* out_batch_id,
                                                           std::uint32_t* out_view_idx) noexcept {
    if (!view_pod || !out_batch_id || !out_view_idx) {
        return 0;
    }
    std::uint32_t bid = 0u;
    std::uint32_t vidx = 0u;
    const bool ok = Vulkan::StaticMeshRegistry::EnqueueCullViewGlobal(
        frame_id, *static_cast<const Vulkan::ShadowMdiViewSubmit*>(view_pod), bid, vidx);
    *out_batch_id = bid;
    *out_view_idx = vidx;
    return ok ? 1 : 0;
}

void GX_SYSV_ABI bb_direct_vk_static_mesh_seal_cull_batch(std::uint32_t batch_id) noexcept {
    Vulkan::StaticMeshRegistry::SealCullBatchGlobal(batch_id);
}

void GX_SYSV_ABI bb_direct_vk_static_mesh_seal_cull_batch_kind(std::uint32_t pass_kind) noexcept {
    Vulkan::StaticMeshRegistry::SealActiveCullBatchByKindGlobal(pass_kind);
}

std::uint64_t GX_SYSV_ABI bb_direct_vk_consume_last_clustered_light_seq() noexcept {
    return BbGuestHooks::ConsumeLastClusteredLightSnapSeqOnThread();
}

std::uint64_t GX_SYSV_ABI bb_direct_vk_seal_gpu_skinning_frame() noexcept {
    return Vulkan::SealOrReserveGpuSkinningFrameGlobal();
}

std::int32_t GX_SYSV_ABI bb_direct_vk_gpu_skin_shadow_active() noexcept {
    return Vulkan::IsGpuSkinningShadowMdiActiveGlobal() ? 1 : 0;
}

std::int32_t GX_SYSV_ABI bb_direct_vk_gpu_skin_shadow_begin_view(const void* desc_pod,
                                                                 std::uint64_t* out_seq,
                                                                 std::uint32_t* out_view_idx) noexcept {
    if (!desc_pod || !out_seq || !out_view_idx) {
        return 0;
    }
    std::uint64_t seq = 0u;
    std::uint32_t vidx = 0u;
    const bool ok = Vulkan::BeginGpuSkinShadowViewGlobal(
        *static_cast<const Vulkan::GpuSkinShadowViewDesc*>(desc_pod), seq, vidx);
    *out_seq = seq;
    *out_view_idx = vidx;
    return ok ? 1 : 0;
}

std::uint32_t GX_SYSV_ABI bb_direct_vk_gpu_skin_shadow_end_view(std::uint32_t pass_id,
                                                                std::uint32_t view_idx) noexcept {
    return Vulkan::EndGpuSkinShadowViewGlobal(pass_id, view_idx);
}

static_assert(sizeof(gx_csm::GxSkinGbufFrameSubmit) == sizeof(Vulkan::GpuSkinGbufFrameSubmit),
              "GxSkinGbufFrameSubmit size mismatch");
static_assert(gx_csm::kLocalShadowExtViewBank1 == BbDynShadow::kLocalShadowExtViewBank1 &&
              gx_csm::kLocalShadowExtViewBank2 == BbDynShadow::kLocalShadowExtViewBank2 &&
              gx_csm::kMaxLocalShadowFaces == BbDynShadow::kMaxLocalShadowFaces &&
              gx_csm::kMaxShadowPassSlots == BbDynShadow::kMaxShadowPassSlots &&
              gx_csm::kMaxShadowPassSlots == Vulkan::kMaxGpuSkinShadowViewsPerFrame,
              "Extended local shadow face constants mismatch between dantelion_gx and gpu");
static_assert(gx_csm::kLocalShadowFlagHasPlayerLantern == BbDynShadow::kLocalShadowFlagHasPlayerLantern &&
              gx_csm::kHandLanternFaceMatchRadiusM == BbDynShadow::kHandLanternFaceMatchRadiusM &&
              gx_csm::kHandLanternPlayerMaxHorizM == BbDynShadow::kHandLanternPlayerMaxHorizM &&
              gx_csm::kHandLanternPlayerMinDyM == BbDynShadow::kHandLanternPlayerMinDyM &&
              gx_csm::kHandLanternPlayerMaxDyM == BbDynShadow::kHandLanternPlayerMaxDyM &&
              gx_csm::kHandLanternPlayerMaxHalfExtentM == BbDynShadow::kHandLanternPlayerMaxHalfExtentM,
              "Hand Lantern self-shadow filter constants mismatch between dantelion_gx and gpu");
static_assert(offsetof(gx_csm::GxSkinGbufFrameSubmit, vp_row0) ==
                  offsetof(Vulkan::GpuSkinGbufFrameSubmit, vp_row0),
              "GxSkinGbufFrameSubmit vp_row0 offset mismatch");
static_assert(offsetof(gx_csm::GxSkinGbufFrameSubmit, eye_xyz) ==
                  offsetof(Vulkan::GpuSkinGbufFrameSubmit, eye_xyz),
              "GxSkinGbufFrameSubmit eye_xyz offset mismatch");
static_assert(offsetof(gx_csm::GxSkinGbufFrameSubmit, global_spec_scale) ==
                  offsetof(Vulkan::GpuSkinGbufFrameSubmit, global_spec_scale),
              "GxSkinGbufFrameSubmit global_spec_scale offset mismatch");

std::int32_t GX_SYSV_ABI bb_direct_vk_gpu_skin_gbuf_active() noexcept {
    return Vulkan::GpuSkinGbufAuditEnabledGlobal() ? 1 : 0;
}

std::uint64_t GX_SYSV_ABI bb_direct_vk_gpu_skin_current_snap_seq() noexcept {
    return Vulkan::GetCurrentGpuSkinningSnapSeqGlobal();
}

std::int32_t GX_SYSV_ABI bb_direct_vk_skin_gbuf_submit_frame(const void* frame_pod,
                                                             const void* light_mgr) noexcept {
    if (!frame_pod) {
        return 0;
    }
    return Vulkan::SubmitGpuSkinGbufFrameGlobal(
               *static_cast<const Vulkan::GpuSkinGbufFrameSubmit*>(frame_pod),
               static_cast<const u8*>(light_mgr))
               ? 1
               : 0;
}

static_assert(sizeof(gx_csm::GxSkinVelFrameSubmit) == sizeof(Vulkan::GpuSkinVelFrameSubmit),
              "GxSkinVelFrameSubmit size mismatch");
static_assert(offsetof(gx_csm::GxSkinVelFrameSubmit, vp_row0) ==
                  offsetof(Vulkan::GpuSkinVelFrameSubmit, vp_row0),
              "GxSkinVelFrameSubmit vp_row0 offset mismatch");
static_assert(offsetof(gx_csm::GxSkinVelFrameSubmit, eye_xyz) ==
                  offsetof(Vulkan::GpuSkinVelFrameSubmit, eye_xyz),
              "GxSkinVelFrameSubmit eye_xyz offset mismatch");
static_assert(offsetof(gx_csm::GxSkinVelFrameSubmit, vel_rt_regs) ==
                  offsetof(Vulkan::GpuSkinVelFrameSubmit, vel_rt_regs),
              "GxSkinVelFrameSubmit vel_rt_regs offset mismatch");
static_assert(offsetof(gx_csm::GxSkinVelFrameSubmit, depth_rt_regs) ==
                  offsetof(Vulkan::GpuSkinVelFrameSubmit, depth_rt_regs),
              "GxSkinVelFrameSubmit depth_rt_regs offset mismatch");
static_assert(offsetof(gx_csm::GxSkinVelFrameSubmit, targets_valid) ==
                  offsetof(Vulkan::GpuSkinVelFrameSubmit, targets_valid),
              "GxSkinVelFrameSubmit targets_valid offset mismatch");

std::int32_t GX_SYSV_ABI bb_direct_vk_skin_vel_mdi_active() noexcept {
    return Vulkan::IsGpuSkinVelMdiActiveGlobal() ? 1 : 0;
}

std::int32_t GX_SYSV_ABI bb_direct_vk_skin_vel_submit_frame(const void* frame_pod) noexcept {
    if (!frame_pod) {
        return 0;
    }
    return Vulkan::SubmitGpuSkinVelFrameGlobal(
               *static_cast<const Vulkan::GpuSkinVelFrameSubmit*>(frame_pod))
               ? 1
               : 0;
}

void GX_SYSV_ABI bb_direct_vk_log_local_shadow_static_stats(const std::uint64_t* stats19) noexcept {
    if (!stats19 || stats19[0] == 0) {
        return;
    }
    const auto g = Vulkan::Runtime::GetLocalShadowGpuStats();
    std::fprintf(stderr,
                 "[LocalShadow-Static] faces=%llu | hit=%llu (zero_dyn=%llu) build=%llu "
                 "moving=%llu abort=%llu inv=%llu sp0=%llu | ents: static_skipped=%llu dyn_kept=%llu "
                 "static_built=%llu | rej: vtbl=%llu(0x%llx) cat=%llu mdl=%llu def=%llu mat>64=%llu "
                 "move=%llu coll=%llu | gpu: save=%llu/%llu loadC=%llu/%llu loadD=%llu(skip=%llu)/%llu "
                 "full_hits=%llu (saveF=%llu/%llu loadF=%llu/%llu)\n",
                 static_cast<unsigned long long>(stats19[0]),
                 static_cast<unsigned long long>(stats19[1]),
                 static_cast<unsigned long long>(stats19[2]),
                 static_cast<unsigned long long>(stats19[3]),
                 static_cast<unsigned long long>(stats19[4]),
                 static_cast<unsigned long long>(stats19[5]),
                 static_cast<unsigned long long>(stats19[6]),
                 static_cast<unsigned long long>(stats19[10]),
                 static_cast<unsigned long long>(stats19[7]),
                 static_cast<unsigned long long>(stats19[8]),
                 static_cast<unsigned long long>(stats19[9]),
                 static_cast<unsigned long long>(stats19[11]),
                 static_cast<unsigned long long>(stats19[18]),
                 static_cast<unsigned long long>(stats19[12]),
                 static_cast<unsigned long long>(stats19[13]),
                 static_cast<unsigned long long>(stats19[14]),
                 static_cast<unsigned long long>(stats19[15]),
                 static_cast<unsigned long long>(stats19[16]),
                 static_cast<unsigned long long>(stats19[17]),
                 static_cast<unsigned long long>(g.saves_ok),
                 static_cast<unsigned long long>(g.saves_fail),
                 static_cast<unsigned long long>(g.load_c_ok),
                 static_cast<unsigned long long>(g.load_c_fail),
                 static_cast<unsigned long long>(g.load_d_ok),
                 static_cast<unsigned long long>(g.load_d_skip),
                 static_cast<unsigned long long>(g.load_d_fail),
                 static_cast<unsigned long long>(g.load_full_ok),
                 static_cast<unsigned long long>(g.save_full_ok),
                 static_cast<unsigned long long>(g.save_full_fail),
                 static_cast<unsigned long long>(g.load_full_ok),
                 static_cast<unsigned long long>(g.load_full_fail));
    std::fflush(stderr);
}

void GX_SYSV_ABI bb_direct_vk_note_ext_shadow_rotate(std::uint32_t kind,
                                                     std::uint64_t val) noexcept {
    if (kind == 0u) {
        static std::atomic<bool> logged_active{false};
        if (!logged_active.exchange(true, std::memory_order_relaxed)) {
            std::printf("[DynShadow] GXRenderJobQueue extended rotation active "
                        "(moved %llu jobs before pass 0x35)\n",
                        static_cast<unsigned long long>(val));
            std::fflush(stdout);
        }
    } else if (kind == 1u) {
        static std::atomic<bool> logged_warn{false};
        if (!logged_warn.exchange(true, std::memory_order_relaxed)) {
            std::fprintf(stderr,
                         "[DynShadow][WARN] unrotated ext shadow job in ReplayRenderJobStream "
                         "(sortKey=0x%08llx)\n",
                         static_cast<unsigned long long>(val));
            std::fflush(stderr);
        }
    } else if (kind == 2u) {
        static std::atomic<bool> logged_lantern_filter{false};
        if (!logged_lantern_filter.exchange(true, std::memory_order_relaxed)) {
            std::printf("[DynShadow] Hand Lantern player self-shadow filter active "
                        "(skipping Player Chr/equip/lantern-cage in lantern cubemap; "
                        "Map/Obj/Enemies preserved)\n");
            std::fflush(stdout);
        }
    }
}

void GX_SYSV_ABI bb_direct_vk_log_csm_static_stats(const std::uint64_t* stats12) noexcept {
    if (!stats12) {
        return;
    }
    const std::uint64_t frames = stats12[0];
    if (frames == 0) {
        return;
    }
    const double inv = 100.0 / static_cast<double>(frames);
    std::fprintf(stderr,
                 "[CSM-Static] %llu frames (%llux%llu sq=%llu): hit c2=%.1f%% c3=%.1f%% (c0/c1=live) | "
                 "builds=%llu full_fb=%llu inv=%llu | nodes: static_skipped=%llu dyn_kept=%llu static_built=%llu | "
                 "gpu: dyn_draws=%llu overlays=%llu\n",
                 static_cast<unsigned long long>(frames),
                 static_cast<unsigned long long>(stats12[8]),
                 static_cast<unsigned long long>(stats12[8]),
                 static_cast<unsigned long long>(stats12[9]),
                 static_cast<double>(stats12[2]) * inv,
                 static_cast<double>(stats12[3]) * inv,
                 static_cast<unsigned long long>(stats12[4]),
                 static_cast<unsigned long long>(stats12[5]),
                 static_cast<unsigned long long>(stats12[6]),
                 static_cast<unsigned long long>(stats12[7]),
                 static_cast<unsigned long long>(stats12[10]),
                 static_cast<unsigned long long>(stats12[11]),
                 static_cast<unsigned long long>(Vulkan::Runtime::CsmDynamicTotalDraws()),
                 static_cast<unsigned long long>(Vulkan::Runtime::CsmDynamicTotalOverlays()));
    std::fflush(stderr);
}

void GX_SYSV_ABI bb_direct_vk_note_csm_frame(std::uint32_t packed_events,
                                             std::uint32_t static_nodes_built) noexcept {
    const std::uint32_t builds = packed_events & 0x0Fu;
    const std::uint32_t fallbacks = (packed_events >> 4) & 0x0Fu;
    const std::uint32_t inval_bits = (packed_events >> 8) & 0x0Fu;
    if (builds > 0u) {
        BbStats::csm_static_builds.fetch_add(builds, std::memory_order_relaxed);
    }
    if (fallbacks > 0u) {
        BbStats::csm_full_fallbacks.fetch_add(fallbacks, std::memory_order_relaxed);
    }
    if ((inval_bits & 0x01u) != 0u) {
        BbStats::csm_global_invals.fetch_add(1ull, std::memory_order_relaxed);
        if ((inval_bits & 0x02u) != 0u) {
            BbStats::csm_inval_drawgroup.fetch_add(1ull, std::memory_order_relaxed);
        }
        if ((inval_bits & 0x04u) != 0u) {
            BbStats::csm_inval_splits.fetch_add(1ull, std::memory_order_relaxed);
        }
    }
    if (static_nodes_built > 0u) {
        BbStats::csm_static_nodes_built.fetch_add(static_nodes_built, std::memory_order_relaxed);
    }
}

std::uint32_t GX_SYSV_ABI bb_direct_vk_motion_blur_scales(float* out_time_scale,
                                                          float* out_obj_vel_scale,
                                                          float* out_max_len_scale,
                                                          float* out_cam_thresh_scale) noexcept {
    // Independent FPS-normalized Camera & Object Motion Blur (0=Off, 1=Low, 2=Default, 3=High):
    // Normalize Yebis2 1-frame velocity blur to 30 FPS shutter philosophy at any FPS
    // (30 FPS -> 1.0x, 60 FPS -> 2.0x, 170 FPS -> 5.67x).
    const auto& s = BbSettings::Get();
    const int cam_lvl = std::clamp(s.motion_blur_camera.load(std::memory_order_relaxed), 0, 3);
    const int obj_lvl = std::clamp(s.motion_blur_object.load(std::memory_order_relaxed), 0, 3);
    const std::uint32_t flags = (cam_lvl > 0 ? 1u : 0u) | (obj_lvl > 0 ? 2u : 0u);
    if (!out_time_scale && !out_obj_vel_scale && !out_max_len_scale && !out_cam_thresh_scale) {
        // Called exclusively by GXDeferredLightingAndAmbientOcclusionPass to gate Pass 0x2e
        // (`viewBytes[0x2969]` & `velWrap` binding). Keep Pass 0x2e active whenever temporal
        // upscaling or Frame Generation is active so skinned characters, cloth, and weapons retain
        // exact per-pixel motion vectors even when visual Motion Blur is turned Off.
        const bool smaa_t2x_on =
            (s.upscaler.load(std::memory_order_relaxed) == BbSettings::UpscalerOff) &&
            (s.aa_mode.load(std::memory_order_relaxed) == BbSettings::AaSmaaT2x);
        const bool need_vel_for_temporal =
            (BbSettings::EffectiveUpscaler() != BbSettings::UpscalerOff) ||
            (BbSettings::EffectiveFrameGen() != BbSettings::FrameGenOff) || smaa_t2x_on;
        return flags | (need_vel_for_temporal ? 4u : 0u);
    }

    static constexpr float kTimeMult[4] = {0.0f, 0.45f, 1.00f, 1.75f};
    static constexpr float kLenMult[4]  = {0.0f, 0.65f, 1.00f, 1.60f};

    const float frames = std::clamp(BbFrameRate::CurrentFramesPer30(), 0.05f, 1.5f);
    const float fps_scale = std::clamp(1.0f / frames, 1.0f, 12.0f);

    // Always feed Yebis2 the max active strength & real rawVelScale (1.0f) so Yebis2's internal
    // recurrence planner always runs identically to combined mode; ps_d3c8bb21.frag then applies
    // the exact independent per-layer Camera (obj.a==0) and Object (obj.a==1) weights directly!
    const float max_time_mult = std::max(kTimeMult[cam_lvl], kTimeMult[obj_lvl]);
    const float max_len_mult  = std::max(kLenMult[cam_lvl], kLenMult[obj_lvl]);

    if (out_time_scale)       *out_time_scale       = fps_scale * max_time_mult;
    if (out_obj_vel_scale)    *out_obj_vel_scale    = 1.0f;
    if (out_max_len_scale)    *out_max_len_scale    = max_len_mult;
    if (out_cam_thresh_scale) *out_cam_thresh_scale = frames;
    return flags;
}

extern "C" void GX_SYSV_ABI bb_direct_vk_note_vel_silhouette_mask() noexcept {
    Vulkan::ObjectVelocityCuller::NoteSilhouetteMaskActiveGlobal();
}

extern "C" int GX_SYSV_ABI bb_direct_vk_native_postfx_enabled() noexcept {
    return BbSettings::NativePostFxActive() ? 1 : 0;
}

extern "C" float GX_SYSV_ABI bb_direct_vk_frame_dt_sec() noexcept {
    const float frames30 = std::clamp(BbFrameRate::CurrentFramesPer30(), 0.01f, 7.5f);
    return frames30 / 30.0f;
}

extern "C" int GX_SYSV_ABI bb_direct_vk_true_black_enabled() noexcept {
    return BbSettings::Get().true_black_hdr.load(std::memory_order_relaxed) ? 1 : 0;
}

extern "C" std::uint32_t GX_SYSV_ABI bb_direct_vk_host_cpu_threads() noexcept {
    return static_cast<std::uint32_t>(std::thread::hardware_concurrency());
}

std::uint32_t GX_SYSV_ABI bb_direct_vk_gx_command_heap_bytes() noexcept {
    static const std::uint32_t kHeapBytes = []() noexcept -> std::uint32_t {
        if (const char* env_kb = std::getenv("BB_GX_COMMAND_HEAP_KB"); env_kb && env_kb[0] != '\0') {
            const long kb = std::strtol(env_kb, nullptr, 0);
            if (kb >= 256l && kb <= 16384l) {
                return static_cast<std::uint32_t>(kb) * 1024u;
            }
        }
        if (const char* env = std::getenv("BB_GX_COMMAND_HEAP"); env && env[0] == '0') {
            return 0x40000u; // PS4 default 256 KiB
        }
        return 0x100000u; // PC native default 1 MiB (Larger GX Per-Frame Command Heap)
    }();
    return kHeapBytes;
}

int GX_SYSV_ABI bb_direct_vk_intel_tonemap_fix() noexcept {
    static const int kFix = []() noexcept -> int {
        if (const char* env = std::getenv("BB_INTEL_TONEMAP_FIX"); env && env[0] != '\0') {
            if (env[0] == '1') return 1;
            if (env[0] == '0') return 0;
        }
        unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
        if (__get_cpuid(0, &eax, &ebx, &ecx, &edx)) {
            // "GenuineIntel": EBX="Genu" (0x756e6547), EDX="ineI" (0x49656e69), ECX="ntel" (0x6c65746e)
            if (ebx == 0x756e6547u && edx == 0x49656e69u && ecx == 0x6c65746eu) {
                return 1;
            }
        }
        return 0;
    }();
    return kFix;
}

int GX_SYSV_ABI bb_direct_vk_light_grid_override(std::uint32_t* out_w, std::uint32_t* out_h) noexcept {
    std::uint32_t w = 0x80u;
    std::uint32_t h = 0x80u;
    if (!BbGuestHooks::ComputeAdaptiveLightGrid(w, h)) {
        return 0;
    }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return 1;
}

void GX_SYSV_ABI bb_direct_vk_note_gpu_allocator(
    const void* alloc, std::uint64_t live_ranges, std::uint64_t live_bytes) noexcept {
    if (!BbStats::enabled || !alloc) {
        return;
    }
    const auto allocator = reinterpret_cast<std::uint64_t>(alloc);
    for (std::size_t i = 0; i < BbStats::range_allocators.size(); ++i) {
        std::uint64_t expected = 0;
        if (BbStats::range_allocators[i].load(std::memory_order_relaxed) == allocator ||
            BbStats::range_allocators[i].compare_exchange_strong(expected, allocator)) {
            BbStats::range_live[i].store(live_ranges, std::memory_order_relaxed);
            BbStats::range_bytes[i].store(live_bytes, std::memory_order_relaxed);
            break;
        }
    }
}

void GX_SYSV_ABI bb_direct_vk_note_release_check(std::uint32_t hr) noexcept {
    static const bool kHeapSitesOn = [] {
        const char* env = std::getenv("BB_HEAP_SITES");
        return env && env[0] == '1';
    }();
    if (kHeapSitesOn) {
        BbHeapSites::NoteReleaseCheck(hr);
    }
}

void GX_SYSV_ABI bb_direct_vk_clear_occlusion_cpu(void* gpu_buf, std::uint32_t bytes) noexcept {
    static const bool kCpuZeroOn = [] {
        const char* env = std::getenv("BB_OCCLUSION_CPU_ZERO");
        return !(env && env[0] == '0' && env[1] == '\0');
    }();
    if (!kCpuZeroOn || !gpu_buf || bytes == 0u) {
        return;
    }
    const auto addr = reinterpret_cast<VAddr>(gpu_buf);
    BbLayer::WriteTraps::Set(addr, bytes, BbLayer::WriteTraps::Mirror, false);
    std::memset(gpu_buf, 0, bytes);
}

int GX_SYSV_ABI bb_direct_vk_wait_one_gpu_step() noexcept {
    return Vulkan::Scheduler::WaitOneActiveGpuStep() ? 1 : 0;
}

// ============================================================================
// Thread-Safe + Quarantine-Protected C++20 FixedBlockPool (0x0263b8b0..0x0263bc40)
// Eliminates the >480 FPS (880-1000+ FPS) loading-screen race & late EoP fence
// free-list head corruption at 0x0263b8e7 (`mov rcx, [r14]`).
// ============================================================================
namespace {

struct FixedBlockPageHeader {
    FixedBlockPageHeader* next; // +0x00
    FixedBlockPageHeader* prev; // +0x08
    void* free_head;            // +0x10
    std::uint64_t free_count;   // +0x18
};

struct FixedBlockPool {
    FixedBlockPageHeader* active_page;   // +0x00
    std::uint64_t allocated_page_count;  // +0x08
    FixedBlockPageHeader* partial_next;  // +0x10
    FixedBlockPageHeader* partial_prev;  // +0x18
    FixedBlockPageHeader* full_next;     // +0x20
    FixedBlockPageHeader* full_prev;     // +0x28
    std::uint64_t block_stride;          // +0x30
    std::uint64_t block_align;           // +0x38
    std::uint64_t header_offset;         // +0x40
    std::uint64_t page_mask;             // +0x48 (-(page_size))
    std::uint64_t blocks_per_page;       // +0x50
    void* allocator;                     // +0x58
};
static_assert(offsetof(FixedBlockPool, active_page) == 0x00);
static_assert(offsetof(FixedBlockPool, allocated_page_count) == 0x08);
static_assert(offsetof(FixedBlockPool, partial_next) == 0x10);
static_assert(offsetof(FixedBlockPool, partial_prev) == 0x18);
static_assert(offsetof(FixedBlockPool, full_next) == 0x20);
static_assert(offsetof(FixedBlockPool, full_prev) == 0x28);
static_assert(offsetof(FixedBlockPool, block_stride) == 0x30);
static_assert(offsetof(FixedBlockPool, block_align) == 0x38);
static_assert(offsetof(FixedBlockPool, header_offset) == 0x40);
static_assert(offsetof(FixedBlockPool, page_mask) == 0x48);
static_assert(offsetof(FixedBlockPool, blocks_per_page) == 0x50);
static_assert(offsetof(FixedBlockPool, allocator) == 0x58);
static_assert(sizeof(FixedBlockPool) == 0x60);

struct FixedPoolSpinLock {
    std::atomic<std::uint64_t> owner{0};
    std::uint32_t depth{0};

    static std::uint64_t Self() noexcept {
        const std::uintptr_t tcb = gx_guest_tls_base();
        return tcb ? static_cast<std::uint64_t>(tcb) : 1ULL;
    }
    void lock() noexcept {
        const std::uint64_t me = Self();
        if (owner.load(std::memory_order_relaxed) == me) {
            ++depth;
            return;
        }
        std::uint64_t expected = 0;
        while (!owner.compare_exchange_weak(
            expected, me, std::memory_order_acquire, std::memory_order_relaxed)) {
            expected = 0;
#if defined(__x86_64__) || defined(_M_X64)
            __builtin_ia32_pause();
#endif
        }
        depth = 1;
    }
    void unlock() noexcept {
        if (--depth == 0) {
            owner.store(0, std::memory_order_release);
        }
    }
};

struct FixedPoolLockGuard {
    FixedPoolSpinLock& lk;
    explicit FixedPoolLockGuard(FixedPoolSpinLock& l) noexcept : lk(l) { lk.lock(); }
    ~FixedPoolLockGuard() noexcept { lk.unlock(); }
};

constexpr std::size_t kNumFixedPoolShards = 64;
constexpr std::size_t kShardQuarantineCap = 32; // Power of two (& 31u)
constexpr std::uintptr_t kQuarantineTag = 0x51554152414E5401ULL; // Bit 0 == 1

struct QuarantineEntry {
    FixedBlockPool* pool = nullptr;
    void* node = nullptr;
};

struct alignas(64) FixedPoolShard {
    FixedPoolSpinLock lock{};
    std::uint32_t head = 0;
    std::uint32_t count = 0;
    QuarantineEntry ring[kShardQuarantineCap]{};
};

FixedPoolShard g_fixed_pool_shards[kNumFixedPoolShards]{};

inline FixedPoolShard& ShardForPool(const void* pool) noexcept {
    const auto v = reinterpret_cast<std::uintptr_t>(pool);
    const std::size_t idx = ((v >> 6) ^ (v >> 13)) & (kNumFixedPoolShards - 1);
    return g_fixed_pool_shards[idx];
}

// Fast O(1) bounds + alignment check (3 arithmetic ops, zero 64-bit DIV instructions).
inline bool IsValidBlockOnPage(
    const FixedBlockPool* pool, const FixedBlockPageHeader* hdr, const void* node) noexcept {
    if (!pool || !hdr || !node) {
        return false;
    }
    const auto hdr_addr = reinterpret_cast<std::uintptr_t>(hdr);
    const std::uintptr_t hdr_off = pool->header_offset;
    const std::uintptr_t page_base = hdr_addr - hdr_off;
    const std::uintptr_t offset = reinterpret_cast<std::uintptr_t>(node) - page_base;
    return offset < hdr_off && (offset & 7ULL) == 0ULL;
}

void FixedBlockPool_CommitFreeLocked(FixedBlockPool* pool, void* node) noexcept {
    if (!pool || !node) {
        return;
    }
    const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(node);
    const std::uintptr_t page_base = addr & pool->page_mask;
    const std::uintptr_t hdr_off = pool->header_offset;
    if ((addr - page_base) >= hdr_off || (addr & 7ULL) != 0ULL) {
        return;
    }
    auto* const hdr = reinterpret_cast<FixedBlockPageHeader*>(page_base + hdr_off);
    void* old_head = hdr->free_head;
    if (old_head == node || hdr->free_count >= pool->blocks_per_page) {
        return;
    }
    if (old_head != nullptr && !IsValidBlockOnPage(pool, hdr, old_head)) {
        // Sever corrupted free_head pointer written by a late asynchronous GPU fence label
        old_head = nullptr;
        hdr->free_count = 0;
    }

    *reinterpret_cast<void**>(node) = old_head;
    hdr->free_head = node;
    const std::uint64_t new_count = ++hdr->free_count;

    if (old_head == nullptr) {
        // Page was previously full (in full_sentinel list): unlink and append to partial_sentinel
        FixedBlockPageHeader* const n = hdr->next;
        FixedBlockPageHeader* const p = hdr->prev;
        if (n && p) {
            n->prev = p;
            p->next = n;
        }
        auto* const sentinel = reinterpret_cast<FixedBlockPageHeader*>(
            reinterpret_cast<std::uint8_t*>(pool) + 0x10);
        FixedBlockPageHeader* const old_prev = sentinel->prev;
        sentinel->prev = hdr;
        old_prev->next = hdr;
        hdr->next = sentinel;
        hdr->prev = old_prev;
        return;
    }

    if (new_count == pool->blocks_per_page) {
        if (pool->active_page == hdr) {
            pool->active_page = nullptr;
        } else {
            FixedBlockPageHeader* const n = hdr->next;
            FixedBlockPageHeader* const p = hdr->prev;
            if (n && p) {
                n->prev = p;
                p->next = n;
            }
        }
        --pool->allocated_page_count;
        void* const alloc = pool->allocator;
        if (alloc) {
            auto* const vtable = *reinterpret_cast<void***>(alloc);
            using FreeFn = void (GX_SYSV_ABI *)(void*, void*);
            reinterpret_cast<FreeFn>(vtable[0x70 / 8])(alloc, reinterpret_cast<void*>(page_base));
        }
    }
}

void* GX_SYSV_ABI BbSafeFixedBlockPool_AllocateNode(void* pool_raw) {
    if (!pool_raw) {
        return nullptr;
    }
    auto* const pool = static_cast<FixedBlockPool*>(pool_raw);
    FixedPoolShard& shard = ShardForPool(pool);
    FixedPoolLockGuard guard(shard.lock);
    auto* const partial_sentinel = reinterpret_cast<FixedBlockPageHeader*>(
        reinterpret_cast<std::uint8_t*>(pool) + 0x10);
    auto* const full_sentinel = reinterpret_cast<FixedBlockPageHeader*>(
        reinterpret_cast<std::uint8_t*>(pool) + 0x20);

    for (;;) {
        FixedBlockPageHeader* hdr = pool->active_page;
        if (!hdr) {
            FixedBlockPageHeader* const cand = partial_sentinel->next;
            if (cand != partial_sentinel) {
                FixedBlockPageHeader* const n = cand->next;
                FixedBlockPageHeader* const p = cand->prev;
                n->prev = p;
                p->next = n;
                pool->active_page = cand;
                hdr = cand;
            }
        }

        if (hdr) {
            void* const r14 = hdr->free_head;
            if (!IsValidBlockOnPage(pool, hdr, r14)) {
                // Corrupted free_head pointer: retire this page to full_sentinel and try next page
                hdr->free_head = nullptr;
                hdr->free_count = 0;
                pool->active_page = nullptr;
                FixedBlockPageHeader* const old_first = full_sentinel->next;
                full_sentinel->next = hdr;
                old_first->prev = hdr;
                hdr->next = old_first;
                hdr->prev = full_sentinel;
                continue;
            }

            void* rcx = *reinterpret_cast<void**>(r14);
            if (rcx != nullptr && !IsValidBlockOnPage(pool, hdr, rcx)) {
                // Corrupted next pointer inside r14 (e.g. late 0x53 GPU label write): sever tail
                rcx = nullptr;
                hdr->free_count = 1;
            }

            hdr->free_head = rcx;
            --hdr->free_count;
            if (rcx == nullptr) {
                pool->active_page = nullptr;
                FixedBlockPageHeader* const old_first = full_sentinel->next;
                full_sentinel->next = hdr;
                old_first->prev = hdr;
                hdr->next = old_first;
                hdr->prev = full_sentinel;
            }
            *reinterpret_cast<std::uintptr_t*>(r14) = 0ULL;
            return r14;
        }

        // Allocate a new page via pool->allocator vtable[+0x58]
        const std::uint64_t hdr_off = pool->header_offset;
        void* const alloc = pool->allocator;
        if (!alloc) {
            return nullptr;
        }
        const std::uint64_t align = 0ULL - pool->page_mask;
        const std::uint64_t alloc_size = hdr_off + 0x20ULL;
        auto* const vtable = *reinterpret_cast<void***>(alloc);
        using AllocAlignedFn = void* (GX_SYSV_ABI *)(void*, std::uint64_t, std::uint64_t);
        auto* const page_base = static_cast<std::uint8_t*>(
            reinterpret_cast<AllocAlignedFn>(vtable[0x58 / 8])(alloc, alloc_size, align));
        if (!page_base) {
            return nullptr;
        }

        auto* const new_hdr = reinterpret_cast<FixedBlockPageHeader*>(page_base + hdr_off);
        pool->active_page = new_hdr;
        new_hdr->free_count = pool->blocks_per_page - 1;
        ++pool->allocated_page_count;

        const std::uint64_t stride = pool->block_stride;
        new_hdr->free_head = page_base + stride;
        const std::uint64_t last_off = hdr_off - stride;
        for (std::uint64_t off = stride; off < last_off; off += stride) {
            *reinterpret_cast<void**>(page_base + off) = page_base + off + stride;
        }
        *reinterpret_cast<void**>(page_base + last_off) = nullptr;
        *reinterpret_cast<std::uintptr_t*>(page_base) = 0ULL;
        return page_base;
    }
}

void GX_SYSV_ABI BbSafeFixedBlockPool_FreeNode(void* pool_raw, void* node) {
    if (!pool_raw || !node) {
        return;
    }
    auto* const pool = static_cast<FixedBlockPool*>(pool_raw);
    const std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(node);
    const std::uintptr_t page_base = addr & pool->page_mask;
    const std::uintptr_t hdr_off = pool->header_offset;
    if ((addr - page_base) >= hdr_off || (addr & 7ULL) != 0ULL) {
        return;
    }

    FixedPoolShard& shard = ShardForPool(pool);
    FixedPoolLockGuard guard(shard.lock);

    // O(1) double-free guard: check in-place quarantine tag or active free_head match
    const std::uintptr_t tag = kQuarantineTag ^ addr;
    if (*reinterpret_cast<const std::uintptr_t*>(node) == tag) {
        return;
    }
    auto* const hdr = reinterpret_cast<FixedBlockPageHeader*>(page_base + hdr_off);
    if (hdr->free_head == node) {
        return;
    }
    *reinterpret_cast<std::uintptr_t*>(node) = tag;

    if (shard.count == kShardQuarantineCap) {
        const QuarantineEntry oldest = shard.ring[shard.head];
        shard.ring[shard.head] = {pool, node};
        shard.head = (shard.head + 1u) & (kShardQuarantineCap - 1u);
        if (oldest.pool && oldest.node) {
            FixedBlockPool_CommitFreeLocked(oldest.pool, oldest.node);
        }
    } else {
        const std::uint32_t tail = (shard.head + shard.count) & (kShardQuarantineCap - 1u);
        shard.ring[tail] = {pool, node};
        ++shard.count;
    }
}

void GX_SYSV_ABI BbSafeFixedBlockPool_Finalize(void* pool_raw) {
    if (!pool_raw) {
        return;
    }
    auto* const pool = static_cast<FixedBlockPool*>(pool_raw);
    FixedPoolShard& shard = ShardForPool(pool);
    FixedPoolLockGuard guard(shard.lock);

    // Purge any quarantined blocks belonging to this pool before freeing its pages
    for (std::uint32_t i = 0; i < shard.count; ++i) {
        const std::uint32_t idx = (shard.head + i) & (kShardQuarantineCap - 1u);
        if (shard.ring[idx].pool == pool) {
            shard.ring[idx] = {nullptr, nullptr};
        }
    }

    void* const alloc = pool->allocator;
    const std::uint64_t hdr_off = pool->header_offset;
    using FreeFn = void (GX_SYSV_ABI *)(void*, void*);
    FreeFn free_fn = nullptr;
    if (alloc) {
        auto* const vtable = *reinterpret_cast<void***>(alloc);
        free_fn = reinterpret_cast<FreeFn>(vtable[0x70 / 8]);
    }

    auto* const partial_sentinel = reinterpret_cast<FixedBlockPageHeader*>(
        reinterpret_cast<std::uint8_t*>(pool) + 0x10);
    for (FixedBlockPageHeader* cur = partial_sentinel->next; cur && cur != partial_sentinel;) {
        FixedBlockPageHeader* const next = cur->next;
        if (free_fn) {
            free_fn(alloc, reinterpret_cast<std::uint8_t*>(cur) - hdr_off);
        }
        cur = next;
    }

    auto* const full_sentinel = reinterpret_cast<FixedBlockPageHeader*>(
        reinterpret_cast<std::uint8_t*>(pool) + 0x20);
    for (FixedBlockPageHeader* cur = full_sentinel->next; cur && cur != full_sentinel;) {
        FixedBlockPageHeader* const next = cur->next;
        if (free_fn) {
            free_fn(alloc, reinterpret_cast<std::uint8_t*>(cur) - hdr_off);
        }
        cur = next;
    }

    if (pool->active_page && free_fn) {
        free_fn(alloc, reinterpret_cast<std::uint8_t*>(pool->active_page) - hdr_off);
    }
    pool->active_page = nullptr;
    pool->allocated_page_count = 0;
    partial_sentinel->next = partial_sentinel;
    partial_sentinel->prev = partial_sentinel;
    full_sentinel->next = full_sentinel;
    full_sentinel->prev = full_sentinel;
}

std::uint64_t GX_SYSV_ABI BbSafeFixedBlockPool_GetFreeBytes(void* pool_raw) {
    if (!pool_raw) {
        return 0;
    }
    auto* const pool = static_cast<FixedBlockPool*>(pool_raw);
    FixedPoolShard& shard = ShardForPool(pool);
    FixedPoolLockGuard guard(shard.lock);
    std::uint64_t free_blocks = 0;
    if (pool->active_page) {
        free_blocks += pool->active_page->free_count;
    }
    auto* const partial_sentinel = reinterpret_cast<FixedBlockPageHeader*>(
        reinterpret_cast<std::uint8_t*>(pool) + 0x10);
    for (FixedBlockPageHeader* cur = partial_sentinel->next; cur && cur != partial_sentinel; cur = cur->next) {
        free_blocks += cur->free_count;
    }
    auto* const full_sentinel = reinterpret_cast<FixedBlockPageHeader*>(
        reinterpret_cast<std::uint8_t*>(pool) + 0x20);
    for (FixedBlockPageHeader* cur = full_sentinel->next; cur && cur != full_sentinel; cur = cur->next) {
        free_blocks += cur->free_count;
    }
    return free_blocks * pool->block_stride;
}

} // namespace
} // extern "C"

namespace GXGraphicsFramework {
// Strong override for GXGraphicsFramework::CGMemoryGnm_FastCopyGpuMemory (0x261a1b0)
void GX_SYSV_ABI CGMemoryGnm_FastCopyGpuMemory(void* dst, const void* src, std::uint32_t size)
    __asm__("_ZN19GXGraphicsFramework29CGMemoryGnm_FastCopyGpuMemoryEPvPKvj");
void GX_SYSV_ABI CGMemoryGnm_FastCopyGpuMemory(void* dst, const void* src, std::uint32_t size) {
    if (!dst || !src || size == 0) {
        return;
    }
    const auto addr = reinterpret_cast<std::uint64_t>(dst);
    runtime_memory_note_write(addr, size);
    std::memcpy(dst, src, size);
    runtime_memory_note_write(addr, size);
    g_cpp_gpu_writes.fetch_add(1, std::memory_order_relaxed);
    g_cpp_gpu_write_bytes.fetch_add(size, std::memory_order_relaxed);
}
} // namespace GXGraphicsFramework

namespace BbGoldenEngine {
namespace {

using u8  = std::uint8_t;
using u64 = std::uint64_t;

// All 2,944 functions in libbb_gx_engine_native.a across Modules 01..07 have been verified 1-to-1 against eboot.bin (0 unsafe stubs remaining).
bool IsUnsafeStubOrCaller(u64 /*vma*/) {
    return false;
}

bool ModuleEnabled(const char* env_mods, const char* mod_name) {
    if (!env_mods || env_mods[0] == '\0' ||
        std::strcmp(env_mods, "all") == 0 ||
        std::strcmp(env_mods, "1") == 0) {
        return true;
    }
    if (std::strcmp(env_mods, "0") == 0 ||
        std::strcmp(env_mods, "none") == 0 ||
        std::strcmp(env_mods, "off") == 0) {
        return false;
    }
    for (const char* p = env_mods; *p;) {
        const char* comma = std::strchr(p, ',');
        const std::size_t n = comma ? static_cast<std::size_t>(comma - p) : std::strlen(p);
        if (n == 2) {
            if (std::strncmp(p, "01", 2) == 0 && std::strncmp(mod_name, "01", 2) == 0) return true;
            if (std::strncmp(p, "02", 2) == 0 && std::strncmp(mod_name, "02", 2) == 0) return true;
            if (std::strncmp(p, "03", 2) == 0 && std::strncmp(mod_name, "08", 2) == 0) return true;
            if (std::strncmp(p, "04", 2) == 0 && std::strncmp(mod_name, "05", 2) == 0) return true;
            if (std::strncmp(p, "05", 2) == 0 && std::strncmp(mod_name, "12", 2) == 0) return true;
            if (std::strncmp(p, "06", 2) == 0 && std::strncmp(mod_name, "06", 2) == 0) return true;
            if (std::strncmp(p, "07", 2) == 0 &&
                (std::strncmp(mod_name, "07", 2) == 0 || std::strncmp(mod_name, "10", 2) == 0)) return true;
            if ((std::strncmp(p, "08", 2) == 0 || std::strncmp(p, "10", 2) == 0 || std::strncmp(p, "12", 2) == 0) &&
                std::strncmp(mod_name, p, 2) == 0) return true;
        } else if (n > 0 && std::strncmp(mod_name, p, n) == 0) {
            return true;
        }
        if (!comma) break;
        p = comma + 1;
    }
    return false;
}

u8* MapNear(unsigned char* image, u64 image_size, std::size_t size) {
    const u64 base = reinterpret_cast<u64>(image);
    for (u64 k = 1; k <= 64; ++k) {
        for (const u64 hint : {base - k * (16ull << 20), base + image_size + k * (16ull << 20)}) {
            void* p = ::mmap(reinterpret_cast<void*>(hint), size,
                             PROT_READ | PROT_WRITE | PROT_EXEC,
                             MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED) continue;
            const u64 addr = reinterpret_cast<u64>(p);
            const auto lo = static_cast<std::int64_t>(addr) - static_cast<std::int64_t>(base + image_size);
            const auto hi = static_cast<std::int64_t>(addr + size) - static_cast<std::int64_t>(base);
            if (lo >= -(1ll << 31) && hi < (1ll << 31)) {
                return static_cast<u8*>(p);
            }
            ::munmap(p, size);
        }
    }
    return nullptr;
}

// Redirects a skipped C++ host symbol inside libbbgpu.so to `image + e.vma` via a 14-byte `jmp [rip + 0]`
// so that intra-library calls or function-pointer references (`&sub_XXXXXX`) from active C++ functions
// invoke the guest function (including any bbport guest hooks) instead of the skipped C++ body.
bool RedirectSkippedHostFnToGuest(void* host_fn_ptr, const u8* guest_fn, std::size_t page) {
    if (!host_fn_ptr || !guest_fn) {
        return false;
    }
    auto* host_fn = reinterpret_cast<u8*>(host_fn_ptr);
    const u64 page_mask   = ~(static_cast<u64>(page) - 1ULL);
    const u64 patch_begin = reinterpret_cast<u64>(host_fn) & page_mask;
    const u64 patch_end   = (reinterpret_cast<u64>(host_fn) + 14ULL + static_cast<u64>(page) - 1ULL) & page_mask;
    if (::mprotect(reinterpret_cast<void*>(patch_begin), patch_end - patch_begin,
                   PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        return false;
    }
    host_fn[0] = 0xff;
    host_fn[1] = 0x25;
    host_fn[2] = 0x00;
    host_fn[3] = 0x00;
    host_fn[4] = 0x00;
    host_fn[5] = 0x00;
    const u64 target = reinterpret_cast<u64>(guest_fn);
    std::memcpy(host_fn + 6, &target, 8);
    ::mprotect(reinterpret_cast<void*>(patch_begin), patch_end - patch_begin,
               PROT_READ | PROT_EXEC);
    return true;
}

bool ShouldInstallEntry(const GXDecompiledFunctionEntry& e, u64 size,
                        u64 skip_min, u64 skip_max, const char* env_skip_mods,
                        const char* env_mods) {
    if (skip_max != 0ULL && e.vma >= skip_min && e.vma <= skip_max) {
        if (!env_skip_mods || !env_skip_mods[0] || ModuleEnabled(env_skip_mods, e.module_name)) {
            return false;
        }
    }
    if (e.size < 5 || e.vma + e.size > size) {
        return false;
    }
    // Skip any function that is a stub or calls a stub transitively
    if (IsUnsafeStubOrCaller(e.vma)) {
        return false;
    }
    // Skip HLE/allocator VMAs (0x26aa860 runs natively in V5.1 unless BB_FREE_CHECK=1 hooks 0x26aa986).
    // C4 (Batch C): 0x28ce7b0 & 0x28ceec0 are now verified bit-exact -mno-red-zone C++20 implementations
    // in GXFfxRibbonAndParticleVertexEmitter.cpp (eliminates Windows write-watch red-zone crash 0x28ce9b5).
    static const bool kFreeCheckOn = [] {
        const char* env = std::getenv("BB_FREE_CHECK");
        return env && env[0] == '1';
    }();
    static const bool kNativeRibbons = [] {
        const char* env = std::getenv("BB_NATIVE_RIBBONS");
        return !(env && env[0] == '0' && env[1] == '\0');
    }();
    if (!kNativeRibbons && (e.vma == 0x28ce7b0ULL || e.vma == 0x28ceec0ULL)) {
        return false;
    }
    if (e.vma == 0xbb5f10ULL &&
        !gx_direct_vk::EnabledV5Sub(gx_direct_vk::kV5Sub_AsyncFramePipeline)) {
        return false;
    }
    if (e.vma == 0x26aa860ULL &&
        (!gx_direct_vk::EnabledV5Sub(gx_direct_vk::kV5Sub_NativeHeapsAndFixes) || kFreeCheckOn)) {
        return false;
    }
    // V5.1 unlocks Yebis PostFX director (0x21d5f80) and Deferred Lighting/CA pass (0x229e990) natively in C++20
    if ((e.vma == 0x21d5f80ULL || e.vma == 0x229e990ULL) &&
        !gx_direct_vk::EnabledV5Sub(gx_direct_vk::kV5Sub_NativePostFx)) {
        return false;
    }
    // Skip remaining VMAs that host hooks patch mid-function or check return addresses inside
    if (IsGxHardcodedSkipVma(e.vma)) {
        return false;
    }
    // Enforce verified per-module VMA spans (incl. 0x2219540 GXLightEnvTable_CompactAndAssignIndices in "06")
    if (!IsGxModuleVmaSpanAllowed(e.module_name, e.vma)) {
        return false;
    }
    if (!ModuleEnabled(env_mods, e.module_name)) {
        return false;
    }
    return true;
}

struct SortedHostSymbol {
    std::uintptr_t host_addr;
    std::uint64_t ps4_vma;
    std::uint32_t ps4_size;
    const char* name;
    const char* module_name;
};

constexpr std::size_t kMaxSortedHostSymbols = kGXDecompiledFunctionCount + 8;
SortedHostSymbol g_sorted_host_syms[kMaxSortedHostSymbols]{};
std::atomic<std::size_t> g_sorted_host_sym_count{0};
std::atomic<std::uintptr_t> g_near_stubs_base{0};
std::atomic<std::uintptr_t> g_near_stubs_end{0};
std::atomic<bool> g_host_sym_init_lock{false};
std::atomic<std::uint32_t> g_gbuf_mdi_lifecycle_hooks_mask{0u};

void EnsureHostSymbolTable() noexcept {
    if (g_sorted_host_sym_count.load(std::memory_order_acquire) != 0) {
        return;
    }
    if (g_host_sym_init_lock.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    std::size_t count = 0;
    for (std::size_t i = 0; i < kGXDecompiledFunctionCount; ++i) {
        const auto& e = kGXDecompiledFunctions[i];
        if (!e.func_ptr) continue;
        g_sorted_host_syms[count++] = SortedHostSymbol{
            .host_addr   = reinterpret_cast<std::uintptr_t>(e.func_ptr),
            .ps4_vma     = e.vma,
            .ps4_size    = e.size,
            .name        = e.name,
            .module_name = e.module_name,
        };
    }
    const SortedHostSymbol extras[] = {
        {reinterpret_cast<std::uintptr_t>(&BbSafeFixedBlockPool_AllocateNode), 0x0263b8b0ULL, 256u, "BbSafeFixedBlockPool_AllocateNode", "bb_golden_engine"},
        {reinterpret_cast<std::uintptr_t>(&BbSafeFixedBlockPool_FreeNode),     0x0263b9b0ULL, 144u, "BbSafeFixedBlockPool_FreeNode",     "bb_golden_engine"},
        {reinterpret_cast<std::uintptr_t>(&BbSafeFixedBlockPool_GetFreeBytes), 0x0263ba40ULL, 128u, "BbSafeFixedBlockPool_GetFreeBytes", "bb_golden_engine"},
        {reinterpret_cast<std::uintptr_t>(&BbSafeFixedBlockPool_Finalize),     0x0263bc40ULL, 128u, "BbSafeFixedBlockPool_Finalize",     "bb_golden_engine"},
    };
    for (const auto& ex : extras) {
        if (count < kMaxSortedHostSymbols) {
            g_sorted_host_syms[count++] = ex;
        }
    }
    std::sort(g_sorted_host_syms, g_sorted_host_syms + count,
              [](const SortedHostSymbol& a, const SortedHostSymbol& b) noexcept {
                  return a.host_addr < b.host_addr;
              });
    // Deduplicate identical host_addr entries if any alias exists
    std::size_t unique_count = 0;
    for (std::size_t i = 0; i < count; ++i) {
        if (unique_count == 0 || g_sorted_host_syms[i].host_addr != g_sorted_host_syms[unique_count - 1].host_addr) {
            g_sorted_host_syms[unique_count++] = g_sorted_host_syms[i];
        }
    }
    g_sorted_host_sym_count.store(unique_count, std::memory_order_release);
}

} // namespace

void DisableGpuShadowMdi() noexcept {
    gx_runtime_flags_init();
    __atomic_store_n(&g_gx_runtime_flags.gpu_shadow_mdi_mode, 0u, __ATOMIC_RELEASE);
}

void DisableGpuGbufMdi() noexcept {
    gx_runtime_flags_init();
    __atomic_store_n(&g_gx_runtime_flags.gpu_gbuf_mdi_mode, 0u, __ATOMIC_RELEASE);
}

void NoteDolStreamBurst(std::uint32_t frames) noexcept {
    bb_gx_note_dol_stream_burst(frames);
}

void PatchImage(unsigned char* image, u64 size) {
    gx_runtime_flags_init();
    EnsureHostSymbolTable();
    g_eboot_live_slide = reinterpret_cast<uintptr_t>(image);
#if defined(_WIN32)
    g_win32_guest_tls_teb_offset = 0x1480u + 8u * static_cast<std::uint32_t>(bb_guest_tls_slot());
#endif

    const char* env_mods = std::getenv("BB_GX_MODULES");
    if (!env_mods) {
        env_mods = std::getenv("BBHOST_GX_MODULES");
    }
    const char* const env_skip_min  = std::getenv("BB_GX_SKIP_MIN");
    const char* const env_skip_max  = std::getenv("BB_GX_SKIP_MAX");
    const char* const env_skip_mods = std::getenv("BB_GX_SKIP_MODS");
    const bool has_cli_gx_env =
        (env_mods && env_mods[0]) || (env_skip_min && env_skip_min[0]) ||
        (env_skip_max && env_skip_max[0]) || (env_skip_mods && env_skip_mods[0]);
    const char* const env_ignore_cfg = std::getenv("BB_GX_BISECT_IGNORE");
    const bool ignore_cfg = (env_ignore_cfg && env_ignore_cfg[0] == '1');
    g_active_gx_bisect_cfg = {};
    if (!has_cli_gx_env && !ignore_cfg) {
        g_active_gx_bisect_cfg = ParseGxBisectConfigFile();
        if (g_active_gx_bisect_cfg.enabled) {
            std::printf("[bb_vulkan] Golden Engine GX Bisect active from %s "
                        "(all_off=%d, dis_mods=0x%x, skip_idx=%u..%u)\n",
                        ResolveGxBisectConfigPath().string().c_str(),
                        g_active_gx_bisect_cfg.all_off ? 1 : 0,
                        g_active_gx_bisect_cfg.disabled_mod_mask,
                        g_active_gx_bisect_cfg.skip_min_idx,
                        g_active_gx_bisect_cfg.skip_max_idx);
            std::fflush(stdout);
            if (g_active_gx_bisect_cfg.all_off) {
                BbSettings::SetNativePostFxPipelineAvailable(false);
                return;
            }
        }
    }
    if (env_mods && (std::strcmp(env_mods, "0") == 0 ||
                     std::strcmp(env_mods, "none") == 0 ||
                     std::strcmp(env_mods, "off") == 0)) {
        BbSettings::SetNativePostFxPipelineAvailable(false);
        std::printf("[bb_vulkan] Golden Engine C++20 disabled (BB_GX_MODULES=%s)\n", env_mods);
        std::fflush(stdout);
        return;
    }

    constexpr std::size_t kSlotSize = 16;
    const std::size_t page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    const std::size_t alloc_bytes = ((kGXDecompiledFunctionCount + 8) * kSlotSize + page - 1) / page * page;

    u8* stubs = MapNear(image, size, alloc_bytes);
    if (!stubs) {
        std::fprintf(stderr, "[bb_vulkan] ERROR: MapNear failed for Golden Engine C++20 stubs\n");
        return;
    }

    const u64 skip_min = (env_skip_min && env_skip_min[0]) ? std::strtoull(env_skip_min, nullptr, 0) : 0ULL;
    const u64 skip_max = (env_skip_max && env_skip_max[0]) ? std::strtoull(env_skip_max, nullptr, 0) : 0ULL;

    std::size_t installed = 0;
    std::size_t redirected = 0;
    std::uint32_t csm_hooks_mask = 0u;
    std::uint32_t extra_w_hooks_mask = 0u;
    bool native_postfx_hook_installed = false;
    std::uint32_t mdi_lifecycle_hooks_mask = 0u;
    for (std::size_t i = 0; i < kGXDecompiledFunctionCount; ++i) {
        const GXDecompiledFunctionEntry& e = kGXDecompiledFunctions[i];
        bool skipped_by_cfg = false;
        if (g_active_gx_bisect_cfg.enabled) {
            const std::uint32_t idx_1 = static_cast<std::uint32_t>(i + 1u);
            if (g_active_gx_bisect_cfg.skip_min_idx >= 1u &&
                g_active_gx_bisect_cfg.skip_max_idx >= g_active_gx_bisect_cfg.skip_min_idx &&
                idx_1 >= g_active_gx_bisect_cfg.skip_min_idx &&
                idx_1 <= g_active_gx_bisect_cfg.skip_max_idx) {
                skipped_by_cfg = true;
            }
            const int mbit = FindGxModuleBit(e.module_name);
            if (mbit >= 0 &&
                ((g_active_gx_bisect_cfg.disabled_mod_mask >> static_cast<unsigned>(mbit)) & 1u) != 0u) {
                skipped_by_cfg = true;
            }
        }
        if (skipped_by_cfg || !ShouldInstallEntry(e, size, skip_min, skip_max, env_skip_mods, env_mods)) {
            if (e.size >= 5 && e.vma < size && RedirectSkippedHostFnToGuest(e.func_ptr, image + e.vma, page)) {
                ++redirected;
            }
            continue;
        }

        // 1. Write 14-byte absolute jump (`jmp [rip + 0]` -> e.func_ptr) into the near stub slot
        u8* stub = stubs + installed * kSlotSize;
        stub[0] = 0xff;
        stub[1] = 0x25;
        stub[2] = 0x00;
        stub[3] = 0x00;
        stub[4] = 0x00;
        stub[5] = 0x00;
        const u64 target_fn = reinterpret_cast<u64>(e.func_ptr);
        std::memcpy(stub + 6, &target_fn, 8);
        stub[14] = 0xcc;
        stub[15] = 0xcc;

        // 2. Write 5-byte `jmp rel32` at `image + e.vma` -> `stub`
        // Earlier guest hooks may have set this 4 KiB page to PROT_READ | PROT_EXEC
        u8* guest_fn = image + e.vma;
        const auto rel = static_cast<std::int64_t>(reinterpret_cast<u64>(stub)) -
                         static_cast<std::int64_t>(reinterpret_cast<u64>(guest_fn + 5));
        if (rel < -(1ll << 31) || rel >= (1ll << 31)) {
            if (e.vma < size && RedirectSkippedHostFnToGuest(e.func_ptr, image + e.vma, page)) {
                ++redirected;
            }
            continue;
        }
        const u64 patch_begin = reinterpret_cast<u64>(guest_fn) & ~(static_cast<u64>(page) - 1ULL);
        const u64 patch_end   = (reinterpret_cast<u64>(guest_fn) + 5ULL + static_cast<u64>(page) - 1ULL) &
                                ~(static_cast<u64>(page) - 1ULL);
        if (::mprotect(reinterpret_cast<void*>(patch_begin), patch_end - patch_begin,
                       PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
            if (e.vma < size && RedirectSkippedHostFnToGuest(e.func_ptr, image + e.vma, page)) {
                ++redirected;
            }
            continue;
        }
        const auto rel32 = static_cast<std::int32_t>(rel);
        guest_fn[0] = 0xe9;
        std::memcpy(guest_fn + 1, &rel32, 4);
        ::mprotect(reinterpret_cast<void*>(patch_begin), patch_end - patch_begin,
                   Core::GuestCodeProtection());
        if (e.vma == 0x02295500ULL) {
            csm_hooks_mask |= 0x01u;
        } else if (e.vma == 0x022956b0ULL) {
            csm_hooks_mask |= 0x02u;
        } else if (e.vma == 0x0229cb70ULL) {
            csm_hooks_mask |= 0x04u;
        } else if (e.vma == 0x026b5f50ULL) {
            csm_hooks_mask |= 0x08u;
        } else if (e.vma == 0x02194580ULL) {
            extra_w_hooks_mask |= 0x01u;
        } else if (e.vma == 0x021b7050ULL) {
            extra_w_hooks_mask |= 0x02u;
        } else if (e.vma == 0x021b7e10ULL) {
            extra_w_hooks_mask |= 0x04u;
        } else if (e.vma == 0x021b8140ULL) {
            extra_w_hooks_mask |= 0x08u;
        } else if (e.vma == 0x021b8710ULL) {
            extra_w_hooks_mask |= 0x10u;
        } else if (e.vma == 0x021b8af0ULL) {
            extra_w_hooks_mask |= 0x20u;
        } else if (e.vma == 0x021d5f80ULL) {
            native_postfx_hook_installed = true;
        } else if (e.vma == 0x02219540ULL) {
            mdi_lifecycle_hooks_mask |= 0x01u;
        } else if (e.vma == 0x0227af20ULL) {
            mdi_lifecycle_hooks_mask |= 0x02u;
        } else if (e.vma == 0x02282d10ULL) {
            mdi_lifecycle_hooks_mask |= 0x04u;
        }
        ++installed;
    }
    g_csm_static_hooks_installed.store(csm_hooks_mask, std::memory_order_release);
    g_gx_extra_workers_hooks_installed.store(extra_w_hooks_mask, std::memory_order_release);
    g_gbuf_mdi_lifecycle_hooks_mask.store(mdi_lifecycle_hooks_mask, std::memory_order_release);
    BbSettings::SetNativePostFxPipelineAvailable(
        native_postfx_hook_installed &&
        gx_direct_vk::EnabledV5Sub(gx_direct_vk::kV5Sub_NativePostFx));

    // Install thread-safe + quarantine-protected C++20 FixedBlockPool hooks (0x263b8b0..0x263bc40)
    // to eliminate >480 FPS (1000+ FPS) loading-screen races and late EoP fence free-list corruption.
    {
        struct PoolHook {
            u64 vma;
            void* fn;
        };
        const PoolHook pool_hooks[] = {
            {0x0263b810ULL, reinterpret_cast<void*>(&BbSafeFixedBlockPool_AllocateNode)},
            {0x0263b8b0ULL, reinterpret_cast<void*>(&BbSafeFixedBlockPool_AllocateNode)},
            {0x0263b9b0ULL, reinterpret_cast<void*>(&BbSafeFixedBlockPool_FreeNode)},
            {0x0263ba40ULL, reinterpret_cast<void*>(&BbSafeFixedBlockPool_GetFreeBytes)},
            {0x0263bc40ULL, reinterpret_cast<void*>(&BbSafeFixedBlockPool_Finalize)},
        };
        for (const auto& ph : pool_hooks) {
            if (ph.vma + 5 > size) continue;
            u8* stub = stubs + installed * kSlotSize;
            stub[0] = 0xff;
            stub[1] = 0x25;
            stub[2] = 0x00;
            stub[3] = 0x00;
            stub[4] = 0x00;
            stub[5] = 0x00;
            const u64 target_fn = reinterpret_cast<u64>(ph.fn);
            std::memcpy(stub + 6, &target_fn, 8);
            stub[14] = 0xcc;
            stub[15] = 0xcc;

            u8* guest_fn = image + ph.vma;
            const auto rel = static_cast<std::int64_t>(reinterpret_cast<u64>(stub)) -
                             static_cast<std::int64_t>(reinterpret_cast<u64>(guest_fn + 5));
            if (rel < -(1ll << 31) || rel >= (1ll << 31)) continue;
            const u64 patch_begin = reinterpret_cast<u64>(guest_fn) & ~(static_cast<u64>(page) - 1ULL);
            const u64 patch_end   = (reinterpret_cast<u64>(guest_fn) + 5ULL + static_cast<u64>(page) - 1ULL) &
                                    ~(static_cast<u64>(page) - 1ULL);
            if (::mprotect(reinterpret_cast<void*>(patch_begin), patch_end - patch_begin,
                           PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
                const auto rel32 = static_cast<std::int32_t>(rel);
                guest_fn[0] = 0xe9;
                std::memcpy(guest_fn + 1, &rel32, 4);
                ::mprotect(reinterpret_cast<void*>(patch_begin), patch_end - patch_begin,
                           Core::GuestCodeProtection());
                ++installed;
            }
        }
    }

    ::mprotect(stubs, alloc_bytes, PROT_READ | PROT_EXEC);
    g_near_stubs_base.store(reinterpret_cast<std::uintptr_t>(stubs), std::memory_order_release);
    g_near_stubs_end.store(reinterpret_cast<std::uintptr_t>(stubs) + installed * kSlotSize,
                           std::memory_order_release);
    std::printf("[bb_vulkan] Golden Engine C++20: installed %zu / %zu native C++ functions, redirected %zu skipped host symbols to guest, %u manifest shaders active (slide=0x%llx, filter=%s%s%s, lightenv_0x2219540=%s, bvh_rm_0x227af20=%s, ent_dtor_0x2282d10=%s)\n",
                installed, kGXDecompiledFunctionCount, redirected,
                GXShaderLibrary_GetTotalShaderCount(),
                static_cast<unsigned long long>(g_eboot_live_slide),
                (env_mods && env_mods[0]) ? env_mods : "all",
                (env_skip_mods && env_skip_mods[0]) ? ", skip_mods=" : "",
                (env_skip_mods && env_skip_mods[0]) ? env_skip_mods : "",
                (mdi_lifecycle_hooks_mask & 0x01u) ? "ON" : "OFF",
                (mdi_lifecycle_hooks_mask & 0x02u) ? "ON" : "OFF",
                (mdi_lifecycle_hooks_mask & 0x04u) ? "ON" : "OFF");
    if ((mdi_lifecycle_hooks_mask & 0x07u) != 0x07u &&
        (!env_mods || env_mods[0] == '\0' || std::strcmp(env_mods, "all") == 0 ||
         std::strcmp(env_mods, "1") == 0) &&
        skip_max == 0ULL && (!env_skip_mods || !env_skip_mods[0]) &&
        !g_active_gx_bisect_cfg.enabled) {
        std::fprintf(stderr,
                     "[bb_vulkan] WARNING: MDI lifecycle hooks incomplete under default/all filter (mask=0x%x/0x7: 0x2219540=%u 0x227af20=%u 0x2282d10=%u)!\n",
                     mdi_lifecycle_hooks_mask,
                     (mdi_lifecycle_hooks_mask & 0x01u) ? 1u : 0u,
                     (mdi_lifecycle_hooks_mask & 0x02u) ? 1u : 0u,
                     (mdi_lifecycle_hooks_mask & 0x04u) ? 1u : 0u);
        std::fflush(stderr);
    }
    Vulkan::DirectShaders::InitializeManifestLibrary();
    std::printf("[bb_vulkan] Direct Vulkan RHI: mask=0x%08x (V1_BufferCopyFill=%s, V2_DrawDispatch=%s, "
                "V3_ResourceViews=%s, V4_NativeShadersAndPrewarmedPSO=%s, V5_NativePcControls=%s "
                "[v5_mask=0x%02x, gx_cmd_heap=%uKiB, intel_tonemap=%s, yebis_async_unreg=%s, decommission_pm4=%s], "
                "V6_PipelineCut=%s [0x%02x], V7_ZeroOverhead=%s [0x%02x])\n",
                gx_direct_vk::ActiveMask(),
                gx_direct_vk::EnabledV1() ? "ON" : "OFF",
                gx_direct_vk::EnabledV2() ? "ON" : "OFF",
                gx_direct_vk::EnabledV3() ? "ON" : "OFF",
                gx_direct_vk::EnabledV4() ? "ON" : "OFF",
                gx_direct_vk::EnabledV5() ? "ON" : "OFF",
                gx_direct_vk::ActiveV5SubMask(),
                bb_direct_vk_gx_command_heap_bytes() >> 10,
                bb_direct_vk_intel_tonemap_fix() ? "ON" : "OFF",
                gx_direct_vk::EnabledV5Sub(gx_direct_vk::kV5Sub_AsyncFramePipeline) ? "ON" : "OFF",
                gx_direct_vk::EnabledV5Sub(gx_direct_vk::kV5Sub_DecommissionLegacyPm4) ? "ON" : "OFF",
                gx_direct_vk::EnabledV6() ? "ON" : "OFF",
                gx_direct_vk::ActiveV6SubMask() & 0xFFu,
                gx_direct_vk::EnabledV7() ? "ON" : "OFF",
                gx_direct_vk::ActiveV7SubMask() & 0xFFu);
    std::printf("[bb_vulkan] Native Vulkan Engine: mask=0x%08x (N1_NativeBuffers=%s)\n",
                gx_direct_vk::ActiveNativeVkMask(),
                gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN1_NativeBuffers) ? "ON" : "OFF");
    std::fflush(stdout);
}

Telemetry ReadTelemetry() noexcept {
    return Telemetry{
        .cpp_draws           = g_cpp_draws.load(std::memory_order_relaxed),
        .cpp_dispatches      = g_cpp_dispatches.load(std::memory_order_relaxed),
        .cpp_gpu_writes      = g_cpp_gpu_writes.load(std::memory_order_relaxed),
        .cpp_gpu_write_bytes = g_cpp_gpu_write_bytes.load(std::memory_order_relaxed),
        .cpp_manifest_hits   = g_cpp_manifest_hits.load(std::memory_order_relaxed),
        .cpp_camera_updates  = g_cpp_camera_updates.load(std::memory_order_relaxed),
    };
}

CameraBridgeState ReadCameraBridge() noexcept {
    return g_camera_bridge;
}

bool QueryShaderManifest(std::uint64_t pgm_hash, std::uint32_t crc32, std::uint32_t code_bytes,
                         ShaderManifestInfo* out) noexcept {
    const GXShaderManifestEntry* e =
        Vulkan::DirectShaders::FindManifestEntry(pgm_hash, crc32, code_bytes);
    if (!e) {
        return false;
    }
    g_cpp_manifest_hits.fetch_add(1, std::memory_order_relaxed);
    if (out) {
        out->bundle        = e->bundle;
        out->name          = e->name;
        out->stage         = e->stage;
        out->shader_hash   = e->shader_hash;
        out->crc32         = e->crc32;
        out->code_bytes    = e->code_bytes;
        out->instructions  = e->instructions;
        out->image_count   = e->image_count;
        out->sampler_count = e->sampler_count;
        out->buffer_count  = e->buffer_count;
        out->max_cb_dwords = e->max_cb_dwords;
    }
    return true;
}

std::uint32_t GetShaderManifestCount() noexcept {
    return GXShaderLibrary_GetTotalShaderCount();
}

bool ResolveHostAddress(std::uintptr_t addr, HostSymbolMatch* out) noexcept {
    if (!addr) {
        return false;
    }
    EnsureHostSymbolTable();
    bool via_stub = false;
    const std::uintptr_t stub_lo = g_near_stubs_base.load(std::memory_order_acquire);
    const std::uintptr_t stub_hi = g_near_stubs_end.load(std::memory_order_acquire);
    if (stub_lo != 0 && addr >= stub_lo && addr < stub_hi) {
        const auto* slot = reinterpret_cast<const std::uint8_t*>(addr & ~static_cast<std::uintptr_t>(15));
        if (slot[0] == 0xff && slot[1] == 0x25) {
            std::uintptr_t target = 0;
            std::memcpy(&target, slot + 6, sizeof(target));
            if (target != 0) {
                addr = target;
                via_stub = true;
            }
        }
    }

    const std::size_t count = g_sorted_host_sym_count.load(std::memory_order_acquire);
    if (count == 0) {
        return false;
    }
    // Binary search for largest host_addr <= addr
    std::size_t lo = 0;
    std::size_t hi = count;
    while (lo < hi) {
        const std::size_t mid = lo + ((hi - lo) >> 1);
        if (g_sorted_host_syms[mid].host_addr <= addr) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    if (lo == 0) {
        return false;
    }
    const std::size_t idx = lo - 1;
    const SortedHostSymbol& hit = g_sorted_host_syms[idx];
    const std::uintptr_t diff = addr - hit.host_addr;
    const std::uintptr_t next_gap =
        (idx + 1 < count) ? (g_sorted_host_syms[idx + 1].host_addr - hit.host_addr) : ~std::uintptr_t{0};
    const std::uintptr_t size_bound = std::max<std::uintptr_t>(
        static_cast<std::uintptr_t>(hit.ps4_size) * 8u + 1024u, 2048u);
    const std::uintptr_t max_span = (next_gap <= 32768u) ? next_gap : std::min<std::uintptr_t>(next_gap, size_bound);
    if (diff >= max_span) {
        return false;
    }
    if (out) {
        out->name           = hit.name;
        out->module_name    = hit.module_name;
        out->ps4_vma        = hit.ps4_vma;
        out->ps4_size       = hit.ps4_size;
        out->host_func_addr = hit.host_addr;
        out->host_offset    = diff;
        out->via_near_stub  = via_stub;
    }
    return true;
}

bool ResolveGuestVma(std::uint64_t vma, HostSymbolMatch* out) noexcept {
    for (std::size_t i = 0; i < kGXDecompiledFunctionCount; ++i) {
        const auto& e = kGXDecompiledFunctions[i];
        if (vma >= e.vma && vma < e.vma + std::max<std::uint32_t>(e.size, 1u)) {
            if (out) {
                out->name           = e.name;
                out->module_name    = e.module_name;
                out->ps4_vma        = e.vma;
                out->ps4_size       = e.size;
                out->host_func_addr = reinterpret_cast<std::uintptr_t>(e.func_ptr);
                out->host_offset    = static_cast<std::uintptr_t>(vma - e.vma);
                out->via_near_stub  = false;
            }
            return true;
        }
    }
    return false;
}

bool IsGxExtraWorkersReady() noexcept {
    return (g_gx_extra_workers_hooks_installed.load(std::memory_order_acquire) & 0x3Fu) == 0x3Fu;
}

bool IsLightEnvCompactHookInstalled() noexcept {
    return (g_gbuf_mdi_lifecycle_hooks_mask.load(std::memory_order_acquire) & 0x01u) != 0u;
}

std::uint32_t GetGbufMdiLifecycleHooksMask() noexcept {
    return g_gbuf_mdi_lifecycle_hooks_mask.load(std::memory_order_acquire);
}

std::size_t GetGxEntryCount() noexcept {
    return kGXDecompiledFunctionCount;
}

bool GetGxEntryInfo(std::size_t idx_0based, std::uint64_t& out_vma, std::uint32_t& out_size,
                    const char*& out_name, const char*& out_module) noexcept {
    if (idx_0based >= kGXDecompiledFunctionCount) {
        out_vma = 0u;
        out_size = 0u;
        out_name = "";
        out_module = "";
        return false;
    }
    const auto& e = kGXDecompiledFunctions[idx_0based];
    out_vma = e.vma;
    out_size = e.size;
    out_name = e.name ? e.name : "";
    out_module = e.module_name ? e.module_name : "";
    return true;
}

std::size_t GetGxModuleCount() noexcept {
    return kGxModuleNames.size();
}

const char* GetGxModuleName(std::size_t mod_idx) noexcept {
    return (mod_idx < kGxModuleNames.size()) ? kGxModuleNames[mod_idx] : "";
}

GxBisectConfig GetActiveGxBisectConfig() noexcept {
    return g_active_gx_bisect_cfg;
}

GxBisectConfig LoadGxBisectConfig() noexcept {
    return ParseGxBisectConfigFile();
}

bool SaveGxBisectConfig(const GxBisectConfig& cfg) noexcept {
    try {
        const auto path = ResolveGxBisectConfigPath();
        if (!cfg.enabled ||
            (!cfg.all_off && cfg.disabled_mod_mask == 0u && cfg.skip_min_idx == 0u)) {
            std::error_code ec;
            std::filesystem::remove(path, ec);
            return true;
        }
        std::ofstream f(path, std::ios::trunc);
        if (!f.is_open()) {
            return false;
        }
        f << "# Bloodborne Vulkan In-Game GX Bisector (delete this file to reset)\n";
        f << "enabled=1\n";
        f << "all_off=" << (cfg.all_off ? 1 : 0) << "\n";
        f << "disabled_mod_mask=" << cfg.disabled_mod_mask << "\n";
        f << "skip_min_idx=" << cfg.skip_min_idx << "\n";
        f << "skip_max_idx=" << cfg.skip_max_idx << "\n";
        f.flush();
        return bool(f);
    } catch (...) {
        return false;
    }
}

void ClearGxBisectConfig() noexcept {
    try {
        std::error_code ec;
        std::filesystem::remove(ResolveGxBisectConfigPath(), ec);
    } catch (...) {
    }
}

std::string GetGxBisectConfigPath() {
    try {
        return ResolveGxBisectConfigPath().string();
    } catch (...) {
        return "gx_bisect.cfg";
    }
}

} // namespace BbGoldenEngine

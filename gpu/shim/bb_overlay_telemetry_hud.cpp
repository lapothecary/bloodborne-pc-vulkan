// SPDX-License-Identifier: GPL-2.0-or-later
// Performance HUD breakdown, async hardware sensor polling, A/B telemetry snapshot capture & export,
// and FpsCounter overlay rendering.
#include "bb_overlay_internal.h"

#include "bb_golden_engine.h"
#include "bbport_cheats.h"
#include "bbport_coop_hud.h"
#include "bbport_fast_load.h"
#include "coop_ui/bbport_grimoire_art.h"
#include "bbport_frame_rate.h"
#include "bbport_frame_trace.h"
#include "bbport_guest_hooks.h"
#include "bbport_sections.h"
#include "bbport_settings.h"
#include "bbport_system_info.h"
#include "bbport_toggles.h"
#include "buffers/buffer_cache.h"
#include "cloth_exp/cloth_exp_registry.h"
#include "cloth_exp/cloth_exp_xpbd.h"
#include "common/path_util.h"
#include "game_engine/game_engine_adhoc_gx.h"
#include "game_engine/game_engine_gfx_loc.h"
#include "game_engine/game_engine_havok.h"
#include "game_engine/game_engine_menu.h"
#include "game_engine/game_engine_movemap.h"
#include "game_engine/game_engine_registry.h"
#include "render/bb_draw_bisect.h"
#include "render/cpu2_opt.h"
#include "render/direct_shaders.h"
#include "render/native_cmd_stream.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/vk_bindless_registry.h"
#include "render/vk_clustered_lights.h"
#include "render/vk_gbuf_mdi.h"
#include "render/vk_gpu_profiler.h"
#include "render/vk_gpu_skinning.h"
#include "render/vk_rt_accel.h"
#include "render/vk_rt_emissive_pool.h"
#include "render/vk_rt_hash_grid.h"
#include "render/vk_rt_path_tracer.h"
#include "render/vk_rt_restir_di.h"
#include "render/vk_rt_gi.h"
#include "render/vk_rt_reflections.h"
#include "render/vk_rt_shadows.h"
#include "render/vk_shadow_mdi.h"
#include "render/vk_static_mesh_registry.h"
#include "vulkan/instance.h"
#include "vulkan/low_latency.h"
#include "../../dantelion_gx/include/gx_adhoc_opt.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <dlfcn.h>
#ifdef _WIN32
extern "C" __declspec(dllimport) unsigned long __stdcall GetCurrentProcessId(void);
extern "C" __declspec(dllimport) void* __stdcall GetCurrentThread(void);
extern "C" __declspec(dllimport) int __stdcall SetThreadPriority(void* hThread, int nPriority);
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
extern "C" void runtime_wait_report(double frames);
#endif

#include "imgui.h"
#include "imgui_internal.h"

namespace BbOverlay::Detail {

struct HudSampleSlot {
    std::chrono::steady_clock::time_point end_time{};
    std::uint64_t frames = 0;
    std::uint64_t fg_frames = 0;
    double time_s = 0.0;
    double present_ms_sum = 0.0;
    double present_ms_sq_sum = 0.0;
    std::uint64_t present_ms_count = 0;
    std::uint64_t draws = 0;
    std::uint64_t dispatches = 0;
    std::uint64_t submits = 0;
    std::uint64_t faults = 0;
    std::uint64_t native_buf_hits = 0;
    std::uint64_t native_buf_total = 0;
    std::uint64_t native_tex_hits = 0;
    std::uint64_t native_tex_total = 0;
    std::uint64_t native_stream_hits = 0;
    std::uint64_t native_stream_total = 0;
    std::uint64_t desc_saved = 0;
    std::uint64_t desc_total = 0;
    double idle_a_ms = 0.0;
    double gnm_wait_ms = 0.0;
    double game_cpu_work_ms = 0.0;
    double c1_adhoc_ms = 0.0;
    double c1_movemap_ms = 0.0;
    double c1_gfx_loc_ms = 0.0;
    double c1_havok_ms = 0.0;
    double c1_misc_ms = 0.0;
    double c1_other_ms = 0.0;
    double fps_cap_sleep_ms = 0.0;
    double ll_sleep_ms = 0.0;
    double main_sync_wait_ms = 0.0;
    double a_pm4_pipe_ms = 0.0;
    double a_ring_ms = 0.0;
    double a_drain_ms = 0.0;
    double a_decode_pso_ms = 0.0;
    double a_buf_ring_ms = 0.0;
    double a_tex_desc_ms = 0.0;
    double a_state_draw_ms = 0.0;
    double a_submit_sync_ms = 0.0;
    double b_total_ms = 0.0;
    double b_buffers_ms = 0.0;
    double b_tex_desc_ms = 0.0;
    double b_state_pass_ms = 0.0;
    double b_tasks_ms = 0.0;
    double b_packet_misc_ms = 0.0;
    double gpu_wait_ms = 0.0;
    double hw_gpu_busy_ms = 0.0;
    double hw_gpu_gap_ms = 0.0;
    double hw_gpu_inter_gap_ms = 0.0;
    std::array<double, BbStats::GpuCat_Count> hw_gpu_cat_ms{};
    std::array<double, BbStats::GpuSub_Count> hw_gpu_subcat_ms{};
    std::uint64_t hw_gpu_frames = 0;
};

// Exact wall-clock 15.0-second sliding ring buffer (64 slots >= 22.4s @ 0.35s/tick,
// drift-free direct sum recomputation, zero heap allocations).
struct HudSlidingWindow {
    static constexpr std::size_t kSlots = 64;
    static constexpr double kWindowSeconds = 15.0;
    std::array<HudSampleSlot, kSlots> slots{};
    HudSampleSlot sum{};
    std::size_t head = 0;
    std::size_t count = 0;

    void Reset() noexcept { *this = HudSlidingWindow{}; }

    void EvictExpired(std::chrono::steady_clock::time_point now) noexcept {
        while (count > 0) {
            const std::size_t tail = (head + kSlots - count) % kSlots;
            const double age_s = std::chrono::duration<double>(now - slots[tail].end_time).count();
            if (age_s <= kWindowSeconds) {
                break;
            }
            --count;
        }
    }

    void RecomputeSum() noexcept {
        sum = HudSampleSlot{};
        const std::size_t start = (head + kSlots - count) % kSlots;
        for (std::size_t i = 0; i < count; ++i) {
            const HudSampleSlot& s = slots[(start + i) % kSlots];
            sum.frames += s.frames;
            sum.fg_frames += s.fg_frames;
            sum.time_s += s.time_s;
            sum.present_ms_sum += s.present_ms_sum;
            sum.present_ms_sq_sum += s.present_ms_sq_sum;
            sum.present_ms_count += s.present_ms_count;
            sum.draws += s.draws;
            sum.dispatches += s.dispatches;
            sum.submits += s.submits;
            sum.faults += s.faults;
            sum.native_buf_hits += s.native_buf_hits;
            sum.native_buf_total += s.native_buf_total;
            sum.native_tex_hits += s.native_tex_hits;
            sum.native_tex_total += s.native_tex_total;
            sum.native_stream_hits += s.native_stream_hits;
            sum.native_stream_total += s.native_stream_total;
            sum.desc_saved += s.desc_saved;
            sum.desc_total += s.desc_total;
            sum.idle_a_ms += s.idle_a_ms;
            sum.gnm_wait_ms += s.gnm_wait_ms;
            sum.game_cpu_work_ms += s.game_cpu_work_ms;
            sum.c1_adhoc_ms += s.c1_adhoc_ms;
            sum.c1_movemap_ms += s.c1_movemap_ms;
            sum.c1_gfx_loc_ms += s.c1_gfx_loc_ms;
            sum.c1_havok_ms += s.c1_havok_ms;
            sum.c1_misc_ms += s.c1_misc_ms;
            sum.c1_other_ms += s.c1_other_ms;
            sum.fps_cap_sleep_ms += s.fps_cap_sleep_ms;
            sum.ll_sleep_ms += s.ll_sleep_ms;
            sum.main_sync_wait_ms += s.main_sync_wait_ms;
            sum.a_pm4_pipe_ms += s.a_pm4_pipe_ms;
            sum.a_ring_ms += s.a_ring_ms;
            sum.a_drain_ms += s.a_drain_ms;
            sum.a_decode_pso_ms += s.a_decode_pso_ms;
            sum.a_buf_ring_ms += s.a_buf_ring_ms;
            sum.a_tex_desc_ms += s.a_tex_desc_ms;
            sum.a_state_draw_ms += s.a_state_draw_ms;
            sum.a_submit_sync_ms += s.a_submit_sync_ms;
            sum.b_total_ms += s.b_total_ms;
            sum.b_buffers_ms += s.b_buffers_ms;
            sum.b_tex_desc_ms += s.b_tex_desc_ms;
            sum.b_state_pass_ms += s.b_state_pass_ms;
            sum.b_tasks_ms += s.b_tasks_ms;
            sum.b_packet_misc_ms += s.b_packet_misc_ms;
            sum.gpu_wait_ms += s.gpu_wait_ms;
            sum.hw_gpu_busy_ms += s.hw_gpu_busy_ms;
            sum.hw_gpu_gap_ms += s.hw_gpu_gap_ms;
            sum.hw_gpu_inter_gap_ms += s.hw_gpu_inter_gap_ms;
            for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
                sum.hw_gpu_cat_ms[c] += s.hw_gpu_cat_ms[c];
            }
            for (std::size_t sc = 0; sc < BbStats::GpuSub_Count; ++sc) {
                sum.hw_gpu_subcat_ms[sc] += s.hw_gpu_subcat_ms[sc];
            }
            sum.hw_gpu_frames += s.hw_gpu_frames;
        }
    }

    void Push(const HudSampleSlot& s) noexcept {
        slots[head] = s;
        head = (head + 1) % kSlots;
        if (count < kSlots) {
            ++count;
        }
        EvictExpired(s.end_time);
        RecomputeSum();
    }
};

struct HudBreakdown {
    float fps = 0.0f;
    float frame_ms = 0.0f;
    float base_fps = 0.0f;
    float avg_fps = 0.0f;
    float avg_frame_ms = 0.0f;
    float avg_base_fps = 0.0f;
    bool fg_active = false;
    int fg_mult = 1;
    int fg_backend = 0;
    float fg_hudless_pct = 0.0f;
    float jitter_ms = 0.0f;
    float avg_jitter_ms = 0.0f;
    float window_s = 0.0f;
    bool has_avg = false;
    float b_busy_pct = 0.0f, avg_b_busy_pct = 0.0f;
    float draws_pf = 0.0f, avg_draws_pf = 0.0f;
    float dispatches_pf = 0.0f, avg_dispatches_pf = 0.0f;
    float submits_pf = 0.0f, avg_submits_pf = 0.0f;
    float drains_pf = 0.0f;
    float faults_ps = 0.0f, avg_faults_ps = 0.0f;
    float eop_pf = 0.0f;
    float native_buf_pct = 0.0f, avg_native_buf_pct = 0.0f;
    float native_tex_pct = 0.0f, avg_native_tex_pct = 0.0f;
    float native_stream_pct = 0.0f, avg_native_stream_pct = 0.0f;
    float desc_saved_pct = 0.0f, avg_desc_saved_pct = 0.0f;
    // Live GPU hardware sensors (NVML / sysfs hwmon)
    bool has_gpu_sensors = false;
    float gpu_power_w = 0.0f;
    int gpu_clock_mhz = 0;
    int gpu_temp_c = 0;
    int gpu_drv_util_pct = 0;
    float vram_proc_gb = 0.0f;
    float vram_used_gb = 0.0f;
    float vram_total_gb = 0.0f;
    // Live system RAM & CPU sensors (polled on background bb:Telemetry thread)
    bool has_sys_ram = false;
    float ram_proc_gb = 0.0f;
    float ram_sys_used_gb = 0.0f;
    float ram_sys_total_gb = 0.0f;
    int proc_cpu_pct = -1;
    int sys_cpu_pct = -1;
    int cpu_clock_mhz = 0;
    int cpu_temp_c = 0;
    // Stage 1: Game CPU / Gnm
    float idle_a_ms = 0.0f, avg_idle_a_ms = 0.0f;
    float gnm_wait_ms = 0.0f, avg_gnm_wait_ms = 0.0f;
    float game_cpu_work_ms = 0.0f, avg_game_cpu_work_ms = 0.0f;
    bool c1_xray_valid = false;
    float c1_adhoc_ms = 0.0f, avg_c1_adhoc_ms = 0.0f;
    float c1_movemap_ms = 0.0f, avg_c1_movemap_ms = 0.0f;
    float c1_gfx_loc_ms = 0.0f, avg_c1_gfx_loc_ms = 0.0f;
    float c1_havok_ms = 0.0f, avg_c1_havok_ms = 0.0f;
    float c1_misc_ms = 0.0f, avg_c1_misc_ms = 0.0f;
    float c1_other_ms = 0.0f, avg_c1_other_ms = 0.0f;
    float fps_cap_sleep_ms = 0.0f, avg_fps_cap_sleep_ms = 0.0f;
    float ll_sleep_ms = 0.0f, avg_ll_sleep_ms = 0.0f;
    float main_sync_wait_ms = 0.0f, avg_main_sync_wait_ms = 0.0f;
    // Stage 2: Stage A (bb:GpuComm / DirectVk RHI)
    float a_total_ms = 0.0f, avg_a_total_ms = 0.0f;
    float a_pm4_pipe_ms = 0.0f, avg_a_pm4_pipe_ms = 0.0f;
    float a_ring_ms = 0.0f, avg_a_ring_ms = 0.0f;
    float a_drain_ms = 0.0f, avg_a_drain_ms = 0.0f;
    float a_flush_ms = 0.0f;
    float a_decode_pso_ms = 0.0f, avg_a_decode_pso_ms = 0.0f;
    float a_buf_ring_ms = 0.0f, avg_a_buf_ring_ms = 0.0f;
    float a_tex_desc_ms = 0.0f, avg_a_tex_desc_ms = 0.0f;
    float a_state_draw_ms = 0.0f, avg_a_state_draw_ms = 0.0f;
    float a_submit_sync_ms = 0.0f, avg_a_submit_sync_ms = 0.0f;
    float a_prepared_ms = 0.0f, a_cull_batch_ms = 0.0f, a_sync_base_ms = 0.0f;
    float a_cull_micro_ms = 0.0f, a_cull_vsm_ms = 0.0f, a_cull_light_ms = 0.0f,
          a_cull_vel_ms = 0.0f, a_cull_vfx_ms = 0.0f;
    float a_fpso_sig_ms = 0.0f, a_fpso_flat_ms = 0.0f, a_fpso_match_ms = 0.0f;
    float fast_pso_hit_pct = 100.0f, fast_pso_full_pf = 0.0f;
    bool a_pipelined_breakdown = false;
    // Stage 3: Stage B (bb:DrawRec) + PipeXRay counters
    float b_total_ms = 0.0f, avg_b_total_ms = 0.0f;
    float b_buffers_ms = 0.0f, avg_b_buffers_ms = 0.0f;
    float b_obtain_ms = 0.0f;
    float b_vram_ms = 0.0f;
    float b_tex_desc_ms = 0.0f, avg_b_tex_desc_ms = 0.0f;
    float b_state_pass_ms = 0.0f, avg_b_state_pass_ms = 0.0f;
    float b_motion_hle_ms = 0.0f;
    float b_tasks_ms = 0.0f, avg_b_tasks_ms = 0.0f;
    float b_packet_misc_ms = 0.0f, avg_b_packet_misc_ms = 0.0f;
    float b_flush_ms = 0.0f;
    float pipe_pkts_pf = 0.0f, pipe_tasks_pf = 0.0f;
    float resolve_pkts_pf = 0.0f, resolve_busy_ms = 0.0f, resolve_wakes_pf = 0.0f,
          stage_b_wait_res_ms = 0.0f;
    float ring_bufs_pf = 0.0f, ring_copies_pf = 0.0f, ring_kib_pf = 0.0f;
    float b_bind_buf_ms = 0.0f, b_vtx_idx_ms = 0.0f, b_bind_tex_ms = 0.0f, b_pipe_bind_ms = 0.0f;
    float b_prep_state_ms = 0.0f, b_begin_rp_ms = 0.0f, b_emit_vtx_ms = 0.0f, b_dyn_state_ms = 0.0f,
          b_kick_ms = 0.0f, b_unpack_ms = 0.0f, b_draw_misc_ms = 0.0f,
          b_occ_sort_ms = 0.0f, b_draw_emit_ms = 0.0f;
    // Stage 4: GPU / Sync Wait + Hardware GPU Busy/Gap + 10 Render-Pass Categories + 21 Sub-Categories
    float gpu_present_ms = 0.0f;
    float sync_rec_ms = 0.0f;
    float host_copy_ms = 0.0f;
    float avg_gpu_wait_ms = 0.0f;
    bool has_hw_gpu = false;
    float hw_gpu_busy_ms = 0.0f, avg_hw_gpu_busy_ms = 0.0f;
    float hw_gpu_gap_ms = 0.0f, avg_hw_gpu_gap_ms = 0.0f;
    float hw_gpu_inter_gap_ms = 0.0f, avg_hw_gpu_inter_gap_ms = 0.0f;
    std::array<float, BbStats::GpuCat_Count> hw_gpu_cat_ms{};
    std::array<float, BbStats::GpuCat_Count> avg_hw_gpu_cat_ms{};
    std::array<float, BbStats::GpuSub_Count> hw_gpu_subcat_ms{};
    std::array<float, BbStats::GpuSub_Count> avg_hw_gpu_subcat_ms{};
    std::size_t top_gpu_cat = 0;
    // Bottleneck summary
    const char* bottleneck_ru = "Ожидание данных...";
    const char* bottleneck_en = "Collecting data...";
    float bottleneck_ms = 0.0f;
    float avg_bottleneck_ms = 0.0f;
    int fps_cap_active = 0;
    int bottleneck_kind = 0; // 0=gpu, 1=game cpu, 2=stage A, 3=stage B, 4=gnm serialized, 5=fps cap, 6=ext vsync
};

std::atomic<const Vulkan::Instance*> g_vk_instance{nullptr};

void PollGpuHwSensors(HudBreakdown& h) noexcept {
    struct NvmlUtil {
        unsigned int gpu;
        unsigned int memory;
    };
    struct NvmlMem {
        unsigned long long total;
        unsigned long long free;
        unsigned long long used;
    };
    struct NvmlProcInfo {
        unsigned int pid;
        unsigned long long usedGpuMemory;
        unsigned int gpuInstanceId;
        unsigned int computeInstanceId;
    };
    static_assert(sizeof(NvmlProcInfo) == 24);
    using FnInit = int (*)();
    using FnGetDev = int (*)(unsigned int, void**);
    using FnGetPower = int (*)(void*, unsigned int*);
    using FnGetClock = int (*)(void*, int, unsigned int*);
    using FnGetTemp = int (*)(void*, int, unsigned int*);
    using FnGetUtil = int (*)(void*, NvmlUtil*);
    using FnGetMem = int (*)(void*, NvmlMem*);
    using FnGetProcs = int (*)(void*, unsigned int*, NvmlProcInfo*);

    static bool probed = false;
    static bool nvml_ok = false;
    static void* nvml_dev = nullptr;
    static FnGetPower fn_power = nullptr;
    static FnGetClock fn_clock = nullptr;
    static FnGetTemp fn_temp = nullptr;
    static FnGetUtil fn_util = nullptr;
    static FnGetMem fn_mem = nullptr;
    static FnGetProcs fn_gfx_procs = nullptr;
    static FnGetProcs fn_cmp_procs = nullptr;
#ifdef _WIN32
    static const unsigned int self_pid = static_cast<unsigned int>(GetCurrentProcessId());
#else
    static const unsigned int self_pid = static_cast<unsigned int>(::getpid());
#endif

    if (!probed) {
        probed = true;
#ifdef _WIN32
        void* lib = dlopen("nvml.dll", RTLD_LAZY | RTLD_LOCAL);
        if (!lib) {
            lib = dlopen("C:\\Program Files\\NVIDIA Corporation\\NVSMI\\nvml.dll", RTLD_LAZY | RTLD_LOCAL);
        }
#else
        void* lib = dlopen("libnvidia-ml.so.1", RTLD_LAZY | RTLD_LOCAL);
#endif
        if (lib) {
            auto fn_init = reinterpret_cast<FnInit>(dlsym(lib, "nvmlInit_v2"));
            if (!fn_init) {
                fn_init = reinterpret_cast<FnInit>(dlsym(lib, "nvmlInit"));
            }
            auto fn_dev = reinterpret_cast<FnGetDev>(dlsym(lib, "nvmlDeviceGetHandleByIndex_v2"));
            if (!fn_dev) {
                fn_dev = reinterpret_cast<FnGetDev>(dlsym(lib, "nvmlDeviceGetHandleByIndex"));
            }
            fn_power = reinterpret_cast<FnGetPower>(dlsym(lib, "nvmlDeviceGetPowerUsage"));
            fn_clock = reinterpret_cast<FnGetClock>(dlsym(lib, "nvmlDeviceGetClockInfo"));
            fn_temp = reinterpret_cast<FnGetTemp>(dlsym(lib, "nvmlDeviceGetTemperature"));
            fn_util = reinterpret_cast<FnGetUtil>(dlsym(lib, "nvmlDeviceGetUtilizationRates"));
            fn_mem = reinterpret_cast<FnGetMem>(dlsym(lib, "nvmlDeviceGetMemoryInfo"));
            // Note: `NvmlProcInfo` is the 24-byte `nvmlProcessInfo_v2_t` layout (`_v1` is 16 bytes
            // and `_v3` is 32 bytes, which shifts `procs[1..n-1]` on multi-process Windows 11).
            fn_gfx_procs = reinterpret_cast<FnGetProcs>(
                dlsym(lib, "nvmlDeviceGetGraphicsRunningProcesses_v2"));
            fn_cmp_procs = reinterpret_cast<FnGetProcs>(
                dlsym(lib, "nvmlDeviceGetComputeRunningProcesses_v2"));
            if (fn_init && fn_dev && fn_init() == 0 && fn_dev(0, &nvml_dev) == 0 && nvml_dev) {
                nvml_ok = true;
            }
        }
    }

    constexpr double kInvGiB = 1.0 / (1024.0 * 1024.0 * 1024.0);
    if (nvml_ok && nvml_dev) {
        unsigned int mw = 0, mhz = 0, temp = 0;
        NvmlUtil util{};
        NvmlMem mem{};
        if (fn_power && fn_power(nvml_dev, &mw) == 0) {
            h.gpu_power_w = float(mw) * 0.001f;
            BbStats::gpu_power_mw.store(mw, std::memory_order_relaxed);
            h.has_gpu_sensors = true;
        }
        if (fn_clock && fn_clock(nvml_dev, 0, &mhz) == 0) {
            h.gpu_clock_mhz = int(mhz);
            h.has_gpu_sensors = true;
        }
        if (fn_temp && fn_temp(nvml_dev, 0, &temp) == 0) {
            h.gpu_temp_c = int(temp);
            h.has_gpu_sensors = true;
        }
        if (fn_util && fn_util(nvml_dev, &util) == 0) {
            h.gpu_drv_util_pct = int(util.gpu);
        }
        if (fn_mem && fn_mem(nvml_dev, &mem) == 0 && mem.total > 0) {
            h.vram_used_gb = float(double(mem.used) * kInvGiB);
            h.vram_total_gb = float(double(mem.total) * kInvGiB);
        }
        // Prefer zero-lock VK_EXT_memory_budget for per-process VRAM over NVML's
        // GraphicsRunningProcesses/ComputeRunningProcesses, which acquire the NVIDIA kernel
        // driver's global RM mutex and stall Vulkan submits/presents on Linux.
        h.vram_proc_gb = 0.0f;
        if (const auto* vk_inst = g_vk_instance.load(std::memory_order_acquire);
            vk_inst && vk_inst->CanReportMemoryUsage()) {
            const u64 usage_bytes = vk_inst->GetDeviceMemoryUsage();
            if (usage_bytes > 0) {
                h.vram_proc_gb = float(double(usage_bytes) * kInvGiB);
            }
        }
        if (h.vram_proc_gb <= 0.01f) {
            unsigned long long proc_bytes = 0;
            auto query_self_vram = [&](FnGetProcs fn) {
                if (!fn) {
                    return;
                }
                std::array<NvmlProcInfo, 128> procs{};
                unsigned int count = static_cast<unsigned int>(procs.size());
                if (fn(nvml_dev, &count, procs.data()) == 0) {
                    const unsigned int n = std::min<unsigned int>(count, procs.size());
                    for (unsigned int i = 0; i < n; ++i) {
                        if (procs[i].pid == self_pid && procs[i].usedGpuMemory > 0 &&
                            procs[i].usedGpuMemory < (1ULL << 48)) {
                            proc_bytes = std::max(proc_bytes, procs[i].usedGpuMemory);
                        }
                    }
                }
            };
            query_self_vram(fn_gfx_procs);
            query_self_vram(fn_cmp_procs);
            h.vram_proc_gb = proc_bytes > 0 ? float(double(proc_bytes) * kInvGiB) : 0.0f;
        }
        return;
    }

#ifndef _WIN32
    // Per-process DRM fdinfo VRAM query for AMD / Intel / Mesa on Linux:
    if (DIR* dir = ::opendir("/proc/self/fdinfo")) {
        std::uint64_t best_vram_bytes = 0;
        while (struct dirent* ent = ::readdir(dir)) {
            if (ent->d_name[0] == '.') {
                continue;
            }
            char fdp[128];
            std::snprintf(fdp, sizeof(fdp), "/proc/self/fdinfo/%s", ent->d_name);
            FILE* f = std::fopen(fdp, "r");
            if (!f) {
                continue;
            }
            char line[256];
            while (std::fgets(line, sizeof(line), f)) {
                if (std::strncmp(line, "drm-memory-vram:", 16) == 0) {
                    unsigned long long v = 0;
                    char unit[16]{};
                    const int n = std::sscanf(line + 16, " %llu %15s", &v, unit);
                    if (n >= 1 && v > 0) {
                        std::uint64_t bytes = v;
                        if (n >= 2) {
                            if (std::strncmp(unit, "KiB", 3) == 0 || std::strncmp(unit, "kB", 2) == 0) {
                                bytes = v * 1024ULL;
                            } else if (std::strncmp(unit, "MiB", 3) == 0) {
                                bytes = v * 1024ULL * 1024ULL;
                            }
                        }
                        best_vram_bytes = std::max(best_vram_bytes, bytes);
                    }
                }
            }
            std::fclose(f);
        }
        ::closedir(dir);
        h.vram_proc_gb = best_vram_bytes > 0 ? float(double(best_vram_bytes) * kInvGiB) : 0.0f;
    }
    // Fallback for AMD / Intel / Steam Deck via Linux DRM sysfs:
    auto read_sysfs_u64 = [](const char* path, std::uint64_t& out) -> bool {
        FILE* f = std::fopen(path, "r");
        if (!f) {
            return false;
        }
        unsigned long long v = 0;
        const int r = std::fscanf(f, "%llu", &v);
        std::fclose(f);
        if (r == 1) {
            out = v;
            return true;
        }
        return false;
    };
    for (const char* card : {"/sys/class/drm/card0/device", "/sys/class/drm/card1/device"}) {
        char p[512];
        std::uint64_t val = 0;
        std::snprintf(p, sizeof(p), "%s/gpu_busy_percent", card);
        if (read_sysfs_u64(p, val)) {
            h.gpu_drv_util_pct = int(val);
            h.has_gpu_sensors = true;
            std::snprintf(p, sizeof(p), "%s/mem_info_vram_used", card);
            if (read_sysfs_u64(p, val)) {
                h.vram_used_gb = float(double(val) / (1024.0 * 1024.0 * 1024.0));
            }
            std::snprintf(p, sizeof(p), "%s/mem_info_vram_total", card);
            if (read_sysfs_u64(p, val)) {
                h.vram_total_gb = float(double(val) / (1024.0 * 1024.0 * 1024.0));
            }
            char hm_dir[256];
            std::snprintf(hm_dir, sizeof(hm_dir), "%s/hwmon", card);
            if (DIR* dir = ::opendir(hm_dir)) {
                while (struct dirent* ent = ::readdir(dir)) {
                    if (std::strncmp(ent->d_name, "hwmon", 5) != 0) {
                        continue;
                    }
                    std::uint64_t pwr = 0;
                    std::snprintf(p, sizeof(p), "%s/%s/power1_average", hm_dir, ent->d_name);
                    bool has_pwr = read_sysfs_u64(p, pwr);
                    if (!has_pwr || pwr == 0) {
                        pwr = 0;
                        std::snprintf(p, sizeof(p), "%s/%s/power1_input", hm_dir, ent->d_name);
                        has_pwr = read_sysfs_u64(p, pwr);
                    }
                    if (has_pwr && pwr > 0) {
                        h.gpu_power_w = float(double(pwr) * 1e-6);
                        BbStats::gpu_power_mw.store(static_cast<std::uint32_t>(pwr / 1000ull),
                                                    std::memory_order_relaxed);
                    }
                    std::uint64_t tmp = 0;
                    std::snprintf(p, sizeof(p), "%s/%s/temp1_input", hm_dir, ent->d_name);
                    if (read_sysfs_u64(p, tmp)) {
                        h.gpu_temp_c = int(tmp / 1000);
                    }
                    std::uint64_t frq = 0;
                    std::snprintf(p, sizeof(p), "%s/%s/freq1_input", hm_dir, ent->d_name);
                    if (read_sysfs_u64(p, frq)) {
                        h.gpu_clock_mhz = int(frq / 1000000);
                    }
                    break;
                }
                ::closedir(dir);
            }
            break;
        }
    }
#endif

    // Universal `VK_EXT_memory_budget` fallback (primary path for AMD Radeon / Intel Arc on
    // Windows WDDM via DXGI `QueryVideoMemoryInfo`, and fallback on Linux iGPUs without sysfs VRAM):
    if (h.vram_proc_gb <= 0.01f) {
        if (const auto* vk_inst = g_vk_instance.load(std::memory_order_acquire);
            vk_inst && vk_inst->CanReportMemoryUsage()) {
            const u64 usage_bytes = vk_inst->GetDeviceMemoryUsage();
            const u64 budget_bytes = vk_inst->GetDeviceMemoryBudgetNow();
            if (usage_bytes > 0) {
                h.vram_proc_gb = float(double(usage_bytes) * kInvGiB);
            }
            if (budget_bytes > 0 && h.vram_total_gb <= 0.01f) {
                h.vram_total_gb = float(double(budget_bytes) * kInvGiB);
            }
        }
    }
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
static void AppendLogFmt(std::string& dst, const char* fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n <= 0) {
        return;
    }
    if (static_cast<std::size_t>(n) < sizeof(tmp)) {
        dst.append(tmp, static_cast<std::size_t>(n));
        return;
    }
    std::string big(static_cast<std::size_t>(n) + 1u, '\0');
    va_start(ap, fmt);
    std::vsnprintf(big.data(), big.size(), fmt, ap);
    va_end(ap);
    dst.append(big.data(), static_cast<std::size_t>(n));
}

/// Offloads blocking GPU sensor queries (NVML/sysfs/fdinfo), HUD text file writes,
/// periodic stdout telemetry writes, Linux `/proc/self/task/*` scans, and `fflush(stdout)`
/// off `bb:Present` so frame pacing never stalls on driver RM locks or pipe/filesystem I/O.
class AsyncTelemetryWorker {
public:
    struct SensorSnapshot {
        bool has_gpu_sensors = false;
        float gpu_power_w = 0.0f;
        int gpu_clock_mhz = 0;
        int gpu_temp_c = 0;
        int gpu_drv_util_pct = -1;
        float vram_proc_gb = 0.0f;
        float vram_used_gb = 0.0f;
        float vram_total_gb = 0.0f;
        bool has_sys_ram = false;
        float ram_proc_gb = 0.0f;
        float ram_sys_used_gb = 0.0f;
        float ram_sys_total_gb = 0.0f;
        int proc_cpu_pct = -1;
        int sys_cpu_pct = -1;
        int cpu_clock_mhz = 0;
        int cpu_temp_c = 0;
    };

    static AsyncTelemetryWorker& Get() {
        static AsyncTelemetryWorker inst;
        return inst;
    }

    void CopySensorsInto(HudBreakdown& h) noexcept {
        std::unique_lock lk{sensor_mutex, std::try_to_lock};
        if (!lk.owns_lock()) {
            return;
        }
        h.has_gpu_sensors = sensors.has_gpu_sensors;
        h.gpu_power_w = sensors.gpu_power_w;
        h.gpu_clock_mhz = sensors.gpu_clock_mhz;
        h.gpu_temp_c = sensors.gpu_temp_c;
        h.gpu_drv_util_pct = sensors.gpu_drv_util_pct;
        h.vram_proc_gb = sensors.vram_proc_gb;
        h.vram_used_gb = sensors.vram_used_gb;
        h.vram_total_gb = sensors.vram_total_gb;
        h.has_sys_ram = sensors.has_sys_ram;
        h.ram_proc_gb = sensors.ram_proc_gb;
        h.ram_sys_used_gb = sensors.ram_sys_used_gb;
        h.ram_sys_total_gb = sensors.ram_sys_total_gb;
        h.proc_cpu_pct = sensors.proc_cpu_pct;
        h.sys_cpu_pct = sensors.sys_cpu_pct;
        h.cpu_clock_mhz = sensors.cpu_clock_mhz;
        h.cpu_temp_c = sensors.cpu_temp_c;
    }

    void EnqueueHudFileWrite(std::string text) {
        {
            std::scoped_lock lk{job_mutex};
            pending_hud_file = std::move(text);
            has_hud_file = true;
        }
        cv.notify_one();
    }

    void EnqueueFileAppend(std::string path, std::string text) {
        if (path.empty() || text.empty()) {
            return;
        }
        {
            std::scoped_lock lk{job_mutex};
            pending_file_appends.emplace_back(std::move(path), std::move(text));
        }
        cv.notify_one();
    }

    void EnqueueThreadCpuAndFlush(bool sample_cpu, std::uint64_t frames, double window_sec,
                                  bool print_cpu, std::string stdout_text = {}) {
        {
            std::scoped_lock lk{job_mutex};
            if (!stdout_text.empty()) {
                if (pending_stdout_log.size() > 64u * 1024u) {
                    pending_stdout_log.clear();
                }
                pending_stdout_log += stdout_text;
            }
            if (sample_cpu) {
                pending_cpu_sample = true;
                pending_cpu_frames = frames;
                pending_cpu_window = window_sec;
                pending_cpu_print = print_cpu;
            }
            pending_stdout_flush = true;
        }
        cv.notify_one();
    }

    void WakeForSensors() {
        {
            std::scoped_lock lk{job_mutex};
            wake_sensors = true;
        }
        cv.notify_one();
    }

    ~AsyncTelemetryWorker() {
        {
            std::scoped_lock lk{job_mutex};
            stop = true;
        }
        cv.notify_one();
        if (worker.joinable()) {
            worker.join();
        }
    }

private:
    AsyncTelemetryWorker() : worker([this] { Run(); }) {}

    void Run() {
#ifdef __linux__
        pthread_setname_np(pthread_self(), "bb:Telemetry");
        (void)setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 15);
#elif defined(_WIN32)
        // Keep background NVML/PDH/file telemetry strictly below game/render threads on 4-6c CPUs.
        (void)SetThreadPriority(GetCurrentThread(), -2 /* THREAD_PRIORITY_LOWEST */);
#endif
        using Clock = std::chrono::steady_clock;
        auto next_sensor_poll = Clock::now();
        while (true) {
            std::string hud_file_text;
            std::string stdout_log;
            std::vector<std::pair<std::string, std::string>> file_appends;
            bool do_hud_file = false;
            bool do_cpu = false;
            std::uint64_t cpu_frames = 0;
            double cpu_window = 0.0;
            bool cpu_print = false;
            bool do_flush = false;
            bool do_sensors = false;

            {
                std::unique_lock lk{job_mutex};
                auto has_work = [this] {
                    return stop || has_hud_file || pending_cpu_sample || pending_stdout_flush ||
                           !pending_stdout_log.empty() || !pending_file_appends.empty() ||
                           wake_sensors;
                };
                // When HUD/telemetry is off, sleep indefinitely with zero NVML/PDH timer wakeups.
                if (BbStats::HudTelemetryActive()) {
                    cv.wait_until(lk, next_sensor_poll, has_work);
                } else {
                    cv.wait(lk, has_work);
                }
                if (stop) {
                    break;
                }
                if (wake_sensors) {
                    wake_sensors = false;
                    if (BbStats::HudTelemetryActive()) {
                        next_sensor_poll = Clock::now();
                    }
                }
                if (has_hud_file) {
                    hud_file_text = std::move(pending_hud_file);
                    has_hud_file = false;
                    do_hud_file = true;
                }
                if (!pending_stdout_log.empty()) {
                    stdout_log = std::move(pending_stdout_log);
                    pending_stdout_log.clear();
                }
                if (!pending_file_appends.empty()) {
                    file_appends.swap(pending_file_appends);
                }
                if (pending_cpu_sample) {
                    do_cpu = true;
                    cpu_frames = pending_cpu_frames;
                    cpu_window = pending_cpu_window;
                    cpu_print = pending_cpu_print;
                    pending_cpu_sample = false;
                }
                if (pending_stdout_flush) {
                    do_flush = true;
                    pending_stdout_flush = false;
                }
            }

            const auto now = Clock::now();
            if (BbStats::HudTelemetryActive() && now >= next_sensor_poll) {
                do_sensors = true;
                next_sensor_poll = now + std::chrono::milliseconds(1500);
            }

            if (do_sensors) {
                HudBreakdown tmp{};
                const u64 nvml_t0 = BbFrameRate::NowMonotonicNs();
                PollGpuHwSensors(tmp);
                const u64 nvml_t1 = BbFrameRate::NowMonotonicNs();
                BbStats::last_nvml_poll_ns.store(nvml_t1, std::memory_order_relaxed);
                BbStats::last_nvml_poll_dur_ns.store(
                    nvml_t1 > nvml_t0 ? (nvml_t1 - nvml_t0) : 0ull, std::memory_order_relaxed);
                BbSysInfo::LiveSysSensors sys_tmp{};
                BbSysInfo::PollLiveSystemSensors(sys_tmp);
                std::scoped_lock slk{sensor_mutex};
                sensors.has_gpu_sensors = tmp.has_gpu_sensors;
                sensors.gpu_power_w = tmp.gpu_power_w;
                sensors.gpu_clock_mhz = tmp.gpu_clock_mhz;
                sensors.gpu_temp_c = tmp.gpu_temp_c;
                sensors.gpu_drv_util_pct = tmp.gpu_drv_util_pct;
                sensors.vram_proc_gb = tmp.vram_proc_gb;
                sensors.vram_used_gb = tmp.vram_used_gb;
                sensors.vram_total_gb = tmp.vram_total_gb;
                sensors.has_sys_ram = sys_tmp.has_ram;
                sensors.ram_proc_gb = sys_tmp.ram_proc_gb;
                sensors.ram_sys_used_gb = sys_tmp.ram_sys_used_gb;
                sensors.ram_sys_total_gb = sys_tmp.ram_sys_total_gb;
                sensors.proc_cpu_pct = sys_tmp.proc_cpu_pct;
                sensors.sys_cpu_pct = sys_tmp.sys_cpu_pct;
                sensors.cpu_clock_mhz = sys_tmp.cpu_clock_mhz;
                sensors.cpu_temp_c = sys_tmp.cpu_temp_c;
                auto to_mb = [](float gb) noexcept -> std::uint32_t {
                    return gb > 0.001f ? static_cast<std::uint32_t>(gb * 1024.0f + 0.5f) : 0u;
                };
                BbStats::sensor_proc_cpu_pct.store(sys_tmp.proc_cpu_pct, std::memory_order_relaxed);
                BbStats::sensor_sys_cpu_pct.store(sys_tmp.sys_cpu_pct, std::memory_order_relaxed);
                BbStats::sensor_gpu_drv_util_pct.store(tmp.gpu_drv_util_pct,
                                                       std::memory_order_relaxed);
                BbStats::sensor_vram_proc_mb.store(to_mb(tmp.vram_proc_gb),
                                                   std::memory_order_relaxed);
                BbStats::sensor_vram_sys_mb.store(to_mb(tmp.vram_used_gb),
                                                  std::memory_order_relaxed);
                BbStats::sensor_vram_total_mb.store(to_mb(tmp.vram_total_gb),
                                                    std::memory_order_relaxed);
                BbStats::sensor_ram_proc_mb.store(sys_tmp.has_ram ? to_mb(sys_tmp.ram_proc_gb) : 0u,
                                                  std::memory_order_relaxed);
                BbStats::sensor_ram_sys_mb.store(
                    sys_tmp.has_ram ? to_mb(sys_tmp.ram_sys_used_gb) : 0u,
                    std::memory_order_relaxed);
                BbStats::sensor_ram_total_mb.store(
                    sys_tmp.has_ram ? to_mb(sys_tmp.ram_sys_total_gb) : 0u,
                    std::memory_order_relaxed);
            }

            if (do_hud_file) {
#ifndef _WIN32
                if (FILE* f = std::fopen("/tmp/bb_frame_hud.txt", "w")) {
                    std::fputs(hud_file_text.c_str(), f);
                    std::fclose(f);
                }
#endif
                if (FILE* f = std::fopen("logs/bb_frame_hud.txt", "w")) {
                    std::fputs(hud_file_text.c_str(), f);
                    std::fclose(f);
                }
            }

            for (const auto& [fpath, fdata] : file_appends) {
                std::error_code fec;
                const std::filesystem::path p{fpath};
                if (p.has_parent_path()) {
                    std::filesystem::create_directories(p.parent_path(), fec);
                }
                if (FILE* f = std::fopen(fpath.c_str(), "a")) {
                    std::fwrite(fdata.data(), 1, fdata.size(), f);
                    std::fflush(f);
                    std::fclose(f);
                }
            }

            if (!stdout_log.empty()) {
                std::fwrite(stdout_log.data(), 1, stdout_log.size(), stdout);
            }

#ifndef _WIN32
            if (do_cpu) {
                SampleThreadCpu(cpu_frames, cpu_window, cpu_print);
                if (cpu_print && cpu_frames > 0) {
                    static const bool wait_log_on = [] {
                        const char* wl = std::getenv("BB_WAIT_LOG");
                        return wl && wl[0] != '\0';
                    }();
                    if (wait_log_on) {
                        runtime_wait_report(double(cpu_frames));
                    }
                }
            }
#endif
            if (do_flush) {
                std::fflush(stdout);
            }
        }
    }

#ifndef _WIN32
    void SampleThreadCpu(std::uint64_t frames, double window_sec, bool print_out) {
        struct PrevEntry {
            int tid;
            std::uint64_t runtime_ns;
        };
        struct Row {
            int tid;
            std::uint64_t delta_ns;
            char name[24];
        };
        static std::vector<PrevEntry> prev;
        static bool seeded = false;
        static const long clk_tck = std::max<long>(1, sysconf(_SC_CLK_TCK));
        static const long hw_threads = std::max<long>(1, sysconf(_SC_NPROCESSORS_ONLN));

        std::vector<PrevEntry> next;
        std::vector<Row> rows;
        next.reserve(64);
        rows.reserve(64);

        if (DIR* dir = opendir("/proc/self/task")) {
            char path[128];
            char buf[512];
            while (struct dirent* ent = readdir(dir)) {
                if (ent->d_name[0] < '0' || ent->d_name[0] > '9') {
                    continue;
                }
                const int tid = std::atoi(ent->d_name);
                if (tid <= 0) {
                    continue;
                }
                std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
                const int fd = open(path, O_RDONLY);
                if (fd < 0) {
                    continue;
                }
                const ssize_t n = read(fd, buf, sizeof(buf) - 1);
                close(fd);
                if (n <= 0) {
                    continue;
                }
                buf[n] = '\0';
                const char* rparen = std::strrchr(buf, ')');
                if (!rparen || rparen[1] == '\0') {
                    continue;
                }
                const char* p = rparen + 2;
                for (int field = 0; field < 11 && *p; ++field) {
                    while (*p == ' ') ++p;
                    while (*p && *p != ' ') ++p;
                }
                char* endp = nullptr;
                const unsigned long long utime = std::strtoull(p, &endp, 10);
                if (!endp || endp == p) {
                    continue;
                }
                const unsigned long long stime = std::strtoull(endp, &endp, 10);
                const std::uint64_t runtime_ns =
                    static_cast<std::uint64_t>((double(utime + stime) * 1e9) / double(clk_tck));
                next.push_back({tid, runtime_ns});

                if (seeded && print_out) {
                    std::uint64_t prev_ns = 0;
                    bool found = false;
                    for (const auto& e : prev) {
                        if (e.tid == tid) {
                            prev_ns = e.runtime_ns;
                            found = true;
                            break;
                        }
                    }
                    const std::uint64_t delta_ns =
                        (found && runtime_ns >= prev_ns) ? (runtime_ns - prev_ns) : 0ULL;
                    if (delta_ns == 0) {
                        continue;
                    }
                    Row row{};
                    row.tid = tid;
                    row.delta_ns = delta_ns;
                    const char* lparen = std::strchr(buf, '(');
                    if (lparen && rparen > lparen + 1) {
                        const std::size_t len =
                            std::min<std::size_t>(static_cast<std::size_t>(rparen - lparen - 1),
                                                  sizeof(row.name) - 1);
                        std::memcpy(row.name, lparen + 1, len);
                        row.name[len] = '\0';
                    }
                    if (row.name[0] == '\0') {
                        std::snprintf(row.name, sizeof(row.name), "tid:%d", tid);
                    }
                    rows.push_back(row);
                }
            }
            closedir(dir);
        }

        const bool was_seeded = seeded;
        prev = std::move(next);
        seeded = true;
        if (!print_out || !was_seeded || rows.empty() || frames == 0 || window_sec <= 0.0) {
            return;
        }
        std::uint64_t total_ns = 0;
        for (const auto& r : rows) {
            total_ns += r.delta_ns;
        }
        std::sort(rows.begin(), rows.end(),
                  [](const Row& a, const Row& b) { return a.delta_ns > b.delta_ns; });
        const double total_ms_pf = double(total_ns) / (double(frames) * 1e6);
        const double pct_all =
            (double(total_ns) / (window_sec * 1e9 * double(hw_threads))) * 100.0;
        std::printf("Thread CPU (ms/frame, total %.2f ms = %.1f%% of %ldT):",
                    total_ms_pf, pct_all, hw_threads);
        const std::size_t show = std::min<std::size_t>(rows.size(), 14);
        for (std::size_t i = 0; i < show; ++i) {
            const double ms = double(rows[i].delta_ns) / (double(frames) * 1e6);
            if (ms < 0.02 && i >= 6) {
                break;
            }
            std::printf("%s %s %.2f", i ? "," : "", rows[i].name, ms);
        }
        std::printf("\n");
    }
#endif

    std::mutex sensor_mutex;
    SensorSnapshot sensors{};

    std::mutex job_mutex;
    std::condition_variable cv;
    bool stop = false;
    bool has_hud_file = false;
    std::string pending_hud_file;
    std::string pending_stdout_log;
    std::vector<std::pair<std::string, std::string>> pending_file_appends;
    bool pending_cpu_sample = false;
    std::uint64_t pending_cpu_frames = 0;
    double pending_cpu_window = 0.0;
    bool pending_cpu_print = false;
    bool pending_stdout_flush = false;
    bool wake_sensors = false;
    std::thread worker;
};

void UpdateHudBreakdown(HudBreakdown& h) {
    using Clock = std::chrono::steady_clock;
    static bool first = true;
    static Clock::time_point last_time{};
    static Clock::time_point last_file_dump{};
    static std::uint64_t last_tsc = 0;
    static std::uint64_t last_frames = 0;
    static std::uint64_t last_fg_frames = 0;
    static std::uint64_t last_fg_hudless = 0, last_fg_dispatches = 0;
    static std::uint64_t last_draws = 0, last_dispatches = 0, last_submits = 0;
    static std::uint64_t last_idle_ns = 0, last_gnm_wait_ns = 0;
    static std::uint64_t last_main_cpu_ns = 0, last_main_cpu_frames = 0;
    static std::uint64_t last_pacer_sleep_ns = 0, last_pacer_frames = 0, last_main_sync_wait_ns = 0;
    static std::uint64_t last_ll_sleep_ns = 0;
    static std::uint64_t last_present_ns = 0, last_sync_rec_ns = 0, last_host_copy_ns = 0;
    static std::uint64_t last_pipe_drains = 0, last_pipe_drain_cyc = 0, last_pipe_busy_cyc = 0;
    static std::uint64_t last_pipe_pkts = 0, last_pipe_tasks = 0, last_res_pkts = 0,
                         last_res_busy_cyc = 0, last_res_wakes = 0, last_b_wait_res_cyc = 0;
    static std::uint64_t last_ring_bufs = 0, last_ring_copies = 0, last_ring_bytes = 0;
    static std::uint64_t last_fpso_hits = 0, last_fpso_full = 0;
    static std::uint64_t last_faults = 0, last_eop = 0;
    static std::uint64_t last_native_hits = 0, last_native_misses = 0;
    static std::uint64_t last_native_tex_hits = 0, last_native_tex_misses = 0;
    static std::uint64_t last_native_stream_draws = 0, last_legacy_stream_draws = 0;
    static std::uint64_t last_desc_saved = 0, last_desc_total = 0;
    static std::uint64_t last_hw_busy_ns = 0, last_hw_gap_ns = 0, last_hw_inter_gap_ns = 0,
                         last_hw_frames = 0;
    static std::array<std::uint64_t, BbStats::GpuCat_Count> last_hw_cat_ns{};
    static std::array<std::uint64_t, BbStats::GpuSub_Count> last_hw_subcat_ns{};
    static std::array<std::uint64_t, BbSections::Count> last_ca{}, last_cb{};

    const auto now = Clock::now();
    const std::uint64_t tsc = __rdtsc();
    const std::uint64_t cur_frames = BbStats::frame_number.load(std::memory_order_relaxed);
    if (first) {
        first = false;
        last_time = now;
        last_file_dump = now;
        last_tsc = tsc;
        last_frames = cur_frames;
        last_fg_frames = BbStats::fg_interpolated_frames.load(std::memory_order_relaxed);
        last_fg_hudless = BbStats::fg_hudless_frames.load(std::memory_order_relaxed);
        last_fg_dispatches = BbStats::fg_total_dispatches.load(std::memory_order_relaxed);
        last_draws = BbStats::draws.load(std::memory_order_relaxed);
        last_dispatches = BbStats::dispatches.load(std::memory_order_relaxed);
        last_submits = Vulkan::Scheduler::recorded_submissions.load(std::memory_order_relaxed);
        last_idle_ns = BbStats::gpu_idle_ns.load(std::memory_order_relaxed);
        last_gnm_wait_ns = BbStats::gnm_frame_wait_ns.load(std::memory_order_relaxed);
        last_main_cpu_ns = BbStats::main_cpu_busy_ns.load(std::memory_order_relaxed);
        last_main_cpu_frames = BbStats::main_cpu_frames.load(std::memory_order_relaxed);
        last_pacer_sleep_ns = BbStats::pacer_sleep_ns.load(std::memory_order_relaxed);
        last_pacer_frames = BbStats::pacer_frames.load(std::memory_order_relaxed);
        last_main_sync_wait_ns = BbStats::main_sync_wait_ns.load(std::memory_order_relaxed);
        last_ll_sleep_ns = BbStats::low_latency_sleep_ns.load(std::memory_order_relaxed);
        last_present_ns = BbStats::present_wait_ns.load(std::memory_order_relaxed);
        last_sync_rec_ns = BbStats::sync_recording_ns.load(std::memory_order_relaxed) +
                           BbStats::tick_wait_ns.load(std::memory_order_relaxed);
        last_host_copy_ns = BbStats::host_copies_wait_ns.load(std::memory_order_relaxed) +
                            BbStats::copy_threads_wait_ns.load(std::memory_order_relaxed);
        last_pipe_drains = BbSections::pipe_drains.load(std::memory_order_relaxed);
        last_pipe_drain_cyc = BbSections::pipe_drain_cycles.load(std::memory_order_relaxed);
        last_pipe_busy_cyc = BbSections::pipe_busy_cycles.load(std::memory_order_relaxed);
        last_pipe_pkts = BbSections::pipe_packets.load(std::memory_order_relaxed);
        last_pipe_tasks = BbSections::pipe_tasks.load(std::memory_order_relaxed);
        last_res_pkts = BbSections::resolve_packets.load(std::memory_order_relaxed);
        last_res_busy_cyc = BbSections::resolve_busy_cycles.load(std::memory_order_relaxed);
        last_res_wakes = BbSections::resolve_wakes.load(std::memory_order_relaxed);
        last_b_wait_res_cyc = BbSections::stage_b_wait_res_cycles.load(std::memory_order_relaxed);
        last_ring_bufs = BbSections::ring_buffers.load(std::memory_order_relaxed);
        last_ring_copies = BbSections::ring_copies.load(std::memory_order_relaxed);
        last_ring_bytes = BbSections::ring_bytes.load(std::memory_order_relaxed);
        last_fpso_hits = BbSections::fast_pso_hits.load(std::memory_order_relaxed);
        last_fpso_full = BbSections::fast_pso_full.load(std::memory_order_relaxed);
        last_faults = BbStats::tracker_faults_total.load(std::memory_order_relaxed);
        last_eop = BbStats::legacy_eop_decoded.load(std::memory_order_relaxed);
        last_native_hits = BbStats::native_buf_hits.load(std::memory_order_relaxed);
        last_native_misses = BbStats::native_buf_misses.load(std::memory_order_relaxed);
        last_native_tex_hits = BbStats::native_tex_hits.load(std::memory_order_relaxed);
        last_native_tex_misses = BbStats::native_tex_misses.load(std::memory_order_relaxed);
        last_native_stream_draws = BbStats::native_stream_draws.load(std::memory_order_relaxed);
        last_legacy_stream_draws = BbStats::legacy_stream_draws.load(std::memory_order_relaxed);
        last_desc_saved = BbStats::desc_push_saved.load(std::memory_order_relaxed);
        last_desc_total = BbStats::desc_push_total.load(std::memory_order_relaxed);
        last_hw_busy_ns = BbStats::hw_gpu_busy_ns.load(std::memory_order_relaxed);
        last_hw_gap_ns = BbStats::hw_gpu_gap_ns.load(std::memory_order_relaxed);
        last_hw_inter_gap_ns = BbStats::hw_gpu_inter_gap_ns.load(std::memory_order_relaxed);
        last_hw_frames = BbStats::hw_gpu_frames.load(std::memory_order_relaxed);
        for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
            last_hw_cat_ns[c] = BbStats::hw_gpu_cat_ns[c].load(std::memory_order_relaxed);
        }
        for (std::size_t sc = 0; sc < BbStats::GpuSub_Count; ++sc) {
            last_hw_subcat_ns[sc] = BbStats::hw_gpu_subcat_ns[sc].load(std::memory_order_relaxed);
        }
        for (std::size_t i = 0; i < BbSections::Count; ++i) {
            last_ca[i] = BbSections::cycles_a[i].load(std::memory_order_relaxed);
            last_cb[i] = BbSections::cycles_b[i].load(std::memory_order_relaxed);
        }
        present_ms_sum_accum = 0.0;
        present_ms_sq_sum_accum = 0.0;
        present_ms_count_accum = 0;
        return;
    }

    const double dt = std::chrono::duration<double>(now - last_time).count();
    if (dt < 0.35) {
        return;
    }
    AsyncTelemetryWorker::Get().CopySensorsInto(h);
    const std::uint32_t raw_df32 =
        static_cast<std::uint32_t>(cur_frames) - static_cast<std::uint32_t>(last_frames);
    const std::uint64_t df = raw_df32 > 0 ? static_cast<std::uint64_t>(raw_df32) : 1ULL;
    const double inv_f = 1.0 / double(df);
    const std::uint64_t dtsc = tsc > last_tsc ? tsc - last_tsc : 1;
    const double cyc_per_ms = double(dtsc) / (dt * 1000.0);
    const auto cyc_to_ms = [&](std::uint64_t c) -> float {
        return cyc_per_ms > 0.0 ? float((double(c) / cyc_per_ms) * inv_f) : 0.0f;
    };
    const auto ns_to_ms = [&](std::uint64_t ns) -> float {
        return float((double(ns) * 1e-6) * inv_f);
    };

    const std::uint64_t cur_draws = BbStats::draws.load(std::memory_order_relaxed);
    const std::uint64_t cur_dispatches = BbStats::dispatches.load(std::memory_order_relaxed);
    const std::uint64_t cur_submits =
        Vulkan::Scheduler::recorded_submissions.load(std::memory_order_relaxed);
    const std::uint64_t cur_idle_ns = BbStats::gpu_idle_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_gnm_wait_ns = BbStats::gnm_frame_wait_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_main_cpu_ns = BbStats::main_cpu_busy_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_main_cpu_frames = BbStats::main_cpu_frames.load(std::memory_order_relaxed);
    const std::uint64_t cur_pacer_sleep_ns = BbStats::pacer_sleep_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_pacer_frames = BbStats::pacer_frames.load(std::memory_order_relaxed);
    const std::uint64_t cur_main_sync_wait_ns =
        BbStats::main_sync_wait_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_ll_sleep_ns =
        BbStats::low_latency_sleep_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_present_ns = BbStats::present_wait_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_sync_rec_ns = BbStats::sync_recording_ns.load(std::memory_order_relaxed) +
                                          BbStats::tick_wait_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_host_copy_ns =
        BbStats::host_copies_wait_ns.load(std::memory_order_relaxed) +
        BbStats::copy_threads_wait_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_pipe_drains = BbSections::pipe_drains.load(std::memory_order_relaxed);
    const std::uint64_t cur_pipe_drain_cyc =
        BbSections::pipe_drain_cycles.load(std::memory_order_relaxed);
    const std::uint64_t cur_pipe_busy_cyc =
        BbSections::pipe_busy_cycles.load(std::memory_order_relaxed);
    const std::uint64_t cur_pipe_pkts = BbSections::pipe_packets.load(std::memory_order_relaxed);
    const std::uint64_t cur_pipe_tasks = BbSections::pipe_tasks.load(std::memory_order_relaxed);
    const std::uint64_t cur_res_pkts = BbSections::resolve_packets.load(std::memory_order_relaxed);
    const std::uint64_t cur_res_busy_cyc =
        BbSections::resolve_busy_cycles.load(std::memory_order_relaxed);
    const std::uint64_t cur_res_wakes = BbSections::resolve_wakes.load(std::memory_order_relaxed);
    const std::uint64_t cur_b_wait_res_cyc =
        BbSections::stage_b_wait_res_cycles.load(std::memory_order_relaxed);
    const std::uint64_t cur_ring_bufs = BbSections::ring_buffers.load(std::memory_order_relaxed);
    const std::uint64_t cur_ring_copies = BbSections::ring_copies.load(std::memory_order_relaxed);
    const std::uint64_t cur_ring_bytes = BbSections::ring_bytes.load(std::memory_order_relaxed);
    const std::uint64_t cur_fpso_hits = BbSections::fast_pso_hits.load(std::memory_order_relaxed);
    const std::uint64_t cur_fpso_full = BbSections::fast_pso_full.load(std::memory_order_relaxed);
    const std::uint64_t cur_faults =
        BbStats::tracker_faults_total.load(std::memory_order_relaxed);
    const std::uint64_t cur_eop = BbStats::legacy_eop_decoded.load(std::memory_order_relaxed);
    const std::uint64_t cur_native_hits =
        BbStats::native_buf_hits.load(std::memory_order_relaxed);
    const std::uint64_t cur_native_misses =
        BbStats::native_buf_misses.load(std::memory_order_relaxed);
    const std::uint64_t cur_native_tex_hits =
        BbStats::native_tex_hits.load(std::memory_order_relaxed);
    const std::uint64_t cur_native_tex_misses =
        BbStats::native_tex_misses.load(std::memory_order_relaxed);
    const std::uint64_t cur_native_stream_draws =
        BbStats::native_stream_draws.load(std::memory_order_relaxed);
    const std::uint64_t cur_legacy_stream_draws =
        BbStats::legacy_stream_draws.load(std::memory_order_relaxed);
    const std::uint64_t cur_desc_saved =
        BbStats::desc_push_saved.load(std::memory_order_relaxed);
    const std::uint64_t cur_desc_total =
        BbStats::desc_push_total.load(std::memory_order_relaxed);
    const std::uint64_t cur_hw_busy_ns =
        BbStats::hw_gpu_busy_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_hw_gap_ns =
        BbStats::hw_gpu_gap_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_hw_inter_gap_ns =
        BbStats::hw_gpu_inter_gap_ns.load(std::memory_order_relaxed);
    const std::uint64_t cur_hw_frames =
        BbStats::hw_gpu_frames.load(std::memory_order_relaxed);
    std::array<std::uint64_t, BbStats::GpuCat_Count> cur_hw_cat_ns{};
    for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
        cur_hw_cat_ns[c] = BbStats::hw_gpu_cat_ns[c].load(std::memory_order_relaxed);
    }
    std::array<std::uint64_t, BbStats::GpuSub_Count> cur_hw_subcat_ns{};
    for (std::size_t sc = 0; sc < BbStats::GpuSub_Count; ++sc) {
        cur_hw_subcat_ns[sc] = BbStats::hw_gpu_subcat_ns[sc].load(std::memory_order_relaxed);
    }

    const auto safe_delta = [](std::uint64_t cur, std::uint64_t last) -> std::uint64_t {
        return cur >= last ? (cur - last) : cur;
    };

    std::array<std::uint64_t, BbSections::Count> dca{}, dcb{};
    for (std::size_t i = 0; i < BbSections::Count; ++i) {
        const std::uint64_t ca = BbSections::cycles_a[i].load(std::memory_order_relaxed);
        const std::uint64_t cb = BbSections::cycles_b[i].load(std::memory_order_relaxed);
        dca[i] = safe_delta(ca, last_ca[i]);
        dcb[i] = safe_delta(cb, last_cb[i]);
        last_ca[i] = ca;
        last_cb[i] = cb;
    }

    const std::uint64_t d_draws = safe_delta(cur_draws, last_draws);
    const std::uint64_t d_dispatches = safe_delta(cur_dispatches, last_dispatches);
    const std::uint64_t d_submits = safe_delta(cur_submits, last_submits);
    const std::uint64_t d_faults = safe_delta(cur_faults, last_faults);
    const std::uint64_t dh = safe_delta(cur_native_hits, last_native_hits);
    const std::uint64_t dm = safe_delta(cur_native_misses, last_native_misses);
    const std::uint64_t dth = safe_delta(cur_native_tex_hits, last_native_tex_hits);
    const std::uint64_t dtm = safe_delta(cur_native_tex_misses, last_native_tex_misses);
    const std::uint64_t dns = safe_delta(cur_native_stream_draws, last_native_stream_draws);
    const std::uint64_t dls = safe_delta(cur_legacy_stream_draws, last_legacy_stream_draws);
    const std::uint64_t dds = safe_delta(cur_desc_saved, last_desc_saved);
    const std::uint64_t ddt = safe_delta(cur_desc_total, last_desc_total);

    const std::uint64_t cur_fg_frames =
        BbStats::fg_interpolated_frames.load(std::memory_order_relaxed);
    const std::uint64_t cur_fg_hudless =
        BbStats::fg_hudless_frames.load(std::memory_order_relaxed);
    const std::uint64_t cur_fg_dispatches =
        BbStats::fg_total_dispatches.load(std::memory_order_relaxed);
    const std::uint64_t d_fg = safe_delta(cur_fg_frames, last_fg_frames);
    const std::uint64_t d_fg_hudless = safe_delta(cur_fg_hudless, last_fg_hudless);
    const std::uint64_t d_fg_disp = safe_delta(cur_fg_dispatches, last_fg_dispatches);
    last_fg_frames = cur_fg_frames;
    last_fg_hudless = cur_fg_hudless;
    last_fg_dispatches = cur_fg_dispatches;

    const std::uint64_t disp_frames = df + d_fg;
    h.base_fps = float(double(df) / dt);
    h.fps = float(double(disp_frames) / dt);
    h.frame_ms = float((dt * 1000.0) / double(disp_frames));
    h.fg_active = d_fg > 0;
    h.fg_mult =
        h.fg_active ? std::clamp(BbStats::fg_multiplier.load(std::memory_order_relaxed), 2, 4) : 1;
    h.fg_backend = h.fg_active ? BbStats::fg_backend.load(std::memory_order_relaxed) : 0;
    if (d_fg_disp > 0) {
        h.fg_hudless_pct = float(100.0 * double(d_fg_hudless) / double(d_fg_disp));
    } else if (!h.fg_active) {
        h.fg_hudless_pct = 0.0f;
    }
    if (present_ms_count_accum > 1) {
        const double mean_p = present_ms_sum_accum / double(present_ms_count_accum);
        const double var_p =
            std::max(0.0, (present_ms_sq_sum_accum / double(present_ms_count_accum)) - mean_p * mean_p);
        h.jitter_ms = float(std::sqrt(var_p));
    } else {
        h.jitter_ms = 0.0f;
    }
    h.draws_pf = float(double(d_draws) * inv_f);
    h.dispatches_pf = float(double(d_dispatches) * inv_f);
    h.submits_pf = float(double(d_submits) * inv_f);
    h.drains_pf = float(double(safe_delta(cur_pipe_drains, last_pipe_drains)) * inv_f);
    h.faults_ps = float(double(d_faults) / dt);
    h.eop_pf = float(double(safe_delta(cur_eop, last_eop)) * inv_f);
    h.native_buf_pct = (dh + dm) > 0 ? float(100.0 * double(dh) / double(dh + dm)) : 0.0f;
    h.native_tex_pct = (dth + dtm) > 0 ? float(100.0 * double(dth) / double(dth + dtm)) : 0.0f;
    h.native_stream_pct = (dns + dls) > 0 ? float(100.0 * double(dns) / double(dns + dls)) : 0.0f;
    h.desc_saved_pct = ddt > 0 ? float(100.0 * double(dds) / double(ddt)) : 0.0f;

    const std::uint64_t d_hw_frames = safe_delta(cur_hw_frames, last_hw_frames);
    if (d_hw_frames > 0) {
        h.has_hw_gpu = true;
        const double inv_hw_f = 1.0 / double(d_hw_frames);
        h.hw_gpu_busy_ms = float(double(safe_delta(cur_hw_busy_ns, last_hw_busy_ns)) * 1e-6 * inv_hw_f);
        h.hw_gpu_gap_ms = float(double(safe_delta(cur_hw_gap_ns, last_hw_gap_ns)) * 1e-6 * inv_hw_f);
        h.hw_gpu_inter_gap_ms =
            float(double(safe_delta(cur_hw_inter_gap_ns, last_hw_inter_gap_ns)) * 1e-6 * inv_hw_f);
        std::size_t top_c = 0;
        float top_ms = -1.0f;
        for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
            const float c_ms =
                float(double(safe_delta(cur_hw_cat_ns[c], last_hw_cat_ns[c])) * 1e-6 * inv_hw_f);
            h.hw_gpu_cat_ms[c] = c_ms;
            if (c_ms > top_ms) {
                top_ms = c_ms;
                top_c = c;
            }
        }
        for (std::size_t sc = 0; sc < BbStats::GpuSub_Count; ++sc) {
            h.hw_gpu_subcat_ms[sc] = float(
                double(safe_delta(cur_hw_subcat_ns[sc], last_hw_subcat_ns[sc])) * 1e-6 * inv_hw_f);
        }
        h.top_gpu_cat = top_c;
    }

    h.idle_a_ms = ns_to_ms(safe_delta(cur_idle_ns, last_idle_ns));
    const float raw_gnm_wait_ms = ns_to_ms(safe_delta(cur_gnm_wait_ns, last_gnm_wait_ns));
    const std::uint64_t d_main_cpu_frames = safe_delta(cur_main_cpu_frames, last_main_cpu_frames);
    if (d_main_cpu_frames > 0) {
        const float raw_main_cpu_ms = float(double(safe_delta(cur_main_cpu_ns, last_main_cpu_ns)) *
                                            1e-6 / double(d_main_cpu_frames));
        // Report MOMainThread's true CLOCK_THREAD_CPUTIME_ID unclamped by Stage A's busy time:
        // MOMainThread runs in parallel on CCD0 Core 0 whether DrawPipe is on or off.
        h.game_cpu_work_ms = std::clamp(raw_main_cpu_ms, 0.02f, std::max(0.02f, h.frame_ms));
        const float max_non_cpu_ms = std::max(0.0f, h.frame_ms - h.game_cpu_work_ms);
        h.gnm_wait_ms = std::min(raw_gnm_wait_ms, max_non_cpu_ms);
        h.fps_cap_sleep_ms = 0.0f;
        h.ll_sleep_ms = 0.0f;
    } else {
        h.game_cpu_work_ms = h.idle_a_ms;
        h.gnm_wait_ms = std::min(raw_gnm_wait_ms, h.frame_ms);
        h.fps_cap_sleep_ms = 0.0f;
        h.ll_sleep_ms = 0.0f;
    }

    const float a_decode_ms = cyc_to_ms(dca[BbSections::ADecode]);
    h.a_ring_ms = cyc_to_ms(dca[BbSections::ARing]);
    h.a_drain_ms = cyc_to_ms(safe_delta(cur_pipe_drain_cyc, last_pipe_drain_cyc));
    h.a_flush_ms = cyc_to_ms(dca[BbSections::Flush]);
    h.a_pm4_pipe_ms = std::max(0.0f, a_decode_ms - h.a_ring_ms);
    h.a_total_ms = h.a_pm4_pipe_ms + h.a_ring_ms + h.a_drain_ms;

    h.gpu_present_ms = ns_to_ms(safe_delta(cur_present_ns, last_present_ns));
    const float raw_sync_rec_ms = ns_to_ms(safe_delta(cur_sync_rec_ns, last_sync_rec_ns));
    h.sync_rec_ms = std::max(0.0f, raw_sync_rec_ms - h.gpu_present_ms);
    h.host_copy_ms = ns_to_ms(safe_delta(cur_host_copy_ns, last_host_copy_ns));

    const float raw_b_total_ms = cyc_to_ms(safe_delta(cur_pipe_busy_cyc, last_pipe_busy_cyc));
    h.b_total_ms = std::max(0.0f, raw_b_total_ms - h.gpu_present_ms);
    const std::uint64_t b_vert_idx_cyc =
        dcb[BbSections::ResolveVertexBuffers] + dcb[BbSections::ResolveIndexBuffer];
    h.b_obtain_ms = cyc_to_ms(dcb[BbSections::ObtainBuffer]);
    h.b_vram_ms = cyc_to_ms(dcb[BbSections::ObtainVram]);
    h.b_bind_buf_ms = cyc_to_ms(dcb[BbSections::BindBuffers]);
    h.b_vtx_idx_ms = cyc_to_ms(b_vert_idx_cyc);
    h.b_bind_tex_ms = cyc_to_ms(dcb[BbSections::BindTextures]);
    h.b_pipe_bind_ms = cyc_to_ms(dcb[BbSections::PipelineBind]);
    h.b_prep_state_ms = cyc_to_ms(dcb[BbSections::PrepareRenderState]);
    h.b_begin_rp_ms = cyc_to_ms(dcb[BbSections::BeginRendering]);
    h.b_emit_vtx_ms = cyc_to_ms(dcb[BbSections::EmitVertexBuffers]);
    h.b_dyn_state_ms = cyc_to_ms(dcb[BbSections::UpdateDynamicState]);
    h.b_kick_ms = cyc_to_ms(dcb[BbSections::Kick]);
    // Fold ObtainVram into Buffers and DispatchRecord into RenderPass+Draw/Disp so all 5 sub-rows
    // stay permanently visible without flickering legacy rows.
    h.b_buffers_ms = h.b_bind_buf_ms + h.b_vtx_idx_ms + h.b_vram_ms;
    h.b_tex_desc_ms = h.b_bind_tex_ms + h.b_pipe_bind_ms;
    h.b_motion_hle_ms = cyc_to_ms(dcb[BbSections::Motion] +
                                  dcb[BbSections::Preupload] + dcb[BbSections::DispatchRecord]);
    h.b_state_pass_ms = h.b_prep_state_ms + h.b_begin_rp_ms + h.b_emit_vtx_ms +
                        h.b_dyn_state_ms + h.b_kick_ms + h.b_motion_hle_ms;
    h.b_tasks_ms = std::max(0.0f, cyc_to_ms(dcb[BbSections::Task]) - h.gpu_present_ms);
    h.b_packet_misc_ms =
        std::max(0.0f, h.b_total_ms - (h.b_buffers_ms + h.b_tex_desc_ms + h.b_state_pass_ms +
                                       h.b_tasks_ms));
    h.b_flush_ms = cyc_to_ms(dcb[BbSections::Flush]);
    h.b_busy_pct =
        h.frame_ms > 0.01f ? std::clamp(100.0f * h.b_total_ms / h.frame_ms, 0.0f, 100.0f) : 0.0f;

    h.pipe_pkts_pf = float(double(safe_delta(cur_pipe_pkts, last_pipe_pkts)) * inv_f);
    h.pipe_tasks_pf = float(double(safe_delta(cur_pipe_tasks, last_pipe_tasks)) * inv_f);
    h.resolve_pkts_pf = float(double(safe_delta(cur_res_pkts, last_res_pkts)) * inv_f);
    h.resolve_busy_ms = cyc_to_ms(safe_delta(cur_res_busy_cyc, last_res_busy_cyc));
    h.resolve_wakes_pf = float(double(safe_delta(cur_res_wakes, last_res_wakes)) * inv_f);
    h.stage_b_wait_res_ms = cyc_to_ms(safe_delta(cur_b_wait_res_cyc, last_b_wait_res_cyc));
    h.ring_bufs_pf = float(double(safe_delta(cur_ring_bufs, last_ring_bufs)) * inv_f);
    h.ring_copies_pf = float(double(safe_delta(cur_ring_copies, last_ring_copies)) * inv_f);
    h.ring_kib_pf = float((double(safe_delta(cur_ring_bytes, last_ring_bytes)) / 1024.0) * inv_f);
    const float b_draw_rec_ms = cyc_to_ms(dcb[BbSections::DrawRecord]);
    const float b_disp_rec_ms = cyc_to_ms(dcb[BbSections::DispatchRecord]);
    const float b_packet_ms = std::max(0.0f, cyc_to_ms(dcb[BbSections::Packet]) - h.gpu_present_ms);
    h.b_unpack_ms = std::max(0.0f, b_packet_ms - b_draw_rec_ms - h.b_tasks_ms - b_disp_rec_ms);
    h.b_draw_misc_ms = std::max(0.0f, b_draw_rec_ms - (h.b_buffers_ms + h.b_tex_desc_ms +
                                                       h.b_state_pass_ms));
    h.b_occ_sort_ms = cyc_to_ms(dcb[BbSections::BOccSort]);
    h.b_draw_emit_ms = cyc_to_ms(dcb[BbSections::BDrawEmit]);

    // Stage A granular X-Ray breakdown:
    // - Pipelined mode (Stage B active): real 5-way breakdown from BbSections::cycles_a:
    //   2a. PM4 Decode & Regs | 2b. FastPSO Select | 2c. PostDraw & Pack | 2d. Ring Consts | 2e. Misc & Sync
    // - Direct Inline mode (Stage B inactive): legacy 5-way inline Vulkan breakdown.
    const float a_tasks_ms = std::max(0.0f, cyc_to_ms(dca[BbSections::Task]) - h.gpu_present_ms);
    const float a_sync_base_ms = h.a_flush_ms + a_tasks_ms + h.a_drain_ms;
    const float a_draw_ms = cyc_to_ms(dca[BbSections::ADraw]);
    const float a_pipeline_ms = cyc_to_ms(dca[BbSections::APipeline]);
    const float a_postdraw_ms = cyc_to_ms(dca[BbSections::APostDraw]);
    h.a_prepared_ms = cyc_to_ms(dca[BbSections::APrepared]);
    h.a_cull_batch_ms = cyc_to_ms(dca[BbSections::ACullBatch]);
    h.a_cull_micro_ms = cyc_to_ms(dca[BbSections::ACullMicro]);
    h.a_cull_vsm_ms = cyc_to_ms(dca[BbSections::ACullVsm]);
    h.a_cull_light_ms = cyc_to_ms(dca[BbSections::ACullLight]);
    h.a_cull_vel_ms = cyc_to_ms(dca[BbSections::ACullVel]);
    h.a_cull_vfx_ms = cyc_to_ms(dca[BbSections::ACullVfx]);
    h.a_fpso_sig_ms = cyc_to_ms(dca[BbSections::AFpsoSig]);
    h.a_fpso_flat_ms = cyc_to_ms(dca[BbSections::AFpsoFlat]);
    h.a_fpso_match_ms = cyc_to_ms(dca[BbSections::AFpsoMatch]);
    const std::uint64_t dfh = safe_delta(cur_fpso_hits, last_fpso_hits);
    const std::uint64_t dff = safe_delta(cur_fpso_full, last_fpso_full);
    h.fast_pso_hit_pct = (dfh + dff) > 0 ? float(100.0 * double(dfh) / double(dfh + dff)) : 100.0f;
    h.fast_pso_full_pf = float(double(dff) * inv_f);
    h.a_sync_base_ms = a_sync_base_ms;
    h.a_pipelined_breakdown = (h.b_total_ms >= 0.02f);
    if (h.a_pipelined_breakdown) {
        const float a_post_only_ms = std::max(0.0f, a_postdraw_ms - h.a_ring_ms);
        const float a_draw_misc_ms = std::max(0.0f, a_draw_ms - a_pipeline_ms - a_postdraw_ms);
        h.a_buf_ring_ms = a_pipeline_ms;      // 2b. FastPSO Select
        h.a_tex_desc_ms = a_post_only_ms;     // 2c. PostDraw & Pack
        h.a_state_draw_ms = h.a_ring_ms;      // 2d. Ring Consts
        h.a_submit_sync_ms = a_draw_misc_ms + a_sync_base_ms; // 2e. Draw Misc & Sync
        h.a_decode_pso_ms = std::max(
            0.0f, h.a_total_ms - (h.a_buf_ring_ms + h.a_tex_desc_ms + h.a_state_draw_ms +
                                  h.a_submit_sync_ms));       // 2a. PM4 Decode & Regs
    } else {
        const float a_buf_only_ms = cyc_to_ms(dca[BbSections::BindBuffers] +
                                              dca[BbSections::ResolveVertexBuffers] +
                                              dca[BbSections::ResolveIndexBuffer]);
        h.a_buf_ring_ms = a_buf_only_ms + h.a_ring_ms;
        h.a_tex_desc_ms = cyc_to_ms(dca[BbSections::BindTextures] + dca[BbSections::PipelineBind]);
        const float a_draw_disp_total_ms =
            cyc_to_ms(dca[BbSections::DrawRecord] + dca[BbSections::DispatchRecord]);
        h.a_state_draw_ms = std::max(
            0.0f, a_draw_disp_total_ms - (a_buf_only_ms + h.a_tex_desc_ms));
        h.a_submit_sync_ms = a_sync_base_ms;
        h.a_decode_pso_ms = std::max(0.0f, h.a_total_ms - (h.a_buf_ring_ms + h.a_tex_desc_ms +
                                                           h.a_state_draw_ms + h.a_submit_sync_ms));
        // Mirror unified thread Vulkan sub-sections into `B_Sub` telemetry so `[bb_frame]`
        // shows exact per-function timing in 2-pipeline mode too.
        h.b_bind_buf_ms = cyc_to_ms(dca[BbSections::BindBuffers]);
        h.b_vtx_idx_ms = cyc_to_ms(dca[BbSections::ResolveVertexBuffers] +
                                   dca[BbSections::ResolveIndexBuffer]);
        h.b_bind_tex_ms = cyc_to_ms(dca[BbSections::BindTextures]);
        h.b_pipe_bind_ms = cyc_to_ms(dca[BbSections::PipelineBind]);
        h.b_prep_state_ms = cyc_to_ms(dca[BbSections::PrepareRenderState]);
        h.b_begin_rp_ms = cyc_to_ms(dca[BbSections::BeginRendering]);
        h.b_emit_vtx_ms = cyc_to_ms(dca[BbSections::EmitVertexBuffers]);
        h.b_dyn_state_ms = cyc_to_ms(dca[BbSections::UpdateDynamicState]);
        h.b_kick_ms = cyc_to_ms(dca[BbSections::Kick]);
        h.b_motion_hle_ms = cyc_to_ms(dca[BbSections::Motion] + dca[BbSections::Preupload] +
                                      dca[BbSections::DispatchRecord]);
        h.b_occ_sort_ms = cyc_to_ms(dca[BbSections::BOccSort]);
        h.b_draw_emit_ms = cyc_to_ms(dca[BbSections::BDrawEmit]);
        const float u_state_sum = h.b_prep_state_ms + h.b_begin_rp_ms + h.b_emit_vtx_ms +
                                  h.b_dyn_state_ms + h.b_kick_ms + h.b_motion_hle_ms;
        h.b_draw_misc_ms = std::max(
            0.0f, cyc_to_ms(dca[BbSections::DrawRecord]) - (a_buf_only_ms + h.a_tex_desc_ms +
                                                            u_state_sum));
    }

    // CPU 1 (Main Thread) 5-bucket X-Ray breakdown for live F9 overlay (zero overhead: ~50 tasks/f).
    if (BbSections::main_xray.installed.load(std::memory_order_relaxed)) {
        static std::array<std::uint64_t, BbSections::MainXRay::MaxGroups> last_hud_t0{};
        static std::array<std::int8_t, BbSections::MainXRay::MaxGroups> bucket_cache{};
        static bool hud_mx_seeded = false;
        const std::size_t gcnt = std::min<std::size_t>(
            BbSections::main_xray.group_count.load(std::memory_order_acquire),
            BbSections::MainXRay::MaxGroups);
        std::array<std::uint64_t, 5> b_cyc{};
        for (std::size_t g = 0; g < gcnt; ++g) {
            const std::uint64_t cur_c =
                BbSections::main_xray.cycles_t0[g].load(std::memory_order_relaxed);
            const std::uint64_t dc =
                (hud_mx_seeded && cur_c >= last_hud_t0[g]) ? (cur_c - last_hud_t0[g]) : 0ULL;
            last_hud_t0[g] = cur_c;
            if (dc == 0) {
                continue;
            }
            std::int8_t b = bucket_cache[g];
            if (b == 0 && BbSections::main_xray.name_ready[g].load(std::memory_order_acquire)) {
                const char* nm = BbSections::main_xray.names[g];
                if (std::strcmp(nm, "AdhocDraw") == 0) {
                    b = 1;
                } else if (std::strcmp(nm, "MoveMapStep") == 0) {
                    b = 2;
                } else if (std::strcmp(nm, "GraphicsStep") == 0 ||
                           std::strcmp(nm, "LocationStep") == 0) {
                    b = 3;
                } else if (std::strncmp(nm, "Havok", 5) == 0) {
                    b = 4;
                } else {
                    b = 5;
                }
                bucket_cache[g] = b;
            }
            const std::size_t bi = (b >= 1 && b <= 5) ? static_cast<std::size_t>(b - 1) : 4u;
            b_cyc[bi] += dc;
        }
        if (hud_mx_seeded && (b_cyc[0] + b_cyc[1] + b_cyc[2] + b_cyc[3] + b_cyc[4]) > 0) {
            h.c1_xray_valid = true;
            h.c1_adhoc_ms = cyc_to_ms(b_cyc[0]);
            h.c1_movemap_ms = cyc_to_ms(b_cyc[1]);
            h.c1_gfx_loc_ms = cyc_to_ms(b_cyc[2]);
            h.c1_havok_ms = cyc_to_ms(b_cyc[3]);
            h.c1_misc_ms = cyc_to_ms(b_cyc[4]);
            const float c1_tasks_sum = h.c1_adhoc_ms + h.c1_movemap_ms + h.c1_gfx_loc_ms +
                                       h.c1_havok_ms + h.c1_misc_ms;
            h.c1_other_ms = std::max(0.0f, h.game_cpu_work_ms - c1_tasks_sum);
        }
        hud_mx_seeded = true;
    }

    const auto effective_fps_cap = []() noexcept -> int {
        if (BbFrameRate::Unlocked()) {
            return BbFrameRate::EffectiveLimit();
        }
        if (const int live = BbFrameRate::EffectiveLimit(); live > 0) {
            return live;
        }
        static const int env_cap = [] {
            if (const char* lim = std::getenv("BB_FPS_LIMIT"); lim && std::atoi(lim) > 0) {
                return std::atoi(lim);
            }
            if (const char* fps = std::getenv("BB_FPS");
                fps && *fps && std::strcmp(fps, "uncap") != 0 && std::atoi(fps) > 0) {
                return std::atoi(fps);
            }
            return 0;
        }();
        return env_cap;
    };
    const int fps_cap = effective_fps_cap();
    h.fps_cap_active = fps_cap;
    const std::uint64_t d_pacer_frames = safe_delta(cur_pacer_frames, last_pacer_frames);
    if (d_pacer_frames > 0) {
        const float max_non_cpu_ms = std::max(0.0f, h.frame_ms - h.game_cpu_work_ms - h.gnm_wait_ms);
        const float measured_pacer_sleep_ms =
            float(double(safe_delta(cur_pacer_sleep_ns, last_pacer_sleep_ns)) * 1e-6 /
                  double(d_pacer_frames));
        const float measured_ll_sleep_ms =
            float(double(safe_delta(cur_ll_sleep_ns, last_ll_sleep_ns)) * 1e-6 /
                  double(d_pacer_frames));
        h.fps_cap_sleep_ms =
            fps_cap > 0 ? std::clamp(measured_pacer_sleep_ms, 0.0f, max_non_cpu_ms) : 0.0f;
        h.ll_sleep_ms = std::clamp(measured_ll_sleep_ms, 0.0f,
                                   std::max(0.0f, max_non_cpu_ms - h.fps_cap_sleep_ms));
        const float raw_sync_wait_ms =
            d_main_cpu_frames > 0
                ? float(double(safe_delta(cur_main_sync_wait_ns, last_main_sync_wait_ns)) * 1e-6 /
                        double(d_main_cpu_frames))
                : 0.0f;
        h.main_sync_wait_ms = std::clamp(
            raw_sync_wait_ms - h.gnm_wait_ms, 0.0f,
            std::max(0.0f, max_non_cpu_ms - h.fps_cap_sleep_ms - h.ll_sleep_ms));
    } else if (fps_cap > 0 && d_main_cpu_frames > 0) {
        const float max_pipeline_ms = std::max(
            {h.game_cpu_work_ms + h.gnm_wait_ms, h.a_total_ms, h.b_total_ms, h.hw_gpu_busy_ms});
        const float max_sleep_ms =
            std::max(0.0f, h.frame_ms - h.game_cpu_work_ms - h.gnm_wait_ms);
        const float measured_ll_sleep_ms =
            float(double(safe_delta(cur_ll_sleep_ns, last_ll_sleep_ns)) * 1e-6 /
                  double(d_main_cpu_frames));
        h.ll_sleep_ms = std::clamp(measured_ll_sleep_ms, 0.0f, max_sleep_ms);
        h.fps_cap_sleep_ms = std::clamp(h.frame_ms - max_pipeline_ms - h.ll_sleep_ms, 0.0f,
                                        std::max(0.0f, max_sleep_ms - h.ll_sleep_ms));
        h.main_sync_wait_ms = 0.0f;
    } else {
        h.ll_sleep_ms = 0.0f;
        h.main_sync_wait_ms = 0.0f;
    }

    // Exact 15.0-second wall-clock sliding average across all active render scenes
    // (including <300-draw interiors/menus after occlusion/batch culling). Automatically
    // resets on FPS cap / AA / upscaler / render-scale changes so stale regime samples
    // never linger after toggling settings.
    static HudSlidingWindow win{};
    static bool has_prev_mode = false;
    static std::uint64_t prev_mode_sig = 0;
    const auto& cfg_s = BbSettings::Get();
    const std::uint64_t mode_sig =
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(fps_cap)) << 32) ^
        (static_cast<std::uint64_t>(static_cast<std::uint8_t>(BbSettings::EffectiveUpscaler())) << 24) ^
        (static_cast<std::uint64_t>(static_cast<std::uint8_t>(cfg_s.aa_mode.load(std::memory_order_relaxed))) << 16) ^
        (static_cast<std::uint64_t>(static_cast<std::uint16_t>(cfg_s.active_render_width.load(std::memory_order_relaxed))) << 48) ^
        static_cast<std::uint64_t>(static_cast<std::uint16_t>(cfg_s.active_render_height.load(std::memory_order_relaxed)));
    const bool mode_changed = has_prev_mode && (mode_sig != prev_mode_sig);
    has_prev_mode = true;
    prev_mode_sig = mode_sig;
    if (reset_hud_avg.exchange(false, std::memory_order_relaxed) || mode_changed) {
        win.Reset();
    }
    const float gpu_wait_now_ms = h.gpu_present_ms + h.sync_rec_ms + h.host_copy_ms;
    if (raw_df32 > 0 && dt > 0.0 && dt <= 5.0 && h.draws_pf >= 1.0f) {
        const double f_weight = double(df);
        HudSampleSlot s{};
        s.end_time = now;
        s.frames = df;
        s.fg_frames = d_fg;
        s.time_s = dt;
        s.present_ms_sum = present_ms_sum_accum;
        s.present_ms_sq_sum = present_ms_sq_sum_accum;
        s.present_ms_count = present_ms_count_accum;
        s.draws = d_draws;
        s.dispatches = d_dispatches;
        s.submits = d_submits;
        s.faults = d_faults;
        s.native_buf_hits = dh;
        s.native_buf_total = dh + dm;
        s.native_tex_hits = dth;
        s.native_tex_total = dth + dtm;
        s.native_stream_hits = dns;
        s.native_stream_total = dns + dls;
        s.desc_saved = dds;
        s.desc_total = ddt;
        s.idle_a_ms = double(h.idle_a_ms) * f_weight;
        s.gnm_wait_ms = double(h.gnm_wait_ms) * f_weight;
        s.game_cpu_work_ms = double(h.game_cpu_work_ms) * f_weight;
        s.c1_adhoc_ms = double(h.c1_adhoc_ms) * f_weight;
        s.c1_movemap_ms = double(h.c1_movemap_ms) * f_weight;
        s.c1_gfx_loc_ms = double(h.c1_gfx_loc_ms) * f_weight;
        s.c1_havok_ms = double(h.c1_havok_ms) * f_weight;
        s.c1_misc_ms = double(h.c1_misc_ms) * f_weight;
        s.c1_other_ms = double(h.c1_other_ms) * f_weight;
        s.fps_cap_sleep_ms = double(h.fps_cap_sleep_ms) * f_weight;
        s.ll_sleep_ms = double(h.ll_sleep_ms) * f_weight;
        s.main_sync_wait_ms = double(h.main_sync_wait_ms) * f_weight;
        s.a_pm4_pipe_ms = double(h.a_pm4_pipe_ms) * f_weight;
        s.a_ring_ms = double(h.a_ring_ms) * f_weight;
        s.a_drain_ms = double(h.a_drain_ms) * f_weight;
        s.a_decode_pso_ms = double(h.a_decode_pso_ms) * f_weight;
        s.a_buf_ring_ms = double(h.a_buf_ring_ms) * f_weight;
        s.a_tex_desc_ms = double(h.a_tex_desc_ms) * f_weight;
        s.a_state_draw_ms = double(h.a_state_draw_ms) * f_weight;
        s.a_submit_sync_ms = double(h.a_submit_sync_ms) * f_weight;
        s.b_total_ms = double(h.b_total_ms) * f_weight;
        s.b_buffers_ms = double(h.b_buffers_ms) * f_weight;
        s.b_tex_desc_ms = double(h.b_tex_desc_ms) * f_weight;
        s.b_state_pass_ms = double(h.b_state_pass_ms) * f_weight;
        s.b_tasks_ms = double(h.b_tasks_ms) * f_weight;
        s.b_packet_misc_ms = double(h.b_packet_misc_ms) * f_weight;
        s.gpu_wait_ms = double(gpu_wait_now_ms) * f_weight;
        if (d_hw_frames > 0) {
            const double hw_weight = double(d_hw_frames);
            s.hw_gpu_frames = d_hw_frames;
            s.hw_gpu_busy_ms = double(h.hw_gpu_busy_ms) * hw_weight;
            s.hw_gpu_gap_ms = double(h.hw_gpu_gap_ms) * hw_weight;
            s.hw_gpu_inter_gap_ms = double(h.hw_gpu_inter_gap_ms) * hw_weight;
            for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
                s.hw_gpu_cat_ms[c] = double(h.hw_gpu_cat_ms[c]) * hw_weight;
            }
            for (std::size_t sc = 0; sc < BbStats::GpuSub_Count; ++sc) {
                s.hw_gpu_subcat_ms[sc] = double(h.hw_gpu_subcat_ms[sc]) * hw_weight;
            }
        }
        win.Push(s);
    } else if (win.count > 0) {
        win.EvictExpired(now);
        win.RecomputeSum();
    }
    present_ms_sum_accum = 0.0;
    present_ms_sq_sum_accum = 0.0;
    present_ms_count_accum = 0;

    if (win.sum.frames > 0 && win.sum.time_s > 0.0) {
        const double inv_af = 1.0 / double(win.sum.frames);
        const std::uint64_t sum_disp = win.sum.frames + win.sum.fg_frames;
        h.has_avg = true;
        h.window_s = float(win.sum.time_s);
        h.avg_base_fps = float(double(win.sum.frames) / win.sum.time_s);
        h.avg_fps = float(double(sum_disp) / win.sum.time_s);
        h.avg_frame_ms = float((win.sum.time_s * 1000.0) / double(sum_disp));
        if (win.sum.present_ms_count > 1) {
            const double mean_p = win.sum.present_ms_sum / double(win.sum.present_ms_count);
            const double var_p = std::max(
                0.0, (win.sum.present_ms_sq_sum / double(win.sum.present_ms_count)) - mean_p * mean_p);
            h.avg_jitter_ms = float(std::sqrt(var_p));
        } else {
            h.avg_jitter_ms = h.jitter_ms;
        }
        h.avg_draws_pf = float(double(win.sum.draws) * inv_af);
        h.avg_dispatches_pf = float(double(win.sum.dispatches) * inv_af);
        h.avg_submits_pf = float(double(win.sum.submits) * inv_af);
        h.avg_faults_ps = float(double(win.sum.faults) / win.sum.time_s);
        h.avg_native_buf_pct = win.sum.native_buf_total > 0
                                   ? float(100.0 * double(win.sum.native_buf_hits) /
                                           double(win.sum.native_buf_total))
                                   : h.native_buf_pct;
        h.avg_native_tex_pct = win.sum.native_tex_total > 0
                                   ? float(100.0 * double(win.sum.native_tex_hits) /
                                           double(win.sum.native_tex_total))
                                   : h.native_tex_pct;
        h.avg_native_stream_pct = win.sum.native_stream_total > 0
                                      ? float(100.0 * double(win.sum.native_stream_hits) /
                                              double(win.sum.native_stream_total))
                                      : h.native_stream_pct;
        h.avg_desc_saved_pct =
            win.sum.desc_total > 0
                ? float(100.0 * double(win.sum.desc_saved) / double(win.sum.desc_total))
                : h.desc_saved_pct;
        h.avg_idle_a_ms = float(win.sum.idle_a_ms * inv_af);
        h.avg_gnm_wait_ms = float(win.sum.gnm_wait_ms * inv_af);
        h.avg_game_cpu_work_ms = float(win.sum.game_cpu_work_ms * inv_af);
        h.avg_c1_adhoc_ms = float(win.sum.c1_adhoc_ms * inv_af);
        h.avg_c1_movemap_ms = float(win.sum.c1_movemap_ms * inv_af);
        h.avg_c1_gfx_loc_ms = float(win.sum.c1_gfx_loc_ms * inv_af);
        h.avg_c1_havok_ms = float(win.sum.c1_havok_ms * inv_af);
        h.avg_c1_misc_ms = float(win.sum.c1_misc_ms * inv_af);
        h.avg_c1_other_ms = float(win.sum.c1_other_ms * inv_af);
        h.avg_fps_cap_sleep_ms = float(win.sum.fps_cap_sleep_ms * inv_af);
        h.avg_ll_sleep_ms = float(win.sum.ll_sleep_ms * inv_af);
        h.avg_main_sync_wait_ms = float(win.sum.main_sync_wait_ms * inv_af);
        h.avg_a_pm4_pipe_ms = float(win.sum.a_pm4_pipe_ms * inv_af);
        h.avg_a_ring_ms = float(win.sum.a_ring_ms * inv_af);
        h.avg_a_drain_ms = float(win.sum.a_drain_ms * inv_af);
        h.avg_a_total_ms = h.avg_a_pm4_pipe_ms + h.avg_a_ring_ms + h.avg_a_drain_ms;
        h.avg_a_decode_pso_ms = float(win.sum.a_decode_pso_ms * inv_af);
        h.avg_a_buf_ring_ms = float(win.sum.a_buf_ring_ms * inv_af);
        h.avg_a_tex_desc_ms = float(win.sum.a_tex_desc_ms * inv_af);
        h.avg_a_state_draw_ms = float(win.sum.a_state_draw_ms * inv_af);
        h.avg_a_submit_sync_ms = float(win.sum.a_submit_sync_ms * inv_af);
        h.avg_b_total_ms = float(win.sum.b_total_ms * inv_af);
        h.avg_b_buffers_ms = float(win.sum.b_buffers_ms * inv_af);
        h.avg_b_tex_desc_ms = float(win.sum.b_tex_desc_ms * inv_af);
        h.avg_b_state_pass_ms = float(win.sum.b_state_pass_ms * inv_af);
        h.avg_b_tasks_ms = float(win.sum.b_tasks_ms * inv_af);
        h.avg_b_packet_misc_ms = float(win.sum.b_packet_misc_ms * inv_af);
        h.avg_b_busy_pct =
            h.avg_frame_ms > 0.01f
                ? std::clamp(100.0f * h.avg_b_total_ms / h.avg_frame_ms, 0.0f, 100.0f)
                : h.b_busy_pct;
        h.avg_gpu_wait_ms = float(win.sum.gpu_wait_ms * inv_af);
        if (win.sum.hw_gpu_frames > 0) {
            const double inv_hw = 1.0 / double(win.sum.hw_gpu_frames);
            h.avg_hw_gpu_busy_ms = float(win.sum.hw_gpu_busy_ms * inv_hw);
            h.avg_hw_gpu_gap_ms = float(win.sum.hw_gpu_gap_ms * inv_hw);
            h.avg_hw_gpu_inter_gap_ms = float(win.sum.hw_gpu_inter_gap_ms * inv_hw);
            for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
                h.avg_hw_gpu_cat_ms[c] = float(win.sum.hw_gpu_cat_ms[c] * inv_hw);
            }
            for (std::size_t sc = 0; sc < BbStats::GpuSub_Count; ++sc) {
                h.avg_hw_gpu_subcat_ms[sc] = float(win.sum.hw_gpu_subcat_ms[sc] * inv_hw);
            }
        } else {
            h.avg_hw_gpu_busy_ms = h.hw_gpu_busy_ms;
            h.avg_hw_gpu_gap_ms = h.hw_gpu_gap_ms;
            h.avg_hw_gpu_inter_gap_ms = h.hw_gpu_inter_gap_ms;
            h.avg_hw_gpu_cat_ms = h.hw_gpu_cat_ms;
            h.avg_hw_gpu_subcat_ms = h.hw_gpu_subcat_ms;
        }
    } else {
        h.has_avg = false;
        h.window_s = 0.0f;
        h.avg_base_fps = h.base_fps;
        h.avg_fps = h.fps;
        h.avg_frame_ms = h.frame_ms;
        h.avg_jitter_ms = h.jitter_ms;
        h.avg_draws_pf = h.draws_pf;
        h.avg_dispatches_pf = h.dispatches_pf;
        h.avg_submits_pf = h.submits_pf;
        h.avg_faults_ps = h.faults_ps;
        h.avg_native_buf_pct = h.native_buf_pct;
        h.avg_native_tex_pct = h.native_tex_pct;
        h.avg_native_stream_pct = h.native_stream_pct;
        h.avg_desc_saved_pct = h.desc_saved_pct;
        h.avg_idle_a_ms = h.idle_a_ms;
        h.avg_gnm_wait_ms = h.gnm_wait_ms;
        h.avg_game_cpu_work_ms = h.game_cpu_work_ms;
        h.avg_c1_adhoc_ms = h.c1_adhoc_ms;
        h.avg_c1_movemap_ms = h.c1_movemap_ms;
        h.avg_c1_gfx_loc_ms = h.c1_gfx_loc_ms;
        h.avg_c1_havok_ms = h.c1_havok_ms;
        h.avg_c1_misc_ms = h.c1_misc_ms;
        h.avg_c1_other_ms = h.c1_other_ms;
        h.avg_fps_cap_sleep_ms = h.fps_cap_sleep_ms;
        h.avg_ll_sleep_ms = h.ll_sleep_ms;
        h.avg_main_sync_wait_ms = h.main_sync_wait_ms;
        h.avg_a_pm4_pipe_ms = h.a_pm4_pipe_ms;
        h.avg_a_ring_ms = h.a_ring_ms;
        h.avg_a_drain_ms = h.a_drain_ms;
        h.avg_a_total_ms = h.a_total_ms;
        h.avg_a_decode_pso_ms = h.a_decode_pso_ms;
        h.avg_a_buf_ring_ms = h.a_buf_ring_ms;
        h.avg_a_tex_desc_ms = h.a_tex_desc_ms;
        h.avg_a_state_draw_ms = h.a_state_draw_ms;
        h.avg_a_submit_sync_ms = h.a_submit_sync_ms;
        h.avg_b_total_ms = h.b_total_ms;
        h.avg_b_buffers_ms = h.b_buffers_ms;
        h.avg_b_tex_desc_ms = h.b_tex_desc_ms;
        h.avg_b_state_pass_ms = h.b_state_pass_ms;
        h.avg_b_tasks_ms = h.b_tasks_ms;
        h.avg_b_packet_misc_ms = h.b_packet_misc_ms;
        h.avg_b_busy_pct = h.b_busy_pct;
        h.avg_gpu_wait_ms = gpu_wait_now_ms;
        h.avg_hw_gpu_busy_ms = h.hw_gpu_busy_ms;
        h.avg_hw_gpu_gap_ms = h.hw_gpu_gap_ms;
        h.avg_hw_gpu_inter_gap_ms = h.hw_gpu_inter_gap_ms;
        h.avg_hw_gpu_cat_ms = h.hw_gpu_cat_ms;
        h.avg_hw_gpu_subcat_ms = h.hw_gpu_subcat_ms;
    }

    // Determine primary bottleneck across parallel stages (and detect active FPS limiter):
    const float cap_budget_ms = fps_cap > 0 ? (1000.0f / float(fps_cap)) : 0.0f;
    const float game_cpu_bound_ms = std::max(0.0f, h.game_cpu_work_ms - h.a_drain_ms);
    const float stage_a_work_ms = h.a_total_ms;
    const float avg_stage_a_work_ms = h.avg_a_total_ms;
    const float serial_a_chain_ms = game_cpu_bound_ms + h.gnm_wait_ms + stage_a_work_ms;
    const float stage_b_work_ms = h.b_total_ms;
    const float gpu_sync_ms = h.gpu_present_ms >= 0.50f
                                  ? (h.b_total_ms + h.gpu_present_ms + h.sync_rec_ms)
                                  : gpu_wait_now_ms;
    const float max_active_ms =
        std::max({stage_b_work_ms, stage_a_work_ms, h.hw_gpu_busy_ms, h.gnm_wait_ms, game_cpu_bound_ms});

    // Only report FPS Cap Active when the limiter is genuinely sleeping / throttling the frame,
    // never when Stage A or GPU render passes consume ~90-100% of the frame budget with 0 ms sleep.
    const bool cap_throttling =
        fps_cap > 0 &&
        ((h.fps_cap_sleep_ms >= 0.15f && h.fps >= float(fps_cap) * 0.94f &&
          max_active_ms < cap_budget_ms * 0.95f) ||
         (h.fps >= float(fps_cap) * 0.99f && max_active_ms < cap_budget_ms * 0.90f));

    if (cap_throttling) {
        h.bottleneck_kind = 5;
        if (h.hw_gpu_busy_ms >= stage_b_work_ms && h.hw_gpu_busy_ms >= game_cpu_bound_ms &&
            h.hw_gpu_busy_ms >= stage_a_work_ms) {
            h.bottleneck_ms = h.hw_gpu_busy_ms;
            h.avg_bottleneck_ms = h.avg_hw_gpu_busy_ms;
            h.bottleneck_en = "FPS Cap (Max: GPU)";
        } else if (game_cpu_bound_ms >= stage_b_work_ms && game_cpu_bound_ms >= stage_a_work_ms) {
            h.bottleneck_ms = game_cpu_bound_ms;
            h.avg_bottleneck_ms = h.avg_game_cpu_work_ms;
            h.bottleneck_en = "FPS Cap (Max: Game CPU)";
        } else if (stage_b_work_ms >= stage_a_work_ms) {
            h.bottleneck_ms = stage_b_work_ms;
            h.avg_bottleneck_ms = h.avg_b_total_ms;
            h.bottleneck_en = "FPS Cap (Max: Stage B)";
        } else {
            h.bottleneck_ms = stage_a_work_ms;
            h.avg_bottleneck_ms = avg_stage_a_work_ms;
            h.bottleneck_en = "FPS Cap (Max: Stage A)";
        }
        h.bottleneck_ru = h.bottleneck_en;
    } else {
        const float max_unit_ms =
            std::max({stage_b_work_ms, stage_a_work_ms, h.hw_gpu_busy_ms, game_cpu_bound_ms});
        const bool ext_present_throttled =
            h.hw_gpu_inter_gap_ms >= 1.25f &&
            (h.frame_ms - max_unit_ms) >= std::max(1.25f, h.frame_ms * 0.14f) &&
            (h.gpu_present_ms >= 1.00f || h.gnm_wait_ms >= 1.50f);
        if (ext_present_throttled) {
            h.bottleneck_kind = 6;
            if (h.hw_gpu_busy_ms >= stage_b_work_ms && h.hw_gpu_busy_ms >= game_cpu_bound_ms &&
                h.hw_gpu_busy_ms >= stage_a_work_ms) {
                h.bottleneck_ms = h.hw_gpu_busy_ms;
                h.avg_bottleneck_ms = h.avg_hw_gpu_busy_ms;
                h.bottleneck_en = "VSync Cap (Max: GPU)";
            } else if (game_cpu_bound_ms >= stage_b_work_ms &&
                       game_cpu_bound_ms >= stage_a_work_ms) {
                h.bottleneck_ms = game_cpu_bound_ms;
                h.avg_bottleneck_ms = h.avg_game_cpu_work_ms;
                h.bottleneck_en = "VSync Cap (Max: Game CPU)";
            } else if (stage_b_work_ms >= stage_a_work_ms) {
                h.bottleneck_ms = stage_b_work_ms;
                h.avg_bottleneck_ms = h.avg_b_total_ms;
                h.bottleneck_en = "VSync Cap (Max: Stage B)";
            } else {
                h.bottleneck_ms = stage_a_work_ms;
                h.avg_bottleneck_ms = avg_stage_a_work_ms;
                h.bottleneck_en = "VSync Cap (Max: Stage A)";
            }
        } else if (h.gnm_wait_ms >= 1.50f && stage_a_work_ms < h.frame_ms * 0.78f &&
                   h.b_busy_pct < 78.0f && h.gpu_present_ms < 0.50f) {
            h.bottleneck_kind = 4;
            h.bottleneck_ms = h.gnm_wait_ms;
            h.avg_bottleneck_ms = h.avg_gnm_wait_ms;
            h.bottleneck_en = "CPU<->GPU Frame Sync (Guest GnmWait)";
        } else if (h.hw_gpu_busy_ms >= game_cpu_bound_ms && h.hw_gpu_busy_ms >= stage_b_work_ms &&
                   h.hw_gpu_busy_ms >= stage_a_work_ms) {
            h.bottleneck_kind = 0;
            h.bottleneck_ms = h.hw_gpu_busy_ms;
            h.avg_bottleneck_ms = h.avg_hw_gpu_busy_ms;
            h.bottleneck_en = "GPU Bound (HW Render Passes)";
        } else if ((h.b_busy_pct >= 90.0f || stage_b_work_ms >= serial_a_chain_ms ||
                    (stage_b_work_ms >= stage_a_work_ms && stage_b_work_ms >= game_cpu_bound_ms)) &&
                   stage_b_work_ms >= gpu_sync_ms) {
            h.bottleneck_kind = 3;
            h.bottleneck_ms = stage_b_work_ms;
            h.avg_bottleneck_ms = h.avg_b_total_ms;
            h.bottleneck_en = "CPU Stage B (Vulkan Cmd Record)";
        } else if (game_cpu_bound_ms >= stage_a_work_ms && game_cpu_bound_ms >= gpu_sync_ms) {
            h.bottleneck_kind = 1;
            h.bottleneck_ms = game_cpu_bound_ms;
            h.avg_bottleneck_ms = std::max(0.0f, h.avg_game_cpu_work_ms - h.avg_a_drain_ms);
            h.bottleneck_en = "Game Engine CPU (Havok / AI / Logic)";
        } else if (stage_a_work_ms >= gpu_sync_ms) {
            h.bottleneck_kind = 2;
            h.bottleneck_ms = stage_a_work_ms;
            h.avg_bottleneck_ms = avg_stage_a_work_ms;
            h.bottleneck_en = "CPU Stage A (DirectVk RHI + FastPSO)";
        } else {
            h.bottleneck_kind = 0;
            h.bottleneck_ms = gpu_sync_ms;
            h.avg_bottleneck_ms = h.avg_gpu_wait_ms;
            h.bottleneck_en = "GPU Execution (Present / Sync)";
        }
        h.bottleneck_ru = h.bottleneck_en;
    }

    last_time = now;
    last_tsc = tsc;
    last_frames = cur_frames;
    last_draws = cur_draws;
    last_dispatches = cur_dispatches;
    last_submits = cur_submits;
    last_idle_ns = cur_idle_ns;
    last_gnm_wait_ns = cur_gnm_wait_ns;
    if (d_main_cpu_frames > 0) {
        last_main_cpu_ns = cur_main_cpu_ns;
        last_main_cpu_frames = cur_main_cpu_frames;
        last_main_sync_wait_ns = cur_main_sync_wait_ns;
    }
    if (d_pacer_frames > 0) {
        last_pacer_sleep_ns = cur_pacer_sleep_ns;
        last_pacer_frames = cur_pacer_frames;
        last_ll_sleep_ns = cur_ll_sleep_ns;
    } else if (d_main_cpu_frames > 0) {
        last_ll_sleep_ns = cur_ll_sleep_ns;
    }
    last_present_ns = cur_present_ns;
    last_sync_rec_ns = cur_sync_rec_ns;
    last_host_copy_ns = cur_host_copy_ns;
    last_pipe_drains = cur_pipe_drains;
    last_pipe_drain_cyc = cur_pipe_drain_cyc;
    last_pipe_busy_cyc = cur_pipe_busy_cyc;
    last_pipe_pkts = cur_pipe_pkts;
    last_pipe_tasks = cur_pipe_tasks;
    last_res_pkts = cur_res_pkts;
    last_res_busy_cyc = cur_res_busy_cyc;
    last_res_wakes = cur_res_wakes;
    last_b_wait_res_cyc = cur_b_wait_res_cyc;
    last_ring_bufs = cur_ring_bufs;
    last_ring_copies = cur_ring_copies;
    last_ring_bytes = cur_ring_bytes;
    last_fpso_hits = cur_fpso_hits;
    last_fpso_full = cur_fpso_full;
    last_faults = cur_faults;
    last_eop = cur_eop;
    last_native_hits = cur_native_hits;
    last_native_misses = cur_native_misses;
    last_native_tex_hits = cur_native_tex_hits;
    last_native_tex_misses = cur_native_tex_misses;
    last_native_stream_draws = cur_native_stream_draws;
    last_legacy_stream_draws = cur_legacy_stream_draws;
    last_desc_saved = cur_desc_saved;
    last_desc_total = cur_desc_total;
    if (d_hw_frames > 0) {
        last_hw_busy_ns = cur_hw_busy_ns;
        last_hw_gap_ns = cur_hw_gap_ns;
        last_hw_inter_gap_ns = cur_hw_inter_gap_ns;
        last_hw_frames = cur_hw_frames;
        last_hw_cat_ns = cur_hw_cat_ns;
        last_hw_subcat_ns = cur_hw_subcat_ns;
    }

    if (std::chrono::duration<double>(now - last_file_dump).count() >= 1.0) {
        last_file_dump = now;
        BbSysInfo::LogSettingsIfChanged();
        const auto& s = BbSettings::Get();
        const auto out = BbSettings::CurrentOutput();
        const auto shd = Vulkan::DirectShaders::ReadTelemetry();
        const std::string up_label = BbSysInfo::FormatActiveUpscalerLabel();
        const int cap_limit = BbFrameRate::EffectiveLimit();
        char sys_hw_line[192]{};
        if (h.has_sys_ram || h.sys_cpu_pct >= 0 || h.cpu_clock_mhz > 0 || h.cpu_temp_c > 0) {
            int pos = std::snprintf(sys_hw_line, sizeof(sys_hw_line), "SYS HW:");
            if (h.has_sys_ram) {
                pos += std::snprintf(sys_hw_line + pos, sizeof(sys_hw_line) - std::size_t(pos),
                                     " RAM Proc %.2f GB (Sys %.1f/%.1f GB)",
                                     h.ram_proc_gb, h.ram_sys_used_gb, h.ram_sys_total_gb);
            }
            if (h.proc_cpu_pct >= 0 && h.sys_cpu_pct >= 0) {
                pos += std::snprintf(sys_hw_line + pos, sizeof(sys_hw_line) - std::size_t(pos),
                                     " | CPU Proc %d%% (Sys %d%%)", h.proc_cpu_pct, h.sys_cpu_pct);
            } else if (h.sys_cpu_pct >= 0) {
                pos += std::snprintf(sys_hw_line + pos, sizeof(sys_hw_line) - std::size_t(pos),
                                     " | SysCPU %d%%", h.sys_cpu_pct);
            }
            if (h.cpu_clock_mhz > 0) {
                pos += std::snprintf(sys_hw_line + pos, sizeof(sys_hw_line) - std::size_t(pos),
                                     " | %d MHz", h.cpu_clock_mhz);
            }
            if (h.cpu_temp_c > 0) {
                pos += std::snprintf(sys_hw_line + pos, sizeof(sys_hw_line) - std::size_t(pos),
                                     " | %d C", h.cpu_temp_c);
            }
            if (pos > 0 && std::size_t(pos) + 1 < sizeof(sys_hw_line)) {
                sys_hw_line[pos++] = '\n';
                sys_hw_line[pos] = '\0';
            }
        }
        char ll_hud_str[48]{};
        {
            const int ll_b = s.low_latency_backend.load(std::memory_order_relaxed);
            const int ll_m = Vulkan::LowLatency::EffectiveMode(
                ll_b, s.low_latency.load(std::memory_order_relaxed));
            const std::uint32_t pc_us =
                BbStats::reflex_pc_latency_us.load(std::memory_order_relaxed);
            if (ll_b == BbSettings::LowLatencyBackendNvReflex) {
                const char* m_str = ll_m == BbSettings::LowLatencyBoost ? "On+Boost"
                                    : (ll_m == BbSettings::LowLatencyOn ? "On" : "Off");
                if (ll_m != BbSettings::LowLatencyOff && pc_us > 0) {
                    std::snprintf(ll_hud_str, sizeof(ll_hud_str), " | Reflex: %s (%.1f ms PC)",
                                  m_str, double(pc_us) / 1000.0);
                } else {
                    std::snprintf(ll_hud_str, sizeof(ll_hud_str), " | Reflex: %s", m_str);
                }
            } else if (ll_b == BbSettings::LowLatencyBackendAmdAntiLag) {
                std::snprintf(ll_hud_str, sizeof(ll_hud_str), " | Anti-Lag 2: %s",
                              ll_m != BbSettings::LowLatencyOff ? "On" : "Off");
            }
        }
        char fg_hud_str[64]{};
        if (h.fg_active) {
            std::snprintf(fg_hud_str, sizeof(fg_hud_str),
                          " | FG: %s %dx (%.1f base, hudless %.0f%%)",
                          h.fg_backend == 2 ? "DLSS" : "FSR3", std::max(2, h.fg_mult),
                          h.base_fps, h.fg_hudless_pct);
        } else if (const int fg_eff = BbSettings::EffectiveFrameGen();
                   fg_eff != BbSettings::FrameGenOff) {
            std::snprintf(fg_hud_str, sizeof(fg_hud_str), " | FG: %s (paused)",
                          BbSettings::IsDlssFrameGen(fg_eff) ? "DLSS" : "FSR3");
        }
        const bool ns_on = bb_native_stream::Enabled();
        static std::uint64_t last_ac_submits = 0;
        static std::uint64_t last_ac_busy_ns = 0;
        static std::uint64_t last_ac_frames = cur_frames;
        const std::uint64_t cur_ac_submits =
            BbStats::async_compute_submits.load(std::memory_order_relaxed);
        const std::uint64_t cur_ac_busy_ns =
            BbStats::async_compute_busy_ns.load(std::memory_order_relaxed);
        const std::uint64_t d_ac_sub =
            cur_ac_submits >= last_ac_submits ? (cur_ac_submits - last_ac_submits) : 0ull;
        const std::uint64_t d_ac_ns =
            cur_ac_busy_ns >= last_ac_busy_ns ? (cur_ac_busy_ns - last_ac_busy_ns) : 0ull;
        const std::uint64_t d_ac_frames =
            cur_frames >= last_ac_frames ? (cur_frames - last_ac_frames) : 0ull;
        last_ac_submits = cur_ac_submits;
        last_ac_busy_ns = cur_ac_busy_ns;
        last_ac_frames = cur_frames;
        const double ac_frames = std::max(1.0, double(d_ac_frames));
        const double ac_busy_ms = (double(d_ac_ns) * 1e-6) / ac_frames;
        const double ac_sub_pf = double(d_ac_sub) / ac_frames;
        char hud_buf[4096];
        std::snprintf(
            hud_buf, sizeof(hud_buf),
            "FPS: %.1f (%.2f ms/f) | Avg15s: %.1f FPS (%.2f ms/f, Jit %.2f ms) | Scene: %dx%d -> %dx%d | Cap %d | Up: %s (%s)%s%s%s\n"
            "GPU HW: %.1f W | %d MHz | %d C | DrvBusy %d%% | VRAM Proc %.2f GB (Sys %.2f/%.2f GB)\n"
            "%s"
            "Counts/f: Draws %.0f (Avg %.0f) | Disp %.0f (Avg %.0f) | Subm %.1f (Avg %.1f) | PipeDrains %.1f | Faults/s %.1f | NativeVkBuf %.1f%% | NativeVkTex %.1f%% | NativeStream %.1f%% | DescSaved %.1f%% | DontCare %llu/%llu\n"
            "DirectShaders: reg %llu | manifest %llu/%u | stageA_hits %llu | worker_hits %llu\n"
            "CPU 1. Game Engine: Work %.2f ms (Avg %.2f) | ThreadSync %.2f ms (Avg %.2f) | FpsCapSleep %.2f ms (Avg %.2f) | LLSleep %.2f ms (Avg %.2f) | GnmWait %.2f ms (Avg %.2f)\n"
            "%s: Total %.2f ms (Avg %.2f) -> [%s %.2f | %s %.2f | %s %.2f | %s %.2f | %s %.2f]\n"
            "%s: Total %.2f ms (Avg %.2f) -> [3a.Buffers %.2f | 3b.Tex+Desc %.2f | 3c.Pass+Draw+Disp %.2f | 3d.Tasks %.2f | %s %.2f]\n"
            "PipeXRay/f: Pkts %.0f (Tasks %.0f, Resolve %.0f / %.2f ms, ResWakes %.0f, B_WaitRes %.2f ms) | FastPSO %.1f%% (full %.0f/f, Sig %.2f Flat %.2f Match %.2f) | A_Cull[Tot %.2f Micro %.2f Vsm %.2f Light %.2f Vel %.2f Vfx %.2f] | B_Sub[Unpack %.2f DrawMisc %.2f (OccSort %.2f DrawEmit %.2f) BindBuf %.2f VtxIdx %.2f BindTex %.2f PipeBind %.2f PrepSt %.2f BeginRP %.2f EmitVtx %.2f DynSt %.2f Kick %.2f Mot %.2f]\n"
            "GPU Render Passes: TotalBusy %.2f ms (Avg %.2f) | MidBubble %.2f ms (Avg %.2f) | InterWait %.2f ms (Avg %.2f) | PresentSync %.2f ms (Avg %.2f) | AsyncComp %.2f ms (Sub %.1f/f, VSM %llu, Bloom %llu)\n"
            "  1.Shadow %.2f ms (1a.CSM/Spot %.2f | 1b.VSM/PCF %.2f) | 2.GBuf %.2f ms (2a.World/Chr %.2f | 2b.Foliage %.2f)\n"
            "  3.SSAO %.2f ms (3a.RawGen %.2f | 3b.Blur/Up %.3f) | 4.DefPBR %.2f ms (4a.Sun/IBL/Local %.2f | 4b.Sky/Fog/Shafts %.2f | 4c.SSGI %.2f | 4d.VolFog %.2f)\n"
            "  5.SSR %.2f ms (5a.Raymarch %.2f | 5b.HiZ/Mips %.2f) | 6.FwdAlpha %.2f ms (6a.Hair/Blood/Water %.2f | 6b.Particles/VFX %.2f)\n"
            "  7.CompCopy %.2f ms (7a.ParticleCS %.2f | 7b.Copies/HLE %.2f) | %s %.2f ms (8a.DoF %.2f | 8b.MotBlur %.2f | 8c.Bloom/Glow %.2f | 8d.Tonemap/LUT %.2f)\n"
            "  9.AA/Upscale %.2f ms (9a.Upscaler %.2f) | 10.UI/Present %.2f ms (10a.ScaleformHUD %.2f | 10b.RCAS+Overlay+Flip %.2f)\n"
            "BOTTLENECK: %s (Now %.2f ms / Avg %.2f ms)\n",
            h.fps, h.frame_ms, h.avg_fps, h.avg_frame_ms, h.avg_jitter_ms,
            s.active_render_width.load(), s.active_render_height.load(),
            out.width, out.height, cap_limit,
            up_label.c_str(),
            BbSettings::PresetName(BbSettings::RenderPreset()),
            fg_hud_str,
            ll_hud_str,
            BbSettings::ResolutionNeedsRestart() ? " [NEEDS RESTART]" : "",
            h.gpu_power_w, h.gpu_clock_mhz, h.gpu_temp_c, h.gpu_drv_util_pct,
            h.vram_proc_gb > 0.01f ? h.vram_proc_gb : h.vram_used_gb, h.vram_used_gb, h.vram_total_gb,
            sys_hw_line,
            h.draws_pf, h.avg_draws_pf, h.dispatches_pf, h.avg_dispatches_pf,
            h.submits_pf, h.avg_submits_pf, h.drains_pf,
            h.faults_ps, h.native_buf_pct, h.native_tex_pct, h.native_stream_pct,
            h.desc_saved_pct,
            static_cast<unsigned long long>(BbStats::dont_care_passes.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(BbStats::total_render_passes.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(shd.registered_binaries),
            static_cast<unsigned long long>(shd.manifest_binaries_bound),
            shd.manifest_total,
            static_cast<unsigned long long>(shd.stage_a_direct_hits),
            static_cast<unsigned long long>(shd.worker_direct_hits),
            h.game_cpu_work_ms, h.avg_game_cpu_work_ms, h.main_sync_wait_ms, h.avg_main_sync_wait_ms,
            h.fps_cap_sleep_ms, h.avg_fps_cap_sleep_ms, h.ll_sleep_ms, h.avg_ll_sleep_ms,
            h.gnm_wait_ms, h.avg_gnm_wait_ms,
            h.a_pipelined_breakdown
                ? (ns_on ? "CPU 2. Native Stream (Cull & Pack)" : "CPU 2. Stage A (DirectVk RHI)")
                : (ns_on ? "CPU 2. Native Vulkan (Unified)" : "CPU 2. DirectVk RHI (Unified)"),
            h.a_total_ms, h.avg_a_total_ms,
            h.a_pipelined_breakdown ? (ns_on ? "2a.CmdStream" : "2a.PM4+Regs") : "2a.Cmd+Cull+PSO",
            h.a_decode_pso_ms,
            h.a_pipelined_breakdown ? (ns_on ? "2b.DirectPso" : "2b.FastPSO") : "2b.Buf+Vtx+Ring",
            h.a_buf_ring_ms,
            h.a_pipelined_breakdown ? (ns_on ? "2c.StreamPack" : "2c.PostDraw") : "2c.Tex+PushDesc",
            h.a_tex_desc_ms,
            h.a_pipelined_breakdown ? "2d.Ring" : "2d.Pass+State+Draw", h.a_state_draw_ms,
            h.a_pipelined_breakdown ? (ns_on ? "2e.Cull+Sync" : "2e.Misc+Sync") : "2e.Submit+Sync",
            h.a_submit_sync_ms,
            ns_on ? "CPU 3. Vulkan Record (Native)" : "CPU 3. Stage B (Vulkan Record)",
            h.b_total_ms, h.avg_b_total_ms, h.b_buffers_ms,
            h.b_tex_desc_ms, h.b_state_pass_ms,
            h.b_tasks_ms, ns_on ? "3e.UI+Bridge" : "3e.Packet+Regs", h.b_packet_misc_ms,
            h.pipe_pkts_pf, h.pipe_tasks_pf, h.resolve_pkts_pf, h.resolve_busy_ms,
            h.resolve_wakes_pf, h.stage_b_wait_res_ms,
            h.fast_pso_hit_pct, h.fast_pso_full_pf,
            h.a_fpso_sig_ms, h.a_fpso_flat_ms, h.a_fpso_match_ms,
            h.a_cull_batch_ms, h.a_cull_micro_ms, h.a_cull_vsm_ms, h.a_cull_light_ms,
            h.a_cull_vel_ms, h.a_cull_vfx_ms,
            h.b_unpack_ms, h.b_draw_misc_ms, h.b_occ_sort_ms, h.b_draw_emit_ms,
            h.b_bind_buf_ms, h.b_vtx_idx_ms, h.b_bind_tex_ms, h.b_pipe_bind_ms,
            h.b_prep_state_ms, h.b_begin_rp_ms, h.b_emit_vtx_ms, h.b_dyn_state_ms, h.b_kick_ms,
            h.b_motion_hle_ms,
            h.hw_gpu_busy_ms, h.avg_hw_gpu_busy_ms, h.hw_gpu_gap_ms, h.avg_hw_gpu_gap_ms,
            h.hw_gpu_inter_gap_ms, h.avg_hw_gpu_inter_gap_ms,
            gpu_wait_now_ms, h.avg_gpu_wait_ms,
            ac_busy_ms, ac_sub_pf,
            static_cast<unsigned long long>(BbStats::async_compute_vsm_waves.load(std::memory_order_relaxed)),
            static_cast<unsigned long long>(BbStats::async_compute_bloom_waves.load(std::memory_order_relaxed)),
            h.hw_gpu_cat_ms[0], h.hw_gpu_subcat_ms[BbStats::GpuSub_Shadow_CascadeAtlas], h.hw_gpu_subcat_ms[BbStats::GpuSub_Shadow_VsmAndPcf],
            h.hw_gpu_cat_ms[1], h.hw_gpu_subcat_ms[BbStats::GpuSub_GBuf_WorldAndChr], h.hw_gpu_subcat_ms[BbStats::GpuSub_GBuf_FoliageAndCloth],
            h.hw_gpu_cat_ms[2], h.hw_gpu_subcat_ms[BbStats::GpuSub_Ssao_GenReproj], h.hw_gpu_subcat_ms[BbStats::GpuSub_Ssao_BilateralBlur],
            h.hw_gpu_cat_ms[3], h.hw_gpu_subcat_ms[BbStats::GpuSub_Def_DirectLocalPbr], h.hw_gpu_subcat_ms[BbStats::GpuSub_Def_SkyFogShafts], h.hw_gpu_subcat_ms[BbStats::GpuSub_Def_Ssgi], h.hw_gpu_subcat_ms[BbStats::GpuSub_Def_VolFog],
            h.hw_gpu_cat_ms[4], h.hw_gpu_subcat_ms[BbStats::GpuSub_Ssr_Raymarch], h.hw_gpu_subcat_ms[BbStats::GpuSub_Ssr_HiZAndMips],
            h.hw_gpu_cat_ms[5], h.hw_gpu_subcat_ms[BbStats::GpuSub_Fwd_HairClothAlpha], h.hw_gpu_subcat_ms[BbStats::GpuSub_Fwd_SoftParticles],
            h.hw_gpu_cat_ms[6], h.hw_gpu_subcat_ms[BbStats::GpuSub_Comp_ParticlesCs], h.hw_gpu_subcat_ms[BbStats::GpuSub_Comp_CopiesAndHle],
            BbSettings::NativePostFxActive() ? "8.NativePostFX" : "8.Yebis2",
            h.hw_gpu_cat_ms[7], h.hw_gpu_subcat_ms[BbStats::GpuSub_Post_DoF], h.hw_gpu_subcat_ms[BbStats::GpuSub_Post_MotionBlur],
            h.hw_gpu_subcat_ms[BbStats::GpuSub_Post_BloomGlare], h.hw_gpu_subcat_ms[BbStats::GpuSub_Post_TonemapLut],
            h.hw_gpu_cat_ms[8], h.hw_gpu_subcat_ms[BbStats::GpuSub_Aa_Upscaler],
            h.hw_gpu_cat_ms[9], h.hw_gpu_subcat_ms[BbStats::GpuSub_Ui_ScaleformHud], h.hw_gpu_subcat_ms[BbStats::GpuSub_Ui_RcasPresent],
            h.bottleneck_en, h.bottleneck_ms, h.avg_bottleneck_ms);
        std::string hud_text(hud_buf);
        {
            const auto rt = Vulkan::VkRtAccelManager::SnapshotStatsGlobal();
            if (rt.active || rt.TotalVramBytes() > 0u) {
                char rt_line[320];
                const char* omm_tag =
                    rt.omm_supported ? "ON"
                                     : (rt.omm_disabled_by_env ? "OFF(env)" : "N/A");
                std::snprintf(
                    rt_line, sizeof(rt_line),
                    "RT BVH: %.2f ms (St %.2f / Refit %.2f / TLAS %.2f / Dbg %.2f) | "
                    "BLAS St %u/%u Dyn %u | OMM %s %u/%u (%.1f MiB) | "
                    "TLAS %u (O:%u C:%u S:%u P:%u) | %.1f MiB\n",
                    rt.TotalMs(), rt.ms_static_build, rt.ms_dynamic_refit, rt.ms_tlas_build,
                    rt.ms_debug_view, rt.static_blas_compacted, rt.static_blas_total,
                    rt.dynamic_blas_active, omm_tag, rt.static_omm_total, rt.static_cutout_total,
                    static_cast<double>(rt.vram_omm_bytes) / (1024.0 * 1024.0), rt.tlas_total,
                    rt.tlas_static_opaque, rt.tlas_static_cutout, rt.tlas_skinned,
                    rt.tlas_dynamic_prop,
                    static_cast<double>(rt.TotalVramBytes()) / (1024.0 * 1024.0));
                hud_text += rt_line;
            }
            const auto rt_sh = Vulkan::VkRtShadowsPass::SnapshotStatsGlobal();
            if (rt_sh.active || rt_sh.vram_bytes > 0u) {
                const char* mode_s = BbSettings::RtTierLogName(int(rt_sh.mode));
                char sh_line[320];
                std::snprintf(
                    sh_line, sizeof(sh_line),
                    "RT Shadows [%s]: %.2f ms (Moon Tr/Tp/AT %.2f/%.2f/%.2f [bar %.2f] | "
                    "Local Tr/Tp/AT %.2f/%.2f/%.2f [bar %.2f]) | LocLights %u (Cubes bypassed %u) | %.1f MiB\n",
                    mode_s, rt_sh.TotalMs(), rt_sh.ms_moon_trace, rt_sh.ms_moon_temporal,
                    rt_sh.MoonAtrousMs(), rt_sh.ms_moon_prebar, rt_sh.ms_local_trace,
                    rt_sh.ms_local_temporal, rt_sh.LocalAtrousMs(), rt_sh.ms_local_prebar,
                    rt_sh.rt_local_lights_frame, rt_sh.cubemaps_bypassed_frame,
                    static_cast<double>(rt_sh.vram_bytes) / (1024.0 * 1024.0));
                hud_text += sh_line;
            }
            const auto rt_rf = Vulkan::VkRtReflectionsPass::SnapshotStatsGlobal();
            if (rt_rf.active || rt_rf.vram_bytes > 0u) {
                const char* mode_s = BbSettings::RtTierLogName(int(rt_rf.mode));
                char rf_line[320];
                std::snprintf(
                    rf_line, sizeof(rf_line),
                    "RT Refl [%s/%s]: %.2f ms (Pre/Tr/Tp/AT/Cmp %.2f/%.2f/%.2f/%.2f/%.2f) | "
                    "RT=%.0f%% (SSR %u / RT %u [Scr %u Off %u Sky %u]) | %.1f MiB\n",
                    mode_s,
                    rt_rf.hybrid_ssr
                        ? "Hybrid"
                        : (rt_rf.mode == 1u ? "LowRT" : (rt_rf.mode == 2u ? "AdaptRT" : "FullRT")),
                    rt_rf.total_ms, rt_rf.pre_ms,
                    rt_rf.trace_ms, rt_rf.temporal_ms, rt_rf.atrous_ms, rt_rf.composite_ms,
                    rt_rf.rt_fallback_pct, rt_rf.ssr_hits, rt_rf.rt_rays, rt_rf.rt_screen_reuse,
                    rt_rf.rt_offscreen_hits, rt_rf.sky_misses,
                    static_cast<double>(rt_rf.vram_bytes) / (1024.0 * 1024.0));
                hud_text += rf_line;
            }
            const auto rt_gi = Vulkan::VkRtGiPass::SnapshotStatsGlobal();
            if (rt_gi.rtao_active) {
                char ao_line[256];
                std::snprintf(
                    ao_line, sizeof(ao_line),
                    "RTAO%s: %.2f ms (Tr/Tp/At %.2f/%.2f/%.2f) | Rays %u | Occ %.0f%% | %.1f MiB\n",
                    rt_gi.rtao_fused ? " [Fused+GI]" : "", rt_gi.rtao_total_ms,
                    rt_gi.rtao_trace_ms, rt_gi.rtao_denoise_ms, rt_gi.rtao_upsample_ms,
                    rt_gi.rtao_rays, rt_gi.ao_occluded_pct,
                    static_cast<double>(rt_gi.vram_bytes) / (1024.0 * 1024.0));
                hud_text += ao_line;
            }
            if (rt_gi.active || (!rt_gi.rtao_active && rt_gi.vram_bytes > 0u)) {
                const char* mode_s = BbSettings::RtTierLogName(int(rt_gi.mode));
                char gi_line[320];
                std::snprintf(
                    gi_line, sizeof(gi_line),
                    "RT-GI [%s%s]: %.2f ms (Pre/Tr/Tp/AT/Cmp %.2f/%.2f/%.2f/%.2f/%.2f) | "
                    "Rays %u [Scr %u Off %u Sky %u] | %.1f MiB\n",
                    mode_s, rt_gi.rtao_fused ? "/Fused" : "", rt_gi.total_ms, rt_gi.pre_ms,
                    rt_gi.trace_ms, rt_gi.temporal_ms, rt_gi.atrous_ms, rt_gi.composite_ms,
                    rt_gi.traced_rays, rt_gi.screen_hits, rt_gi.offscreen_hits, rt_gi.sky_misses,
                    static_cast<double>(rt_gi.vram_bytes) / (1024.0 * 1024.0));
                hud_text += gi_line;
            }
            const auto rt_em = Vulkan::VkRtEmissivePool::SnapshotStatsGlobal();
            if (rt_em.active || rt_em.vram_bytes > 0u) {
                char em_line[288];
                std::snprintf(
                    em_line, sizeof(em_line),
                    "RT Emissive: %.2f ms (Ext/CDF %.2f/%.2f) | Lights %u "
                    "(Mesh %u [Jobs %u] Fire %u VFX %u Torch %u | BTL %u) | Flux %.1f | %.1f MiB\n",
                    rt_em.TotalMs(), rt_em.ms_extract, rt_em.ms_cdf, rt_em.total_lights,
                    rt_em.mesh_tris, rt_em.mesh_jobs, rt_em.fire_emitters, rt_em.vfx_emitters,
                    rt_em.torch_emitters, rt_em.btl_lights, rt_em.total_flux,
                    static_cast<double>(rt_em.vram_bytes) / (1024.0 * 1024.0));
                hud_text += em_line;
            }
            const auto rt_rdi = Vulkan::VkRtRestirDiPass::SnapshotStatsGlobal();
            if (rt_rdi.active || rt_rdi.vram_bytes > 0u) {
                char rdi_line[288];
                const char* rdi_tag = (rt_rdi.mode >= 2u) ? "Full+Em" : "Emissive";
                std::snprintf(
                    rdi_line, sizeof(rdi_line),
                    "RT ReSTIR DI [%s]: %.2f ms (In/Sp/Tp/AT/Cp %.2f/%.2f/%.2f/%.2f/%.2f) | "
                    "Rays %u [Vis %.0f%% Cfm %u Em %u BTL %u] | %.1f MiB\n",
                    rdi_tag, rt_rdi.TotalMs(), rt_rdi.ms_initial, rt_rdi.ms_spatial,
                    rt_rdi.ms_temporal, rt_rdi.ms_atrous, rt_rdi.ms_composite, rt_rdi.traced_rays,
                    rt_rdi.VisiblePct(), rt_rdi.spatial_confirm_rays, rt_rdi.emissive_wins,
                    rt_rdi.btl_wins, static_cast<double>(rt_rdi.vram_bytes) / (1024.0 * 1024.0));
                hud_text += rdi_line;
            }
            const auto rt_hg = Vulkan::VkRtRadianceHashGrid::SnapshotStatsGlobal();
            if (rt_hg.active || rt_hg.vram_bytes > 0u) {
                char hg_line[256];
                std::snprintf(
                    hg_line, sizeof(hg_line),
                    "RT Hash Grid: %.2f ms (Inj/Res %.2f/%.2f) | Cells %u/%u (%.1f%% Upd %u Ev %u "
                    "Drp %u) | %.1f MiB\n",
                    rt_hg.TotalMs(), rt_hg.ms_inject, rt_hg.ms_resolve, rt_hg.active_cells,
                    rt_hg.capacity, rt_hg.OccupancyPct(), rt_hg.updated_cells, rt_hg.evicted_cells,
                    rt_hg.dropped_collisions,
                    static_cast<double>(rt_hg.vram_bytes) / (1024.0 * 1024.0));
                hud_text += hg_line;
            }
            const auto rt_pt = Vulkan::VkPathTracerPass::SnapshotStatsGlobal();
            if (rt_pt.active || rt_pt.vram_bytes > 0u) {
                char pt_line[320];
                const char* pt_tag = (rt_pt.mode >= 3u) ? "High"
                                                        : (rt_pt.mode == 2u ? "Med"
                                                                            : (rt_pt.mode == 1u ? "Low" : "Off"));
                std::snprintf(
                    pt_line, sizeof(pt_line),
                    "RT Path Tracing [%s]: %.2f ms (Tr/RT/RS/DT/AT/Cp %.2f/%.2f/%.2f/%.2f/%.2f/%.2f) | "
                    "D:%u S:%u HashGeo:%.0f%% (All:%.0f%% Sky:%.0f%%) Wr:%u Cfm:%u | %.1f MiB\n",
                    pt_tag, rt_pt.TotalMs(), rt_pt.ms_trace, rt_pt.ms_restir_temp,
                    rt_pt.ms_restir_spat, rt_pt.ms_denoise_temp, rt_pt.ms_denoise_atrous,
                    rt_pt.ms_composite, rt_pt.diff_rays, rt_pt.spec_rays, rt_pt.HashGeoHitPct(),
                    rt_pt.HashHitPct(), rt_pt.SkyMissPct(), rt_pt.hash_writes,
                    rt_pt.spatial_confirm_rays,
                    static_cast<double>(rt_pt.vram_bytes) / (1024.0 * 1024.0));
                hud_text += pt_line;
            }
            if (BbStats::dlss_rr_active.load(std::memory_order_relaxed)) {
                char rr_line[160];
                const int rrp = BbStats::dlss_rr_preset_used.load(std::memory_order_relaxed);
                const char* rrp_s = rrp == 6 ? "F(RR2)" : (rrp == 5 ? "E" : (rrp == 4 ? "D" : "Auto"));
                std::snprintf(
                    rr_line, sizeof(rr_line),
                    "DLSS Ray Reconstruction: Active (Preset %s | Guides %.1f MiB)\n",
                    rrp_s,
                    double(BbStats::dlss_rr_guide_vram_bytes.load(std::memory_order_relaxed)) /
                        (1024.0 * 1024.0));
                hud_text += rr_line;
            }
        }
        static const bool explicit_hud_file = [] {
            const char* e = std::getenv("BB_HUD_FILE");
            return e && e[0] != '\0' && e[0] != '0';
        }();
        const bool write_hud_file =
            explicit_hud_file || BbStats::enabled ||
            (s.show_fps.load(std::memory_order_relaxed) &&
             s.show_additional_debug.load(std::memory_order_relaxed));
        if (write_hud_file) {
            AsyncTelemetryWorker::Get().EnqueueHudFileWrite(std::move(hud_text));
        }
        static Clock::time_point last_log_print = now;
        static std::uint64_t last_log_frames = cur_frames;
#ifndef _WIN32
        static const bool frame_stats_on = [] {
            const char* e = std::getenv("BB_FRAME_STATS");
            return e && e[0] != '\0' && e[0] != '0';
        }();
        static bool log_cpu_seeded = false;
        if (!log_cpu_seeded && h.draws_pf >= 10.0f) {
            log_cpu_seeded = true;
            last_log_print = now;
            last_log_frames = cur_frames;
            if (!frame_stats_on) {
                AsyncTelemetryWorker::Get().EnqueueThreadCpuAndFlush(true, 0, 0.0, false);
            }
        }
#endif
        static bool log_pacing_seeded = false;
        static std::uint64_t prev_pres_pace_ns = 0;
        static std::uint64_t prev_swap_acq_ns = 0;
        static std::uint64_t prev_swap_pres_ns = 0;
        static std::uint64_t prev_ll_sleep_ns = 0;
        static std::uint64_t prev_mouse_ev = 0;
        static std::uint64_t prev_mouse_polls = 0;
        static std::uint64_t prev_mouse_zero = 0;
        static std::uint64_t prev_mouse_wake = 0;
        if (!log_pacing_seeded && h.draws_pf >= 10.0f) {
            log_pacing_seeded = true;
            last_log_print = now;
            last_log_frames = cur_frames;
            log_frame_ms_cnt = 0;
            log_max_frame_ms = 0.0f;
            prev_pres_pace_ns = BbStats::present_pace_sleep_ns.load(std::memory_order_relaxed);
            prev_swap_acq_ns = BbStats::swapchain_acquire_wait_ns.load(std::memory_order_relaxed);
            prev_swap_pres_ns = BbStats::swapchain_present_wait_ns.load(std::memory_order_relaxed);
            prev_ll_sleep_ns = BbStats::low_latency_sleep_ns.load(std::memory_order_relaxed);
            prev_mouse_ev = BbStats::mouse_raw_events.load(std::memory_order_relaxed);
            prev_mouse_polls = BbStats::mouse_active_polls.load(std::memory_order_relaxed);
            prev_mouse_zero = BbStats::mouse_zero_polls_moving.load(std::memory_order_relaxed);
            prev_mouse_wake = BbStats::mouse_window_wakeups.load(std::memory_order_relaxed);
            BbStats::sim_dt_min_us.store(0xFFFFFFFFu, std::memory_order_relaxed);
            BbStats::sim_dt_max_us.store(0u, std::memory_order_relaxed);
            BbStats::mouse_ev_per_poll_min.store(0xFFFFFFFFu, std::memory_order_relaxed);
            BbStats::mouse_ev_per_poll_max.store(0u, std::memory_order_relaxed);
        }
        static const double hud_log_interval_sec = [] {
            if (const char* e = std::getenv("BB_HUD_LOG_SEC"); e && e[0] != '\0') {
                const double v = std::atof(e);
                if (v >= 2.0 && v <= 300.0) {
                    return v;
                }
            }
            return 15.0;
        }();
        static bool first_hud_logged = false;
        const double log_dt = std::chrono::duration<double>(now - last_log_print).count();
        const int eff_cap_hitch = BbFrameRate::EffectiveLimit();
        const float cap_ms_hitch =
            eff_cap_hitch > 0 ? (1000.0f / static_cast<float>(eff_cap_hitch)) : 0.0f;
        const float hitch_thresh_ms = std::max(50.0f, cap_ms_hitch * 1.5f);
        const bool hitch_trigger = (log_max_frame_ms >= hitch_thresh_ms && log_dt >= 5.0);
        const double target_dt = first_hud_logged ? hud_log_interval_sec : std::min(5.0, hud_log_interval_sec);
        const bool auto_hud_log = s.dbg_auto_hud_log_15s.load(std::memory_order_relaxed);
        if (!auto_hud_log) {
            // Keep timers/peak reset while muted so re-enabling starts a clean 15s window.
            last_log_print = now;
            last_log_frames = cur_frames;
            log_max_frame_ms = 0.0f;
            log_frame_ms_cnt = 0;
        } else if ((log_dt >= target_dt || hitch_trigger) && h.draws_pf >= 10.0f) {
            const float peak_hitch = log_max_frame_ms;
            log_max_frame_ms = 0.0f;
            first_hud_logged = true;
            const std::uint32_t log_df32 =
                static_cast<std::uint32_t>(cur_frames) - static_cast<std::uint32_t>(last_log_frames);
            const std::uint64_t log_df = log_df32 > 0 ? static_cast<std::uint64_t>(log_df32) : 1ULL;
            last_log_print = now;
            last_log_frames = cur_frames;
            std::string log_out;
            log_out.reserve(4096);
            const std::string loc_label = BbGuestHooks::CurrentLocationLabel();
            const std::string loc_pose = BbGuestHooks::CurrentLocationTelemetrySuffix();
            if (hitch_trigger) {
                AppendLogFmt(log_out, "\n[HUD Telemetry] [HITCH %.1fms] [Loc: %s%s]\n%s",
                             peak_hitch, loc_label.c_str(), loc_pose.c_str(), hud_buf);
            } else {
                AppendLogFmt(log_out, "\n[HUD Telemetry] [Loc: %s%s]\n%s",
                             loc_label.c_str(), loc_pose.c_str(), hud_buf);
            }
            if (BbSections::main_xray.installed.load(std::memory_order_relaxed)) {
                static std::array<std::uint64_t, BbSections::MainXRay::MaxGroups> prev_t0{};
                static std::array<std::uint64_t, BbSections::MainXRay::MaxGroups> prev_wk{};
                static bool mx_seeded = false;
                struct MxRow {
                    std::size_t idx;
                    double ms;
                };
                auto print_band = [&](const char* label,
                                      const std::array<std::atomic<std::uint64_t>,
                                                       BbSections::MainXRay::MaxGroups>& src,
                                      std::array<std::uint64_t, BbSections::MainXRay::MaxGroups>& prev,
                                      std::size_t max_show) {
                    std::array<MxRow, BbSections::MainXRay::MaxGroups> rows{};
                    std::size_t n = 0;
                    double tot_ms = 0.0;
                    const std::size_t cnt = std::min<std::size_t>(
                        BbSections::main_xray.group_count.load(std::memory_order_acquire),
                        BbSections::MainXRay::MaxGroups);
                    for (std::size_t g = 0; g < cnt; ++g) {
                        const std::uint64_t cur_c = src[g].load(std::memory_order_relaxed);
                        const std::uint64_t d_c =
                            (mx_seeded && cur_c >= prev[g]) ? (cur_c - prev[g]) : 0ULL;
                        prev[g] = cur_c;
                        if (d_c > 0 && cyc_per_ms > 0.0) {
                            const double ms = (double(d_c) / cyc_per_ms) / double(log_df);
                            tot_ms += ms;
                            if (ms >= 0.015) {
                                rows[n++] = {g, ms};
                            }
                        }
                    }
                    if (mx_seeded && n > 0) {
                        std::sort(rows.begin(), rows.begin() + n,
                                  [](const MxRow& a, const MxRow& b) { return a.ms > b.ms; });
                        AppendLogFmt(log_out, "%s (%.2f ms tracked):", label, tot_ms);
                        const std::size_t show = std::min<std::size_t>(n, max_show);
                        for (std::size_t k = 0; k < show; ++k) {
                            const auto idx = rows[k].idx;
                            const char* nm =
                                BbSections::main_xray.name_ready[idx].load(std::memory_order_acquire)
                                    ? BbSections::main_xray.names[idx]
                                    : "?";
                            AppendLogFmt(log_out, "%s %s %.2f", k ? " |" : "", nm, rows[k].ms);
                        }
                        log_out += '\n';
                    }
                };
                print_band("MainXRay/f [T0]", BbSections::main_xray.cycles_t0, prev_t0, 10);
                if (BbSections::main_xray.deep_enabled.load(std::memory_order_relaxed)) {
                    print_band("WorkXRay/f [T1+]", BbSections::main_xray.cycles_wk, prev_wk, 8);
                    {
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxTasks> prev_tc{};
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxTasks> prev_tn{};
                    struct TfRow {
                        std::size_t idx;
                        double ms;
                        double calls;
                    };
                    std::array<TfRow, BbSections::MainXRay::MaxTasks> trows{};
                    std::size_t tn = 0;
                    const std::size_t tcnt = std::min<std::size_t>(
                        BbSections::main_xray.task_count.load(std::memory_order_acquire),
                        BbSections::MainXRay::MaxTasks);
                    for (std::size_t t = 0; t < tcnt; ++t) {
                        const std::uint64_t cc =
                            BbSections::main_xray.task_cycles[t].load(std::memory_order_relaxed);
                        const std::uint64_t cn =
                            BbSections::main_xray.task_calls[t].load(std::memory_order_relaxed);
                        const std::uint64_t dc =
                            (mx_seeded && cc >= prev_tc[t]) ? (cc - prev_tc[t]) : 0ULL;
                        const std::uint64_t dn =
                            (mx_seeded && cn >= prev_tn[t]) ? (cn - prev_tn[t]) : 0ULL;
                        prev_tc[t] = cc;
                        prev_tn[t] = cn;
                        if (dc > 0 && cyc_per_ms > 0.0) {
                            const double ms = (double(dc) / cyc_per_ms) / double(log_df);
                            if (ms >= 0.005) {
                                trows[tn++] = {t, ms, double(dn) / double(log_df)};
                            }
                        }
                    }
                    if (mx_seeded && tn > 0) {
                        std::sort(trows.begin(), trows.begin() + tn,
                                  [](const TfRow& a, const TfRow& b) { return a.ms > b.ms; });
                        log_out += "TaskFnXRay/f:";
                        const std::size_t show = std::min<std::size_t>(tn, 24);
                        for (std::size_t k = 0; k < show; ++k) {
                            const auto ti = trows[k].idx;
                            const auto gs = BbSections::main_xray.task_group_slot[ti];
                            const char* gnm =
                                (gs >= 0 &&
                                 static_cast<std::size_t>(gs) < BbSections::MainXRay::MaxGroups &&
                                 BbSections::main_xray.name_ready[static_cast<std::size_t>(gs)].load(
                                     std::memory_order_acquire))
                                    ? BbSections::main_xray.names[static_cast<std::size_t>(gs)]
                                    : "?";
                            AppendLogFmt(log_out, "%s %s@0x%llx %.3f (%.0f/f)", k ? " |" : "", gnm,
                                         static_cast<unsigned long long>(
                                             BbSections::main_xray.task_fn_off[ti]),
                                         trows[k].ms, trows[k].calls);
                        }
                        log_out += '\n';
                    }
                    // Per-TaskGroup ThreadSync (wall - cpu sleep) attribution on T0 (BB_MAIN_XRAY=1 only).
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxGroups> prev_sync_ns{};
                    struct SwRow {
                        std::size_t idx;
                        double ms;
                    };
                    std::array<SwRow, BbSections::MainXRay::MaxGroups> swrows{};
                    std::size_t swn = 0;
                    double sw_tot = 0.0;
                    const std::size_t gcnt = std::min<std::size_t>(
                        BbSections::main_xray.group_count.load(std::memory_order_acquire),
                        BbSections::MainXRay::MaxGroups);
                    for (std::size_t g = 0; g < gcnt; ++g) {
                        const std::uint64_t c =
                            BbSections::main_xray.sync_wait_ns_t0[g].load(std::memory_order_relaxed);
                        const std::uint64_t d =
                            (mx_seeded && c >= prev_sync_ns[g]) ? (c - prev_sync_ns[g]) : 0ULL;
                        prev_sync_ns[g] = c;
                        if (d > 0) {
                            const double ms = (double(d) * 1e-6) / double(log_df);
                            sw_tot += ms;
                            if (ms >= 0.002) {
                                swrows[swn++] = {g, ms};
                            }
                        }
                    }
                    if (mx_seeded && (sw_tot >= 0.002 || h.main_sync_wait_ms >= 0.005f)) {
                        std::sort(swrows.begin(), swrows.begin() + swn,
                                  [](const SwRow& a, const SwRow& b) { return a.ms > b.ms; });
                        const double outside_ms =
                            std::max(0.0, double(h.main_sync_wait_ms) - sw_tot);
                        AppendLogFmt(log_out,
                                     "SyncWaitXRay/f [T0] (in_groups=%.3f ms, outside=%.3f ms, total=%.3f ms):",
                                     sw_tot, outside_ms, double(h.main_sync_wait_ms));
                        const std::size_t show_sw = std::min<std::size_t>(swn, 12);
                        for (std::size_t k = 0; k < show_sw; ++k) {
                            const auto gi = swrows[k].idx;
                            const char* gnm =
                                BbSections::main_xray.name_ready[gi].load(std::memory_order_acquire)
                                    ? BbSections::main_xray.names[gi]
                                    : "?";
                            AppendLogFmt(log_out, "%s %s %.3f", k ? " |" : "", gnm, swrows[k].ms);
                        }
                        log_out += '\n';
                    }
                }
                if (BbSections::main_xray.adhoc_sub_installed.load(std::memory_order_relaxed)) {
                    static std::array<std::uint64_t, BbSections::MainXRay::AdhocSubCount> prev_adhoc{};
                    std::array<double, BbSections::MainXRay::AdhocSubCount> ms{};
                    double tot = 0.0;
                    for (std::size_t i = 0; i < BbSections::MainXRay::AdhocSubCount; ++i) {
                        const std::uint64_t c =
                            BbSections::main_xray.adhoc_sub_cycles[i].load(std::memory_order_relaxed);
                        const std::uint64_t dc =
                            (mx_seeded && c >= prev_adhoc[i]) ? (c - prev_adhoc[i]) : 0ULL;
                        prev_adhoc[i] = c;
                        ms[i] = (cyc_per_ms > 0.0) ? ((double(dc) / cyc_per_ms) / double(log_df)) : 0.0;
                        tot += ms[i];
                    }
                    if (mx_seeded && tot > 0.005) {
                        AppendLogFmt(
                            log_out,
                            "SceneSubXRay/f (%.2f ms): GX_LightCull %.2f | Scene_1f5c1b0 %.2f | "
                            "Draw_1db6d70 %.2f | Queue_f5d780 %.2f | Init_Misc %.2f | MoveMapState #%d\n",
                            tot, ms[0], ms[1], ms[2], ms[3], ms[4],
                            BbSections::main_xray.movemap_last_state.load(std::memory_order_relaxed));
                    }
                }
                if (BbSections::main_xray.movemap_sub_installed.load(std::memory_order_relaxed)) {
                    static std::array<std::uint64_t, BbSections::MainXRay::MoveMapSubCount> prev_mmc{};
                    static std::array<std::uint64_t, BbSections::MainXRay::MoveMapSubCount> prev_mmn{};
                    struct MmRow {
                        std::size_t idx;
                        double ms;
                        double calls;
                    };
                    std::array<MmRow, BbSections::MainXRay::MoveMapSubCount> mrows{};
                    std::size_t mn = 0;
                    double mtot = 0.0;
                    for (std::size_t i = 0; i < BbSections::MainXRay::MoveMapSubCount; ++i) {
                        const std::uint64_t cc =
                            BbSections::main_xray.movemap_sub_cycles[i].load(std::memory_order_relaxed);
                        const std::uint64_t cn =
                            BbSections::main_xray.movemap_sub_calls[i].load(std::memory_order_relaxed);
                        const std::uint64_t dc =
                            (mx_seeded && cc >= prev_mmc[i]) ? (cc - prev_mmc[i]) : 0ULL;
                        const std::uint64_t dn =
                            (mx_seeded && cn >= prev_mmn[i]) ? (cn - prev_mmn[i]) : 0ULL;
                        prev_mmc[i] = cc;
                        prev_mmn[i] = cn;
                        if (dc > 0 && cyc_per_ms > 0.0) {
                            const double m = (double(dc) / cyc_per_ms) / double(log_df);
                            mtot += m;
                            if (m >= 0.005) {
                                mrows[mn++] = {i, m, double(dn) / double(log_df)};
                            }
                        }
                    }
                    if (mx_seeded && mn > 0) {
                        std::sort(mrows.begin(), mrows.begin() + mn,
                                  [](const MmRow& a, const MmRow& b) { return a.ms > b.ms; });
                        AppendLogFmt(log_out, "MoveMapSubXRay/f (%.2f ms tracked):", mtot);
                        const std::size_t show = std::min<std::size_t>(mn, 24);
                        for (std::size_t k = 0; k < show; ++k) {
                            const auto mi = mrows[k].idx;
                            AppendLogFmt(
                                log_out, "%s %s@0x%llx %.3f (%.0f/f)", k ? " |" : "",
                                BbSections::main_xray.movemap_sub_names[mi]
                                    ? BbSections::main_xray.movemap_sub_names[mi]
                                    : "?",
                                static_cast<unsigned long long>(
                                    BbSections::main_xray.movemap_sub_targets[mi]),
                                mrows[k].ms, mrows[k].calls);
                        }
                        log_out += '\n';
                    }
                }
                {
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxPassCallbacks> prev_pc{};
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxPassCallbacks> prev_pn{};
                    struct PRow {
                        std::size_t idx;
                        double ms;
                        double calls;
                    };
                    std::array<PRow, BbSections::MainXRay::MaxPassCallbacks> prows{};
                    std::size_t pn = 0;
                    double ptot = 0.0;
                    const std::size_t pcnt = std::min<std::size_t>(
                        BbSections::main_xray.pass_count.load(std::memory_order_acquire),
                        BbSections::MainXRay::MaxPassCallbacks);
                    for (std::size_t i = 0; i < pcnt; ++i) {
                        const std::uint64_t cc =
                            BbSections::main_xray.pass_cycles[i].load(std::memory_order_relaxed);
                        const std::uint64_t cn =
                            BbSections::main_xray.pass_calls[i].load(std::memory_order_relaxed);
                        const std::uint64_t dc =
                            (mx_seeded && cc >= prev_pc[i]) ? (cc - prev_pc[i]) : 0ULL;
                        const std::uint64_t dn =
                            (mx_seeded && cn >= prev_pn[i]) ? (cn - prev_pn[i]) : 0ULL;
                        prev_pc[i] = cc;
                        prev_pn[i] = cn;
                        if (dc > 0 && cyc_per_ms > 0.0) {
                            const double ms = (double(dc) / cyc_per_ms) / double(log_df);
                            ptot += ms;
                            if (ms >= 0.01) {
                                prows[pn++] = {i, ms, double(dn) / double(log_df)};
                            }
                        }
                    }
                    if (mx_seeded && pn > 0) {
                        std::sort(prows.begin(), prows.begin() + pn,
                                  [](const PRow& a, const PRow& b) { return a.ms > b.ms; });
                        static constexpr const char* kKindTag[5] = {"?", "prep", "exec", "sort", "subm"};
                        AppendLogFmt(log_out, "Pass2293060XRay/f (items=%u, %.2f ms):",
                                     BbSections::main_xray.pass_last_items.load(std::memory_order_relaxed),
                                     ptot);
                        const std::size_t show = std::min<std::size_t>(pn, 10);
                        for (std::size_t k = 0; k < show; ++k) {
                            const auto pi = prows[k].idx;
                            const auto kd = BbSections::main_xray.pass_kind[pi];
                            AppendLogFmt(log_out, "%s %s@0x%llx %.2f (%.0f/f)", k ? " |" : "",
                                         kKindTag[kd < 5u ? kd : 0u],
                                         static_cast<unsigned long long>(
                                             BbSections::main_xray.pass_fn_off[pi]),
                                         prows[k].ms, prows[k].calls);
                        }
                        log_out += '\n';
                    }
                }
                } // if (deep_enabled)
                {
                    static std::array<std::uint64_t, 10> prev_gp{};
                    std::array<std::uint64_t, 10> dgp{};
                    for (std::size_t i = 0; i < 10; ++i) {
                        const std::uint64_t cur =
                            BbSections::main_xray.gxpool_stats[i].load(std::memory_order_relaxed);
                        dgp[i] = (mx_seeded && cur >= prev_gp[i]) ? (cur - prev_gp[i]) : 0ULL;
                        prev_gp[i] = cur;
                    }
                    if (mx_seeded && dgp[4] > 0 && cyc_per_ms > 0.0) {
                        const auto to_ms = [&](std::uint64_t c) {
                            return (double(c) / cyc_per_ms) / double(log_df);
                        };
                        AppendLogFmt(
                            log_out,
                            "GxPoolXRay/f (workers=%u, flushes=%.1f/f, wakes=%.1f/f): "
                            "MainWork %.2f | MainSpin %.2f (294=%.2f oth=%.2f last=c0:%.1f/c1:%.1f) | "
                            "WakeSem %.2f | WaitIdle %.2f\n",
                            BbSections::main_xray.gxpool_workers.load(std::memory_order_relaxed),
                            double(dgp[4]) / double(log_df), double(dgp[5]) / double(log_df),
                            to_ms(dgp[0]), to_ms(dgp[1]), to_ms(dgp[6]), to_ms(dgp[7]),
                            double(dgp[8]) / double(log_df), double(dgp[9]) / double(log_df),
                            to_ms(dgp[2]), to_ms(dgp[3]));
                    }
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxParTasks> prev_ptot{};
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxParTasks> prev_pt0{};
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxParTasks> prev_pcnt{};
                    static std::array<std::uint64_t, BbSections::MainXRay::MaxParTasks> prev_pitm{};
                    struct ParRow {
                        std::size_t idx;
                        double tot_ms;
                        double t0_ms;
                        double calls;
                        double items;
                        double max_ms;
                    };
                    std::array<ParRow, BbSections::MainXRay::MaxParTasks> parrows{};
                    std::size_t pn2 = 0;
                    const std::size_t pcnt2 = std::min<std::size_t>(
                        BbSections::main_xray.par_count.load(std::memory_order_acquire),
                        BbSections::MainXRay::MaxParTasks);
                    for (std::size_t i = 0; i < pcnt2; ++i) {
                        const std::uint64_t ct =
                            BbSections::main_xray.par_tot_cycles[i].load(std::memory_order_relaxed);
                        const std::uint64_t c0 =
                            BbSections::main_xray.par_t0_cycles[i].load(std::memory_order_relaxed);
                        const std::uint64_t cc =
                            BbSections::main_xray.par_calls[i].load(std::memory_order_relaxed);
                        const std::uint64_t ci =
                            BbSections::main_xray.par_items[i].load(std::memory_order_relaxed);
                        const std::uint64_t cm =
                            BbSections::main_xray.par_max_cycles[i].exchange(0ULL, std::memory_order_relaxed);
                        const std::uint64_t dt_ = (mx_seeded && ct >= prev_ptot[i]) ? (ct - prev_ptot[i]) : 0ULL;
                        const std::uint64_t d0_ = (mx_seeded && c0 >= prev_pt0[i]) ? (c0 - prev_pt0[i]) : 0ULL;
                        const std::uint64_t dc_ = (mx_seeded && cc >= prev_pcnt[i]) ? (cc - prev_pcnt[i]) : 0ULL;
                        const std::uint64_t di_ = (mx_seeded && ci >= prev_pitm[i]) ? (ci - prev_pitm[i]) : 0ULL;
                        prev_ptot[i] = ct;
                        prev_pt0[i] = c0;
                        prev_pcnt[i] = cc;
                        prev_pitm[i] = ci;
                        if (dt_ > 0 && cyc_per_ms > 0.0) {
                            const double tms = (double(dt_) / cyc_per_ms) / double(log_df);
                            if (tms >= 0.02) {
                                parrows[pn2++] = {i, tms, (double(d0_) / cyc_per_ms) / double(log_df),
                                                  double(dc_) / double(log_df), double(di_) / double(log_df),
                                                  double(cm) / cyc_per_ms};
                            }
                        }
                    }
                    if (mx_seeded && pn2 > 0) {
                        std::sort(parrows.begin(), parrows.begin() + pn2,
                                  [](const ParRow& a, const ParRow& b) { return a.tot_ms > b.tot_ms; });
                        log_out += "GxParTaskXRay/f:";
                        const std::size_t show = std::min<std::size_t>(
                            pn2, BbSections::main_xray.deep_enabled.load(std::memory_order_relaxed) ? 8 : 5);
                        for (std::size_t k = 0; k < show; ++k) {
                            const auto& r = parrows[k];
                            AppendLogFmt(log_out, "%s 0x%llx tot=%.2f(t0=%.2f,max=%.2f,%.0fc/%.0fi)",
                                         k ? " |" : "",
                                         static_cast<unsigned long long>(BbSections::main_xray.par_fn_off[r.idx]),
                                         r.tot_ms, r.t0_ms, r.max_ms, r.calls, r.items);
                        }
                        log_out += '\n';
                    }
                    if (mx_seeded && log_df > 0 && cyc_per_ms > 0.0 && BbGameEngine::Enabled()) {
                        const BbGameEngine::Cmd294XRaySnapshot c294 =
                            BbGameEngine::ConsumeCmd294XRaySnapshot();
                        if (c294.count > 0) {
                            log_out += "Cmd294XRay/f:";
                            const std::size_t show294 = std::min<std::size_t>(c294.count, 44u);
                            for (std::size_t k = 0; k < show294; ++k) {
                                const auto& r = c294.rows[k];
                                const double ms = (double(r.cycles) / cyc_per_ms) / double(log_df);
                                const double cnt = double(r.calls) / double(log_df);
                                const std::uint32_t kind = static_cast<std::uint32_t>(r.tag >> 56u);
                                const std::uint64_t off = r.tag & 0x00FFFFFFFFFFFFFFULL;
                                if (kind == 0xFEu) {
                                    AppendLogFmt(log_out, "%s replay=%.2f(%.0fc)", k ? " |" : "", ms, cnt);
                                } else if (kind == 0xFFu) {
                                    AppendLogFmt(log_out, "%s ovfl=%.2f(%.0fc)", k ? " |" : "", ms, cnt);
                                } else if (kind == 0x01u) {
                                    AppendLogFmt(log_out, "%s prep=%.2f(%.0fc)", k ? " |" : "", ms, cnt);
                                } else if (kind == 0x02u || kind == 0x06u || kind == 0x07u) {
                                    AppendLogFmt(log_out, "%s op%u=%.2f(%.0fc)", k ? " |" : "", kind, ms, cnt);
                                } else if (kind == 0x05u) {
                                    AppendLogFmt(log_out, "%s in@0x%llx=%.2f(%.0fc)", k ? " |" : "",
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                } else if (kind == 0xF0u) {
                                    AppendLogFmt(log_out, "%s sfx@0x%llx=%.2f(%.0fc)", k ? " |" : "",
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                } else if (kind == 0xF1u) {
                                    AppendLogFmt(log_out, "%s mat@0x%llx=%.2f(%.0fc)", k ? " |" : "",
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                } else if (kind == 0xF2u) {
                                    AppendLogFmt(log_out, "%s pass@0x%llx=%.2f(%.0fc)", k ? " |" : "",
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                } else if (kind == 0xF3u) {
                                    AppendLogFmt(log_out, "%s lis@0x%llx=%.2f(%.0fc)", k ? " |" : "",
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                } else if (kind == 0xF4u) {
                                    AppendLogFmt(log_out, "%s emit@0x%llx=%.2f(%.0fc)", k ? " |" : "",
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                } else if (kind == 0xF5u) {
                                    AppendLogFmt(log_out, "%s item@0x%llx=%.2f(%.0fc)", k ? " |" : "",
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                } else if (kind == 0xF6u) {
                                    AppendLogFmt(log_out, "%s perm@0x%llx=%.2f(%.0fc)", k ? " |" : "",
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                } else if (kind == 0xF8u) {
                                    AppendLogFmt(log_out, "%s opF8=%.2f(%.0fc)", k ? " |" : "", ms, cnt);
                                } else {
                                    AppendLogFmt(log_out, "%s op%u@0x%llx=%.2f(%.0fc)",
                                                 k ? " |" : "", kind,
                                                 static_cast<unsigned long long>(off), ms, cnt);
                                }
                            }
                            log_out += '\n';
                        }
                    }
                    static std::array<std::uint64_t, 9> prev_ao{};
                    std::array<std::uint64_t, 9> cur_ao{};
                    gx_adhoc_opt_snapshot(cur_ao.data());
                    std::array<std::uint64_t, 9> dao{};
                    for (std::size_t i = 1; i <= 6; ++i) {
                        dao[i] = (mx_seeded && cur_ao[i] >= prev_ao[i]) ? (cur_ao[i] - prev_ao[i]) : 0ULL;
                        prev_ao[i] = cur_ao[i];
                    }
                    dao[8] = (mx_seeded && cur_ao[8] >= prev_ao[8]) ? (cur_ao[8] - prev_ao[8]) : 0ULL;
                    prev_ao[8] = cur_ao[8];
                    if (mx_seeded && log_df > 0) {
                        const double inv_f = 1.0 / double(log_df);
                        const std::uint32_t act_w = static_cast<std::uint32_t>(cur_ao[7] & 0xFFFFFFFFULL);
                        const std::uint32_t ext_w = static_cast<std::uint32_t>(cur_ao[7] >> 32);
                        AppendLogFmt(
                            log_out,
                            "AdhocOpt/f [%s, w=%u+%u]: CullAVX2=%.0f | SkinAVX2=%.0fb (IdSkip=%.0fb) | "
                            "DequeFast=%.0f | ExtraW=%.1f | RBLinear=%.0f | Tlsf294=%.0f\n",
                            cur_ao[0] ? "ON" : "OFF", act_w, ext_w,
                            double(dao[1]) * inv_f, double(dao[2]) * inv_f, double(dao[3]) * inv_f,
                            double(dao[4]) * inv_f, double(dao[5]) * inv_f,
                            double(dao[6]) * inv_f, double(dao[8]) * inv_f);
                    }
                }
                if (BbSections::main_xray.deep_enabled.load(std::memory_order_relaxed) &&
                    BbGameEngine::Enabled()) {
                    const BbGameEngine::Stage2XRaySnapshot s2 = BbGameEngine::ConsumeStage2XRaySnapshot();
                    if (s2.loc_samples > 0) {
                        const double inv_l = 1.0 / double(s2.loc_samples);
                        AppendLogFmt(
                            log_out,
                            "Stage2LocXRay/f (n=%llu): Q1=%.3f ms (%.0f/f bones=%.0f/%.0f "
                            "eb0p=0x%llx rag[p=0x%llx ext=%.3f sync=%.3f]) | "
                            "Q2=%.3f ms (%.0f/f) | Vtbls:",
                            static_cast<unsigned long long>(s2.loc_samples),
                            double(s2.loc_q1_ns) * 1e-6 * inv_l,
                            double(s2.loc_q1_items) * inv_l,
                            double(s2.loc_bones_dirty) * inv_l,
                            double(s2.loc_bones_tot) * inv_l,
                            static_cast<unsigned long long>(s2.loc_eb0_parent_vtbl),
                            static_cast<unsigned long long>(s2.loc_rag_parent_vtbl),
                            double(s2.loc_rag_ext_ns) * 1e-6 * inv_l,
                            double(s2.loc_rag_sync_ns) * 1e-6 * inv_l,
                            double(s2.loc_q2_ns) * 1e-6 * inv_l,
                            double(s2.loc_q2_items) * inv_l);
                        std::array<BbGameEngine::Stage2LocVtblBucket,
                                   BbGameEngine::Stage2XRaySnapshot::kMaxLocVtbls>
                            vts{};
                        for (std::size_t i = 0; i < vts.size(); ++i) vts[i] = s2.loc_q1_vtbls[i];
                        std::sort(vts.begin(), vts.end(), [](const auto& a, const auto& b) {
                            return a.ns > b.ns;
                        });
                        for (std::size_t i = 0; i < vts.size() && vts[i].items > 0; ++i) {
                            AppendLogFmt(log_out, "%s 0x%llx=%.3f(%.0f)", i ? " |" : "",
                                         static_cast<unsigned long long>(vts[i].vtable),
                                         double(vts[i].ns) * 1e-6 * inv_l,
                                         double(vts[i].items) * inv_l);
                        }
                        log_out += '\n';
                    }
                    if (s2.gfx_samples > 0) {
                        const double inv_g = 1.0 / double(s2.gfx_samples);
                        const auto ms_g = [inv_g](std::uint64_t ns) {
                            return double(ns) * 1e-6 * inv_g;
                        };
                        AppendLogFmt(
                            log_out,
                            "Stage2GfxXRay/f (n=%llu): Timer=%.3f | GParam=%.3f | Env10=%.3f | "
                            "L22e0=%.3f(%.0f) | Le92a=%.3f(%.0f) | S222d=%.3f | Le720=%.3f(%.0f) | "
                            "S226a=%.3f | DefQ=%.3f(sk=%.0f) | S1062=%.3f | S231c=%.3f | "
                            "L1da2=%.3f(%.0f) | M2Lst=%.3f(%.0f) | M2_1f6e=%.3f | M2_vt40=%.3f(vt=0x%llx)\n",
                            static_cast<unsigned long long>(s2.gfx_samples),
                            ms_g(s2.gfx_timer_ns), ms_g(s2.gfx_gparam_ns), ms_g(s2.gfx_env10_ns),
                            ms_g(s2.gfx_l22e0_ns), double(s2.gfx_l22e0_cnt) * inv_g,
                            ms_g(s2.gfx_le92a_ns), double(s2.gfx_le92a_cnt) * inv_g,
                            ms_g(s2.gfx_s222d_ns),
                            ms_g(s2.gfx_le720_ns), double(s2.gfx_le720_cnt) * inv_g,
                            ms_g(s2.gfx_s226a_ns),
                            ms_g(s2.gfx_defq_ns), double(s2.gfx_defq_skips) * inv_g,
                            ms_g(s2.gfx_sub1062_ns), ms_g(s2.gfx_sub231c_ns),
                            ms_g(s2.gfx_list1da2_ns), double(s2.gfx_list1da2_cnt) * inv_g,
                            ms_g(s2.gfx_m2_list_ns), double(s2.gfx_m2_list_cnt) * inv_g,
                            ms_g(s2.gfx_m2_1f6e_ns), ms_g(s2.gfx_m2_vt40_ns),
                            static_cast<unsigned long long>(s2.gfx_m2_vt40_vtable));
                    }
                    const BbGameEngine::Stage4ClothXRaySnapshot s4 =
                        BbGameEngine::ConsumeStage4ClothXRaySnapshot();
                    if (s4.samples > 0 || s4.hw_samples > 0) {
                        const double inv_c = s4.samples > 0 ? (1.0 / double(s4.samples)) : 0.0;
                        const double inv_hw = s4.hw_samples > 0 ? (1.0 / double(s4.hw_samples)) : 0.0;
                        AppendLogFmt(
                            log_out,
                            "Stage4ClothXRay/f (n=%llu, ST=%llu MT=%llu): PreCM=%.3f | PostCM=%.3f | "
                            "FinWait=%.3f || HwPre(n=%llu): s17fd=%.3f s1806=%.3f disp=%.3f "
                            "s1e42=%.3f b5a2=%.3f b5b1=%.3f ms\n",
                            static_cast<unsigned long long>(s4.samples),
                            static_cast<unsigned long long>(s4.st_frames),
                            static_cast<unsigned long long>(s4.mt_frames),
                            double(s4.pre_ns) * 1e-6 * inv_c,
                            double(s4.post_ns) * 1e-6 * inv_c,
                            double(s4.wait_ns) * 1e-6 * inv_c,
                            static_cast<unsigned long long>(s4.hw_samples),
                            double(s4.hw_17fd_ns) * 1e-6 * inv_hw,
                            double(s4.hw_1806_ns) * 1e-6 * inv_hw,
                            double(s4.hw_disp_ns) * 1e-6 * inv_hw,
                            double(s4.hw_1e42_ns) * 1e-6 * inv_hw,
                            double(s4.hw_b5a2_ns) * 1e-6 * inv_hw,
                            double(s4.hw_b5b1_ns) * 1e-6 * inv_hw);
                    }
                    const BbGameEngine::Stage5XRaySnapshot s5 =
                        BbGameEngine::ConsumeStage5XRaySnapshot();
                    if (s5.pool_waves > 0 && log_df > 0) {
                        const double inv_f = 1.0 / double(log_df);
                        const double inv_ps =
                            s5.pool_samples > 0 ? (1.0 / double(s5.pool_samples)) : 0.0;
                        const double waves_per_f = double(s5.pool_waves) * inv_f;
                        AppendLogFmt(
                            log_out,
                            "Stage5HavokPoolXRay/f (w=%u, waves=%.1f/f, fast=%llu/%llu): "
                            "Disp=%.3f | Wait=%.3f ms (wFutex=%.2f/f mFutex=%.2f/f)\n",
                            s5.pool_workers, waves_per_f,
                            static_cast<unsigned long long>(s5.pool_fast_waves),
                            static_cast<unsigned long long>(s5.pool_waves),
                            double(s5.pool_dispatch_ns) * 1e-6 * inv_ps * waves_per_f,
                            double(s5.pool_wait_ns) * 1e-6 * inv_ps * waves_per_f,
                            double(s5.pool_worker_futex_wakes) * inv_f,
                            double(s5.pool_main_futex_waits) * inv_f);
                    }
                    if (s5.hkb_samples > 0 || s5.lua_samples > 0) {
                        const double inv_h =
                            s5.hkb_samples > 0 ? (1.0 / double(s5.hkb_samples)) : 0.0;
                        const double inv_u =
                            s5.lua_samples > 0 ? (1.0 / double(s5.lua_samples)) : 0.0;
                        AppendLogFmt(
                            log_out,
                            "Stage5MoveMapXRay/f (hkb=%llu w=%.1f): Pre=%.3f | Chr=%.3f | "
                            "Add=%.3f | Disp=%.3f | Main=%.3f | Wait=%.3f | Post=%.3f "
                            "[ae30=%.3f(p992=%.3f n=%.0f vt=0x%llx) cc20=%.3f b380=%.3f "
                            "cdb0=%.3f lst=%.3f] || Lua(n=%llu): s1312=%.3f [1339=%.3f "
                            "12f0=%.3f(ev=%.0f grp=%.0f c=%.0f ef=%.0f/%.0f",
                            static_cast<unsigned long long>(s5.hkb_samples),
                            double(s5.hkb_waves_tot) * inv_h,
                            double(s5.hkb_pre_ns) * 1e-6 * inv_h,
                            double(s5.hkb_char_ns) * 1e-6 * inv_h,
                            double(s5.hkb_add_ns) * 1e-6 * inv_h,
                            double(s5.hkb_wave_disp_ns) * 1e-6 * inv_h,
                            double(s5.hkb_wave_main_ns) * 1e-6 * inv_h,
                            double(s5.hkb_wave_wait_ns) * 1e-6 * inv_h,
                            double(s5.hkb_post_ns) * 1e-6 * inv_h,
                            double(s5.hkb_post_ae30_ns) * 1e-6 * inv_h,
                            double(s5.hkb_p992_ns) * 1e-6 * inv_h,
                            double(s5.hkb_p992_cnt) * inv_h,
                            static_cast<unsigned long long>(s5.hkb_p992_hot_vt),
                            double(s5.hkb_post_cc20_ns) * 1e-6 * inv_h,
                            double(s5.hkb_post_b380_ns) * 1e-6 * inv_h,
                            double(s5.hkb_post_cdb0_ns) * 1e-6 * inv_h,
                            double(s5.hkb_post_lst_ns) * 1e-6 * inv_h,
                            static_cast<unsigned long long>(s5.lua_samples),
                            double(s5.lua_1312_ns) * 1e-6 * inv_u,
                            double(s5.lua_1339_ns) * 1e-6 * inv_u,
                            double(s5.lua_12f0_ns) * 1e-6 * inv_u,
                            double(s5.emevd_events) * inv_u,
                            double(s5.emevd_groups) * inv_u,
                            double(s5.emevd_conds) * inv_u,
                            double(s5.eflag_hits) * inv_u,
                            double(s5.eflag_total) * inv_u);
                        std::array<BbGameEngine::Stage5XRaySnapshot::EmevdCondVtBucket,
                                   BbGameEngine::Stage5XRaySnapshot::kMaxEmevdCondVts>
                            ec_vts{};
                        for (std::size_t i = 0; i < ec_vts.size(); ++i) {
                            ec_vts[i] = s5.emevd_cond_vts[i];
                        }
                        std::sort(ec_vts.begin(), ec_vts.end(),
                                  [](const auto& a, const auto& b) { return a.count > b.count; });
                        if (ec_vts[0].count > 0) {
                            log_out += " cvt=[";
                            for (std::size_t i = 0; i < 4u && i < ec_vts.size() && ec_vts[i].count > 0; ++i) {
                                AppendLogFmt(log_out, "%s0x%llx=%.0f", i ? " " : "",
                                             static_cast<unsigned long long>(ec_vts[i].vt_vma),
                                             double(ec_vts[i].count) * inv_u);
                            }
                            log_out += "]";
                        } else {
                            AppendLogFmt(log_out, " cvt=0x%llx",
                                         static_cast<unsigned long long>(s5.emevd_cond_hot_vt));
                        }
                        AppendLogFmt(log_out, ") 1322=%.3f] | s13c6=%.3f\n",
                                     double(s5.lua_1322_ns) * 1e-6 * inv_u,
                                     double(s5.lua_13c6_ns) * 1e-6 * inv_u);
                        const double inv_f_dl = log_df > 0 ? (1.0 / double(log_df)) : 0.0;
                        std::array<BbGameEngine::Stage5XRaySnapshot::DlEvCallerBucket,
                                   BbGameEngine::Stage5XRaySnapshot::kMaxDlEvCallers>
                            dl_callers{};
                        for (std::size_t i = 0; i < dl_callers.size(); ++i) {
                            dl_callers[i] = s5.dlev_callers[i];
                        }
                        std::sort(dl_callers.begin(), dl_callers.end(),
                                  [](const auto& a, const auto& b) { return a.ns > b.ns; });
                        AppendLogFmt(
                            log_out,
                            "Stage5SmXRay/f: CC=%.3f[L1=%.3f Ph=%.3f L2=%.3f n=%.0f cc=0x%llx ph=0x%llx] | "
                            "Rag=%.3f | Foot=%.3f(n=%.0f) | Hand=%.3f | Dock=%.3f || "
                            "DlEv/f: mW=%.1f(fast=%.1f spin=%.1f cond=%.1f %.3f ms) wSpin=%.1f wCond=%.1f",
                            double(s5.hkb_sm_cc_l1_ns + s5.hkb_sm_cc_ph_ns + s5.hkb_sm_cc_l2_ns) * 1e-6 * inv_h,
                            double(s5.hkb_sm_cc_l1_ns) * 1e-6 * inv_h,
                            double(s5.hkb_sm_cc_ph_ns) * 1e-6 * inv_h,
                            double(s5.hkb_sm_cc_l2_ns) * 1e-6 * inv_h,
                            double(s5.hkb_sm_cc_cnt) * inv_h,
                            static_cast<unsigned long long>(s5.hkb_sm_cc_vt),
                            static_cast<unsigned long long>(s5.hkb_sm_phys_vt),
                            double(s5.hkb_sm_rag_ns) * 1e-6 * inv_h,
                            double(s5.hkb_sm_foot_ns) * 1e-6 * inv_h,
                            double(s5.hkb_sm_foot_cnt) * inv_h,
                            double(s5.hkb_sm_hand_ns) * 1e-6 * inv_h,
                            double(s5.hkb_sm_dock_ns) * 1e-6 * inv_h,
                            double(s5.dlev_main_waits) * inv_f_dl,
                            double(s5.dlev_main_fast) * inv_f_dl,
                            double(s5.dlev_main_spin) * inv_f_dl,
                            double(s5.dlev_main_cond) * inv_f_dl,
                            double(s5.dlev_main_ns) * 1e-6 * inv_f_dl,
                            double(s5.dlev_wrk_spin) * inv_f_dl,
                            double(s5.dlev_wrk_cond) * inv_f_dl);
                        for (std::size_t i = 0; i < dl_callers.size() && dl_callers[i].waits > 0; ++i) {
                            AppendLogFmt(log_out, " [0x%llx=%.3f(%.1f)]",
                                         static_cast<unsigned long long>(dl_callers[i].caller_vma),
                                         double(dl_callers[i].ns) * 1e-6 * inv_f_dl,
                                         double(dl_callers[i].waits) * inv_f_dl);
                        }
                        if (s5.dlpool_sync_flushes > 0) {
                            AppendLogFmt(log_out, " | DlPool(fl=%.1f q=%.1f help=%.1f wk=%.1f)",
                                         double(s5.dlpool_sync_flushes) * inv_f_dl,
                                         double(s5.dlpool_q_sum) * inv_f_dl,
                                         double(s5.dlpool_main_helped) * inv_f_dl,
                                         double(s5.dlpool_wakes_sent) * inv_f_dl);
                        }
                        log_out += '\n';
                    }
                    if (s5.wcm_samples > 0) {
                        const double inv_w = 1.0 / double(s5.wcm_samples);
                        AppendLogFmt(
                            log_out,
                            "Stage5WcmXRay/f (n=%llu act=%.0f lod=%.0f dorm=%.0f): "
                            "Bld=%.3f Srt=%.3f W0=%.3f | "
                            "W1[pre=%.3f k+h=%.3f(wk=%.3f p0=%.3f rst=%.3f m=%.1f) wt=%.3f post=%.3f] | "
                            "P2=%.3f | Hkb=%.3f W2=%.3f | "
                            "W3[vte0=%.3f k+h=%.3f(wk=%.3f p0=%.3f rst=%.3f m=%.1f) wt=%.3f] | tk=%.3f | "
                            "vtf8=%.3f[1a4d=%.3f 1515=%.3f sp=%.3f tl=%.3f] | vt110=%.3f\n",
                            static_cast<unsigned long long>(s5.wcm_samples),
                            double(s5.wcm_n_act) * inv_w,
                            double(s5.wcm_n_lod) * inv_w,
                            double(s5.wcm_n_dorm) * inv_w,
                            double(s5.wcm_build_ns) * 1e-6 * inv_w,
                            double(s5.wcm_sort_ns) * 1e-6 * inv_w,
                            double(s5.wcm_wait0_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w1_pre_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w1_kick_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w1_wake_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w1_p0_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w1_rest_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w1_mcnt) * inv_w,
                            double(s5.wcm_w1_wait_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w1_post_ns) * 1e-6 * inv_w,
                            double(s5.wcm_p2_ns) * 1e-6 * inv_w,
                            double(s5.wcm_hkb_ns) * 1e-6 * inv_w,
                            double(s5.wcm_wait2_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w3_pre_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w3_kick_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w3_wake_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w3_p0_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w3_rest_ns) * 1e-6 * inv_w,
                            double(s5.wcm_w3_mcnt) * inv_w,
                            double(s5.wcm_w3_wait_ns) * 1e-6 * inv_w,
                            double(s5.wcm_tail_kick_ns) * 1e-6 * inv_w,
                            double(s5.wcm_vtf8_ns) * 1e-6 * inv_w,
                            double(s5.wcm_vtf8_1a4d_ns) * 1e-6 * inv_w,
                            double(s5.wcm_vtf8_1515_ns) * 1e-6 * inv_w,
                            double(s5.wcm_vtf8_speff_ns) * 1e-6 * inv_w,
                            double(s5.wcm_vtf8_tail_ns) * 1e-6 * inv_w,
                            double(s5.wcm_vt110_ns) * 1e-6 * inv_w);
                    }
                    if (s5.nvm_samples > 0) {
                        const double inv_n = 1.0 / double(s5.nvm_samples);
                        AppendLogFmt(
                            log_out,
                            "Stage5NvmXRay/f (n=%llu): blk=%.3f ai=%.3f[mt=%.0f%% sec=%.0f dir=%.1f rr=%.3f sil=%.3f path=%.3f chr=%.3f] "
                            "fr=%.3f s34b0=%.3f s8ad0=%.3f dbg=%.3f(%.0f/%.0f) tail=%.3f\n",
                            static_cast<unsigned long long>(s5.nvm_samples),
                            double(s5.nvm_blk_ns) * 1e-6 * inv_n,
                            double(s5.nvm_ai_ns) * 1e-6 * inv_n,
                            double(s5.nvm_ai_mt) * 100.0 * inv_n,
                            double(s5.nvm_ai_sec) * inv_n,
                            double(s5.nvm_ai_dirty) * inv_n,
                            double(s5.nvm_ai_rr_ns) * 1e-6 * inv_n,
                            double(s5.nvm_ai_sil_ns) * 1e-6 * inv_n,
                            double(s5.nvm_ai_path_ns) * 1e-6 * inv_n,
                            double(s5.nvm_ai_chr_ns) * 1e-6 * inv_n,
                            double(s5.nvm_frust_ns) * 1e-6 * inv_n,
                            double(s5.nvm_s34b0_ns) * 1e-6 * inv_n,
                            double(s5.nvm_s8ad0_ns) * 1e-6 * inv_n,
                            double(s5.nvm_dbgloop_ns) * 1e-6 * inv_n,
                            double(s5.nvm_dbg_called) * inv_n,
                            double(s5.nvm_dbg_tot) * inv_n,
                            double(s5.nvm_tail_ns) * 1e-6 * inv_n);
                    }
                    if (s5.wai_samples > 0) {
                        const double inv_w = 1.0 / double(s5.wai_samples);
                        AppendLogFmt(
                            log_out,
                            "Stage5AiXRay/14b (n=%llu, sub=%.2f act=%.2f): d41d0=%.3f b9230=%.3f(%.1fc) tmr=%.3f vt10=%.3f\n",
                            static_cast<unsigned long long>(s5.wai_samples),
                            double(s5.wai_sub_cnt) * inv_w,
                            double(s5.wai_act_cnt) * inv_w,
                            double(s5.wai_d41d0_ns) * 1e-6 * inv_w * 14.0,
                            double(s5.wai_b9230_ns) * 1e-6 * inv_w * 14.0,
                            double(s5.wai_b9230_cnt) * inv_w * 14.0,
                            double(s5.wai_tmr_ns) * 1e-6 * inv_w * 14.0,
                            double(s5.wai_vt10_ns) * 1e-6 * inv_w * 14.0);
                    }
                    if (s5.wcm_samples > 0) {
                        const double inv_w = 1.0 / double(s5.wcm_samples);
                        AppendLogFmt(
                            log_out,
                            "Stage5RagXRay/f: d3c5=%.3f(%.1f) df90=%.3f(%.1f) 11040=%.3f(%.1f) 11650=%.3f(%.1f) | "
                            "f5e0=%.3f(%.1f bl=%.1f) f450=%.3f(%.1f map=%.3f syn=%.3f lp=%.3f sk=%.0f ac=%.0f)\n",
                            double(s5.rag_d3c5_ns) * 1e-6 * inv_w,
                            double(s5.rag_d3c5_cnt) * inv_w,
                            double(s5.rag_df90_ns) * 1e-6 * inv_w,
                            double(s5.rag_df90_cnt) * inv_w,
                            double(s5.rag_11040_ns) * 1e-6 * inv_w,
                            double(s5.rag_11040_cnt) * inv_w,
                            double(s5.rag_11650_ns) * 1e-6 * inv_w,
                            double(s5.rag_11650_cnt) * inv_w,
                            double(s5.rag_f5e0_ns) * 1e-6 * inv_w,
                            double(s5.rag_f5e0_cnt) * inv_w,
                            double(s5.rag_f5e0_blend) * inv_w,
                            double(s5.rag_f450_ns) * 1e-6 * inv_w,
                            double(s5.rag_f450_cnt) * inv_w,
                            double(s5.rag_f450_map_ns) * 1e-6 * inv_w,
                            double(s5.rag_f450_syn_ns) * 1e-6 * inv_w,
                            double(s5.rag_f450_lp_ns) * 1e-6 * inv_w,
                            double(s5.rag_f450_skip) * inv_w,
                            double(s5.rag_f450_act) * inv_w);
                    }
                    const auto s3 = BbGameEngine::ConsumeStage3MenuXRaySnapshot();
                    if (s3.samples > 0) {
                        const double inv_m = 1.0 / double(s3.samples);
                        AppendLogFmt(
                            log_out,
                            "Stage3MenuXRay/f (n=%llu): osk=%.3f | ctrl1baf=%.3f | act1cd9=%.3f | act16d8=%.3f | flt16dc=%.3f | misc=%.3f | sf1f62=%.3f[mtx=%.3f sync=%.3f push=%.3f mv=%.1f]\n",
                            static_cast<unsigned long long>(s3.samples),
                            double(s3.s2016_ns) * 1e-6 * inv_m,
                            double(s3.s1baf_ns) * 1e-6 * inv_m,
                            double(s3.s1cd9_ns) * 1e-6 * inv_m,
                            double(s3.s16d8_ns) * 1e-6 * inv_m,
                            double(s3.s16dc_ns) * 1e-6 * inv_m,
                            double(s3.misc_ns) * 1e-6 * inv_m,
                            double(s3.s1f62_ns) * 1e-6 * inv_m,
                            double(s3.sf_mtx_ns) * 1e-6 * inv_m,
                            double(s3.sf_sync_ns) * 1e-6 * inv_m,
                            double(s3.sf_push_ns) * 1e-6 * inv_m,
                            double(s3.sf_movies) * inv_m);
                    }
                }
                mx_seeded = true;
            }
            {
                static BbCpu2Opt::Counters prev_c2{};
                static bool c2_seeded = false;
                const BbCpu2Opt::Counters cur_c2 = BbCpu2Opt::g_counters;
                const auto c2_delta = [&](std::uint64_t cur, std::uint64_t& prev) -> std::uint64_t {
                    const std::uint64_t d = (c2_seeded && cur >= prev) ? (cur - prev) : 0ULL;
                    prev = cur;
                    return d;
                };
                const std::uint64_t d_smp_h = c2_delta(cur_c2.smp_l1_hits, prev_c2.smp_l1_hits);
                const std::uint64_t d_smp_t = c2_delta(cur_c2.smp_l1_total, prev_c2.smp_l1_total);
                const std::uint64_t d_pass_h =
                    c2_delta(cur_c2.pass_skip_hits, prev_c2.pass_skip_hits);
                const std::uint64_t d_pass_t =
                    c2_delta(cur_c2.pass_skip_total, prev_c2.pass_skip_total);
                const std::uint64_t d_cull_s =
                    c2_delta(cur_c2.cull_pre_skips, prev_c2.cull_pre_skips);
                const std::uint64_t d_pso_f =
                    c2_delta(cur_c2.pso_fast_hits, prev_c2.pso_fast_hits);
                const std::uint64_t d_finv_s =
                    c2_delta(cur_c2.flat_inv_skips, prev_c2.flat_inv_skips);
                const std::uint64_t d_vdup_s =
                    c2_delta(cur_c2.vel_dup_skips, prev_c2.vel_dup_skips);
                const std::uint64_t d_vsm_s =
                    c2_delta(cur_c2.vsm_page_skips, prev_c2.vsm_page_skips);
                if (c2_seeded && log_df > 0 && (d_smp_t + d_pass_t + d_pso_f + d_cull_s) > 0) {
                    const double inv_f = 1.0 / double(log_df);
                    AppendLogFmt(
                        log_out,
                        "Cpu2Opt/f [%s]: SmpL1=%.0f/%.0f | PassSkip=%.0f/%.0f | CullSkip=%.0f | "
                        "PsoFast=%.0f | FlatInvSkip=%.0f | VelDupSkip=%.0f | VsmPgSkip=%.0f\n",
                        BbCpu2Opt::Enabled() ? "ON" : "OFF",
                        double(d_smp_h) * inv_f, double(d_smp_t) * inv_f,
                        double(d_pass_h) * inv_f, double(d_pass_t) * inv_f,
                        double(d_cull_s) * inv_f, double(d_pso_f) * inv_f,
                        double(d_finv_s) * inv_f, double(d_vdup_s) * inv_f,
                        double(d_vsm_s) * inv_f);
                }
                c2_seeded = true;
            }
            {
                const BbClothExp::XpbdTelemetrySnapshot xpbd =
                    BbClothExp::Xpbd_ConsumeTelemetrySnapshot();
                if (xpbd.sim_calls > 0 && log_df > 0) {
                    const double inv_f = 1.0 / double(log_df);
                    const double inv_c = 1.0 / double(xpbd.sim_calls);
                    const double aero_skip_pct =
                        xpbd.aero_substeps > 0
                            ? (100.0 * double(xpbd.aero_skipped) / double(xpbd.aero_substeps))
                            : 0.0;
                    const double ccd_skip_pct =
                        xpbd.ccd_substeps > 0
                            ? (100.0 * double(xpbd.ccd_skipped) / double(xpbd.ccd_substeps))
                            : 0.0;
                    std::uint64_t tot_links = 0;
                    for (int b = 0; b < 6; ++b) {
                        tot_links += xpbd.stretch_hist[b];
                    }
                    const char* p99_bucket = "<=2%";
                    double over15_pct = 0.0;
                    if (tot_links > 0) {
                        static constexpr const char* kBuckets[6] = {
                            "<=2%", "<=5%", "<=15%", "<=50%", "<=100%", ">100%"};
                        const std::uint64_t p99_target = (tot_links * 99u + 99u) / 100u;
                        std::uint64_t acc = 0;
                        for (int b = 0; b < 6; ++b) {
                            acc += xpbd.stretch_hist[b];
                            if (acc >= p99_target) {
                                p99_bucket = kBuckets[b];
                                break;
                            }
                        }
                        over15_pct = 100.0 *
                                     double(xpbd.stretch_hist[3] + xpbd.stretch_hist[4] +
                                            xpbd.stretch_hist[5]) /
                                     double(tot_links);
                    }
                    const double pre4f_over15_pct =
                        xpbd.pre4f_links_total > 0
                            ? (100.0 * double(xpbd.pre4f_links_over15) /
                               double(xpbd.pre4f_links_total))
                            : 0.0;
                    AppendLogFmt(
                        log_out,
                        "ClothXPBD/f: calls=%.1f (re=%llu lod=%.1f) | sub=%.2f | sim=%.3f ms (%.1f us/call) | "
                        "free_str: p99%s >15%%=%.2f%%(pre4f=%.2f%%) max=%.1f%%(%c,%s,p=%u,L=%.0fmm|pre4f=%.1f%%) "
                        "wake=%.1f%%(p=%u) | pen: pre4g=%.1fmm(gt20=%llu) res=%.2fmm | "
                        "aero_skip=%.0f%% | ccd_skip=%.0f%%\n",
                        double(xpbd.sim_calls) * inv_f,
                        static_cast<unsigned long long>(xpbd.reinit_calls),
                        double(xpbd.lod_throttled_calls) * inv_f,
                        double(xpbd.substeps_total) * inv_c,
                        double(xpbd.sim_ns_total) * 1e-6 * inv_f,
                        double(xpbd.sim_ns_total) * 1e-3 * inv_c,
                        p99_bucket,
                        over15_pct,
                        pre4f_over15_pct,
                        xpbd.free_max_stretch_pct,
                        xpbd.worst_stretch_is_tether ? 'T' : 'D',
                        xpbd.worst_stretch_has_pin ? "PF" : "FF",
                        xpbd.worst_stretch_npart,
                        xpbd.worst_stretch_rest_mm,
                        xpbd.pre4f_max_stretch_pct,
                        xpbd.wake_max_stretch_pct,
                        xpbd.wake_stretch_npart,
                        xpbd.pre4g_pen_mm,
                        static_cast<unsigned long long>(xpbd.pre4g_pen_gt20_verts),
                        xpbd.post_res_pen_mm,
                        aero_skip_pct,
                        ccd_skip_pct);
                }
                const BbClothExp::HavokBaselineTelemetrySnapshot havok =
                    BbClothExp::Xpbd_ConsumeHavokBaselineSnapshot();
                if (havok.sampled_steps > 0 && log_df > 0) {
                    std::uint64_t h_tot = 0;
                    for (int b = 0; b < 6; ++b) {
                        h_tot += havok.stretch_hist[b];
                    }
                    const char* h_p99 = "<=2%";
                    double h_over15 = 0.0;
                    if (h_tot > 0) {
                        static constexpr const char* kHBuckets[6] = {
                            "<=2%", "<=5%", "<=15%", "<=50%", "<=100%", ">100%"};
                        const std::uint64_t target = (h_tot * 99u + 99u) / 100u;
                        std::uint64_t acc = 0;
                        for (int b = 0; b < 6; ++b) {
                            acc += havok.stretch_hist[b];
                            if (acc >= target) {
                                h_p99 = kHBuckets[b];
                                break;
                            }
                        }
                        h_over15 = 100.0 *
                                   double(havok.stretch_hist[3] + havok.stretch_hist[4] +
                                          havok.stretch_hist[5]) /
                                   double(h_tot);
                    }
                    AppendLogFmt(
                        log_out,
                        "ClothHavok/f: sampled=%llu | free_str: p99%s >15%%=%.2f%% "
                        "max=%.1f%%(%c,%s,p=%u,L=%.0fmm)\n",
                        static_cast<unsigned long long>(havok.sampled_steps),
                        h_p99,
                        h_over15,
                        havok.free_max_stretch_pct,
                        havok.worst_stretch_is_tether ? 'T' : 'D',
                        havok.worst_stretch_has_pin ? "PF" : "FF",
                        havok.worst_stretch_npart,
                        havok.worst_stretch_rest_mm);
                }
            }
            {
                const std::uint32_t cnt = log_frame_ms_cnt;
                log_frame_ms_cnt = 0;
                float min_ms = 0.0f, p50_ms = 0.0f, p95_ms = 0.0f, p99_ms = 0.0f, max_ms = 0.0f;
                std::uint32_t over_125 = 0, over_150 = 0;
                if (cnt > 0) {
                    std::sort(log_frame_ms_buf.begin(), log_frame_ms_buf.begin() + cnt);
                    min_ms = log_frame_ms_buf[0];
                    p50_ms = log_frame_ms_buf[cnt / 2];
                    p95_ms = log_frame_ms_buf[(cnt * 95u) / 100u];
                    p99_ms = log_frame_ms_buf[(cnt * 99u) / 100u];
                    max_ms = log_frame_ms_buf[cnt - 1u];
                    const int cap_now = BbFrameRate::EffectiveLimit();
                    // Compare against max(cap_ms, p50_ms) so steady GPU/CPU-bound play below the
                    // cap (e.g. 95-115 FPS with Cap 170) is not falsely flagged as >1.25x hitches.
                    const float ref_ms =
                        cap_now > 0 ? std::max(1000.0f / float(cap_now), p50_ms) : p50_ms;
                    for (std::uint32_t i = 0; i < cnt; ++i) {
                        if (log_frame_ms_buf[i] > ref_ms * 1.25f) {
                            ++over_125;
                        }
                        if (log_frame_ms_buf[i] > ref_ms * 1.50f) {
                            ++over_150;
                        }
                    }
                }
                const std::uint64_t cur_pres_pace =
                    BbStats::present_pace_sleep_ns.load(std::memory_order_relaxed);
                const double pres_pace_ms =
                    cur_pres_pace >= prev_pres_pace_ns
                        ? double(cur_pres_pace - prev_pres_pace_ns) / (double(log_df) * 1e6)
                        : 0.0;
                prev_pres_pace_ns = cur_pres_pace;
                const std::uint64_t cur_swap_acq =
                    BbStats::swapchain_acquire_wait_ns.load(std::memory_order_relaxed);
                const double swap_acq_ms =
                    cur_swap_acq >= prev_swap_acq_ns
                        ? double(cur_swap_acq - prev_swap_acq_ns) / (double(log_df) * 1e6)
                        : 0.0;
                prev_swap_acq_ns = cur_swap_acq;
                const std::uint64_t cur_swap_pres =
                    BbStats::swapchain_present_wait_ns.load(std::memory_order_relaxed);
                const double swap_pres_ms =
                    cur_swap_pres >= prev_swap_pres_ns
                        ? double(cur_swap_pres - prev_swap_pres_ns) / (double(log_df) * 1e6)
                        : 0.0;
                prev_swap_pres_ns = cur_swap_pres;

                const std::uint32_t dt_min_u =
                    BbStats::sim_dt_min_us.exchange(0xFFFFFFFFu, std::memory_order_relaxed);
                const std::uint32_t dt_max_u =
                    BbStats::sim_dt_max_us.exchange(0u, std::memory_order_relaxed);
                const float sim_min_ms = dt_min_u != 0xFFFFFFFFu ? float(dt_min_u) * 1e-3f : 0.0f;
                const float sim_max_ms = float(dt_max_u) * 1e-3f;

                const std::uint64_t cur_m_ev =
                    BbStats::mouse_raw_events.load(std::memory_order_relaxed);
                const std::uint64_t cur_m_polls =
                    BbStats::mouse_active_polls.load(std::memory_order_relaxed);
                const std::uint64_t cur_m_zero =
                    BbStats::mouse_zero_polls_moving.load(std::memory_order_relaxed);
                const std::uint64_t cur_m_wake =
                    BbStats::mouse_window_wakeups.load(std::memory_order_relaxed);
                const std::uint64_t d_m_ev = cur_m_ev >= prev_mouse_ev ? (cur_m_ev - prev_mouse_ev) : 0;
                const std::uint64_t d_m_polls =
                    cur_m_polls >= prev_mouse_polls ? (cur_m_polls - prev_mouse_polls) : 0;
                const std::uint64_t d_m_zero =
                    cur_m_zero >= prev_mouse_zero ? (cur_m_zero - prev_mouse_zero) : 0;
                const std::uint64_t d_m_wake =
                    cur_m_wake >= prev_mouse_wake ? (cur_m_wake - prev_mouse_wake) : 0;
                prev_mouse_ev = cur_m_ev;
                prev_mouse_polls = cur_m_polls;
                prev_mouse_zero = cur_m_zero;
                prev_mouse_wake = cur_m_wake;

                const std::uint32_t m_min =
                    BbStats::mouse_ev_per_poll_min.exchange(0xFFFFFFFFu, std::memory_order_relaxed);
                const std::uint32_t m_max =
                    BbStats::mouse_ev_per_poll_max.exchange(0u, std::memory_order_relaxed);
                const double ev_per_poll =
                    d_m_polls > 0 ? (double(d_m_ev) / double(d_m_polls)) : 0.0;

                const std::uint64_t cur_ll_sleep_ns =
                    BbStats::low_latency_sleep_ns.load(std::memory_order_relaxed);
                const double ll_sleep_ms =
                    (log_df > 0 && cur_ll_sleep_ns >= prev_ll_sleep_ns)
                        ? (double(cur_ll_sleep_ns - prev_ll_sleep_ns) / (double(log_df) * 1e6))
                        : 0.0;
                prev_ll_sleep_ns = cur_ll_sleep_ns;
                const double pc_lat_ms =
                    double(BbStats::reflex_pc_latency_us.load(std::memory_order_relaxed)) / 1000.0;
                const auto& ll_s = BbSettings::Get();
                const int ll_b = ll_s.low_latency_backend.load(std::memory_order_relaxed);
                const int ll_m = Vulkan::LowLatency::EffectiveMode(
                    ll_b, ll_s.low_latency.load(std::memory_order_relaxed));
                const char* ll_tag =
                    ll_b == BbSettings::LowLatencyBackendNvReflex
                        ? (ll_m == BbSettings::LowLatencyBoost
                               ? "Reflex+Boost"
                               : (ll_m == BbSettings::LowLatencyOn ? "Reflex" : "Reflex(Off)"))
                        : (ll_b == BbSettings::LowLatencyBackendAmdAntiLag
                               ? (ll_m != BbSettings::LowLatencyOff
                                      ? "AntiLag2"
                                      : (Vulkan::LowLatency::IsAmdWatchdogPaused()
                                             ? "AntiLag2(Paused)"
                                             : (Vulkan::LowLatency::IsAmdFrameGenAutoPaused()
                                                    ? "AntiLag2(FGOff)"
                                                    : (Vulkan::LowLatency::IsAmdCappedAutoPaused()
                                                           ? "AntiLag2(CapOff)"
                                                           : "AntiLag2(Off)"))))
                               : "None");

                AppendLogFmt(
                    log_out,
                    "Pacing (%uf): min %.2f | p50 %.2f | p95 %.2f | p99 %.2f | max %.2f ms"
                    " | >1.25x:%u >1.5x:%u | PresPace %.2f Acq %.2f Pres %.2f ms | SimDt %.2f..%.2f ms"
                    " | LL:%s(slp=%.2f pc=%.1fms)\n"
                    "Input (%.0fs): Mouse %llu ev / %llu active-f (%.1f ev/f, batch %u..%u, 0-ev-gaps %llu)"
                    " | WinWake %llu\n",
                    cnt, min_ms, p50_ms, p95_ms, p99_ms, max_ms, over_125, over_150, pres_pace_ms,
                    swap_acq_ms, swap_pres_ms,
                    sim_min_ms, sim_max_ms, ll_tag, ll_sleep_ms, pc_lat_ms,
                    log_dt, static_cast<unsigned long long>(d_m_ev),
                    static_cast<unsigned long long>(d_m_polls), ev_per_poll,
                    m_min != 0xFFFFFFFFu ? m_min : 0u, m_max,
                    static_cast<unsigned long long>(d_m_zero),
                    static_cast<unsigned long long>(d_m_wake));
            }
#ifndef _WIN32
            AsyncTelemetryWorker::Get().EnqueueThreadCpuAndFlush(
                !frame_stats_on, log_df, log_dt, true, std::move(log_out));
#else
            AsyncTelemetryWorker::Get().EnqueueThreadCpuAndFlush(
                false, 0, 0.0, false, std::move(log_out));
#endif
        }
    }
}

namespace {

struct AbThreadCpuSample {
    int tid{0};
    std::uint64_t runtime_ns{0};
    char name[24]{};
};

std::string FormatAbTimestamp(bool iso) {
    const auto now = std::chrono::system_clock::now();
    const std::time_t now_t = std::chrono::system_clock::to_time_t(now);
    std::tm tm_now{};
#ifdef _WIN32
    localtime_s(&tm_now, &now_t);
#else
    localtime_r(&now_t, &tm_now);
#endif
    char buf[32];
    std::strftime(buf, sizeof(buf), iso ? "%Y-%m-%d %H:%M:%S" : "%Y%m%d_%H%M%S", &tm_now);
    return std::string(buf);
}

std::string CreateAbSnapshotSessionFilePath() {
    std::error_code ec;
    std::filesystem::path log_dir{"logs"};
    if (!std::filesystem::is_directory(log_dir, ec) &&
        !std::filesystem::create_directories(log_dir, ec)) {
        log_dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
        std::filesystem::create_directories(log_dir, ec);
    }
    const std::string stamp = FormatAbTimestamp(false);
    std::filesystem::path candidate = log_dir / ("ab_snapshots_" + stamp + ".txt");
    for (int suffix = 2; std::filesystem::exists(candidate, ec) && suffix < 1000; ++suffix) {
        candidate = log_dir / ("ab_snapshots_" + stamp + "_" + std::to_string(suffix) + ".txt");
    }
    return candidate.string();
}

#ifndef _WIN32
std::vector<AbThreadCpuSample> CaptureLinuxThreadCpuSamples() {
    static const long clk_tck = std::max<long>(1, sysconf(_SC_CLK_TCK));
    std::vector<AbThreadCpuSample> samples;
    samples.reserve(64);
    if (DIR* dir = opendir("/proc/self/task")) {
        char path[128];
        char buf[512];
        while (struct dirent* ent = readdir(dir)) {
            if (ent->d_name[0] < '0' || ent->d_name[0] > '9') {
                continue;
            }
            const int tid = std::atoi(ent->d_name);
            if (tid <= 0) {
                continue;
            }
            std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
            const int fd = open(path, O_RDONLY);
            if (fd < 0) {
                continue;
            }
            const ssize_t n = read(fd, buf, sizeof(buf) - 1);
            close(fd);
            if (n <= 0) {
                continue;
            }
            buf[n] = '\0';
            const char* rparen = std::strrchr(buf, ')');
            if (!rparen || rparen[1] == '\0') {
                continue;
            }
            const char* p = rparen + 2;
            for (int field = 0; field < 11 && *p; ++field) {
                while (*p == ' ') ++p;
                while (*p && *p != ' ') ++p;
            }
            char* endp = nullptr;
            const unsigned long long utime = std::strtoull(p, &endp, 10);
            if (!endp || endp == p) {
                continue;
            }
            const unsigned long long stime = std::strtoull(endp, &endp, 10);
            AbThreadCpuSample row{};
            row.tid = tid;
            row.runtime_ns =
                static_cast<std::uint64_t>((double(utime + stime) * 1e9) / double(clk_tck));
            const char* lparen = std::strchr(buf, '(');
            if (lparen && rparen > lparen + 1) {
                const std::size_t len = std::min<std::size_t>(
                    static_cast<std::size_t>(rparen - lparen - 1), sizeof(row.name) - 1);
                std::memcpy(row.name, lparen + 1, len);
                row.name[len] = '\0';
            }
            if (row.name[0] == '\0') {
                std::snprintf(row.name, sizeof(row.name), "tid:%d", tid);
            }
            samples.push_back(row);
        }
        closedir(dir);
    }
    return samples;
}
#endif

struct AbRawSnapshot {
    std::chrono::steady_clock::time_point tp{};
    std::uint64_t tsc{0};
    std::uint64_t frames{0};
    std::uint64_t fg_frames{0};
    std::uint64_t fg_hudless{0};
    std::uint64_t fg_dispatches{0};
    std::uint64_t draws{0};
    std::uint64_t dispatches{0};
    std::uint64_t submits{0};
    std::uint64_t idle_ns{0};
    std::uint64_t gnm_wait_ns{0};
    std::uint64_t main_cpu_ns{0};
    std::uint64_t main_cpu_frames{0};
    std::uint64_t pacer_sleep_ns{0};
    std::uint64_t pacer_frames{0};
    std::uint64_t main_sync_wait_ns{0};
    std::uint64_t ll_sleep_ns{0};
    std::uint64_t present_ns{0};
    std::uint64_t swap_acq_ns{0};
    std::uint64_t swap_acq_pending_acq_ns{0};
    std::uint64_t swap_acq_khr_ns{0};
    std::uint64_t swap_acq_fence_ns{0};
    std::uint64_t swap_acq_pending_img_ns{0};
    std::uint64_t swap_acq_max_ns{0};
    std::uint64_t swap_pres_ns{0};
    std::uint64_t sync_rec_ns{0};
    std::uint64_t host_copy_ns{0};
    std::uint64_t pipe_drains{0};
    std::uint64_t pipe_drain_cyc{0};
    std::uint64_t pipe_busy_cyc{0};
    std::uint64_t pipe_pkts{0};
    std::uint64_t pipe_tasks{0};
    std::uint64_t res_pkts{0};
    std::uint64_t res_busy_cyc{0};
    std::uint64_t res_wakes{0};
    std::uint64_t b_wait_res_cyc{0};
    std::uint64_t fpso_hits{0};
    std::uint64_t fpso_full{0};
    std::uint64_t faults{0};
    std::uint64_t eop{0};
    std::uint64_t native_buf_hits{0};
    std::uint64_t native_buf_misses{0};
    std::uint64_t native_tex_hits{0};
    std::uint64_t native_tex_misses{0};
    std::uint64_t native_stream_draws{0};
    std::uint64_t legacy_stream_draws{0};
    std::uint64_t desc_saved{0};
    std::uint64_t desc_total{0};
    std::uint64_t dont_care_passes{0};
    std::uint64_t total_render_passes{0};
    std::uint64_t async_comp_submits{0};
    std::uint64_t async_comp_busy_ns{0};
    std::uint64_t async_comp_vsm{0};
    std::uint64_t async_comp_bloom{0};
    std::uint64_t hw_busy_ns{0};
    std::uint64_t hw_gap_ns{0};
    std::uint64_t hw_inter_gap_ns{0};
    std::uint64_t hw_frames{0};
    std::array<std::uint64_t, BbStats::GpuCat_Count> hw_cat_ns{};
    std::array<std::uint64_t, BbStats::GpuSub_Count> hw_subcat_ns{};
    std::array<std::uint64_t, BbSections::Count> ca{};
    std::array<std::uint64_t, BbSections::Count> cb{};
    bool main_xray_ok{false};
    std::array<std::uint64_t, 5> main_xray_buckets{}; // 0=AdhocDraw,1=MoveMap,2=GfxLoc,3=Havok,4=Misc
#ifndef _WIN32
    std::vector<AbThreadCpuSample> thread_cpu{};
#endif
    Vulkan::ShadowMdiGlobalTelemetry shadow_mdi{};
    Vulkan::GbufMdiGlobalTelemetry gbuf_mdi{};
    Vulkan::BindlessRegistry::GlobalTelemetry bindless{};
    Vulkan::StaticMeshRegistry::GlobalTelemetry static_reg{};
    Vulkan::ClusteredLightsGlobalTelemetry clustered_lights{};
    Vulkan::GpuSkinningGlobalTelemetry gpu_skinning{};
    VideoCore::BufferCache::SyncStreamTelemetry sync_stream{};
};

AbRawSnapshot CaptureAbRawSnapshot() noexcept {
    AbRawSnapshot s{};
    s.tp = std::chrono::steady_clock::now();
    s.tsc = __rdtsc();
    s.frames = BbStats::frame_number.load(std::memory_order_relaxed);
    s.fg_frames = BbStats::fg_interpolated_frames.load(std::memory_order_relaxed);
    s.fg_hudless = BbStats::fg_hudless_frames.load(std::memory_order_relaxed);
    s.fg_dispatches = BbStats::fg_total_dispatches.load(std::memory_order_relaxed);
    s.draws = BbStats::draws.load(std::memory_order_relaxed);
    s.dispatches = BbStats::dispatches.load(std::memory_order_relaxed);
    s.submits = Vulkan::Scheduler::recorded_submissions.load(std::memory_order_relaxed);
    s.idle_ns = BbStats::gpu_idle_ns.load(std::memory_order_relaxed);
    s.gnm_wait_ns = BbStats::gnm_frame_wait_ns.load(std::memory_order_relaxed);
    s.main_cpu_ns = BbStats::main_cpu_busy_ns.load(std::memory_order_relaxed);
    s.main_cpu_frames = BbStats::main_cpu_frames.load(std::memory_order_relaxed);
    s.pacer_sleep_ns = BbStats::pacer_sleep_ns.load(std::memory_order_relaxed);
    s.pacer_frames = BbStats::pacer_frames.load(std::memory_order_relaxed);
    s.main_sync_wait_ns = BbStats::main_sync_wait_ns.load(std::memory_order_relaxed);
    s.ll_sleep_ns = BbStats::low_latency_sleep_ns.load(std::memory_order_relaxed);
    s.present_ns = BbStats::present_wait_ns.load(std::memory_order_relaxed);
    s.swap_acq_ns = BbStats::swapchain_acquire_wait_ns.load(std::memory_order_relaxed);
    s.swap_acq_pending_acq_ns =
        BbStats::swapchain_acq_pending_acq_ns.load(std::memory_order_relaxed);
    s.swap_acq_khr_ns = BbStats::swapchain_acq_khr_ns.load(std::memory_order_relaxed);
    s.swap_acq_fence_ns = BbStats::swapchain_acq_fence_ns.load(std::memory_order_relaxed);
    s.swap_acq_pending_img_ns =
        BbStats::swapchain_acq_pending_img_ns.load(std::memory_order_relaxed);
    s.swap_acq_max_ns = BbStats::swapchain_acq_max_ns.load(std::memory_order_relaxed);
    s.swap_pres_ns = BbStats::swapchain_present_wait_ns.load(std::memory_order_relaxed);
    s.sync_stream = VideoCore::BufferCache::SnapshotSyncStreamTelemetry();
    s.sync_rec_ns = BbStats::sync_recording_ns.load(std::memory_order_relaxed) +
                    BbStats::tick_wait_ns.load(std::memory_order_relaxed);
    s.host_copy_ns = BbStats::host_copies_wait_ns.load(std::memory_order_relaxed) +
                     BbStats::copy_threads_wait_ns.load(std::memory_order_relaxed);
    s.pipe_drains = BbSections::pipe_drains.load(std::memory_order_relaxed);
    s.pipe_drain_cyc = BbSections::pipe_drain_cycles.load(std::memory_order_relaxed);
    s.pipe_busy_cyc = BbSections::pipe_busy_cycles.load(std::memory_order_relaxed);
    s.pipe_pkts = BbSections::pipe_packets.load(std::memory_order_relaxed);
    s.pipe_tasks = BbSections::pipe_tasks.load(std::memory_order_relaxed);
    s.res_pkts = BbSections::resolve_packets.load(std::memory_order_relaxed);
    s.res_busy_cyc = BbSections::resolve_busy_cycles.load(std::memory_order_relaxed);
    s.res_wakes = BbSections::resolve_wakes.load(std::memory_order_relaxed);
    s.b_wait_res_cyc = BbSections::stage_b_wait_res_cycles.load(std::memory_order_relaxed);
    s.fpso_hits = BbSections::fast_pso_hits.load(std::memory_order_relaxed);
    s.fpso_full = BbSections::fast_pso_full.load(std::memory_order_relaxed);
    s.faults = BbStats::tracker_faults_total.load(std::memory_order_relaxed);
    s.eop = BbStats::legacy_eop_decoded.load(std::memory_order_relaxed);
    s.native_buf_hits = BbStats::native_buf_hits.load(std::memory_order_relaxed);
    s.native_buf_misses = BbStats::native_buf_misses.load(std::memory_order_relaxed);
    s.native_tex_hits = BbStats::native_tex_hits.load(std::memory_order_relaxed);
    s.native_tex_misses = BbStats::native_tex_misses.load(std::memory_order_relaxed);
    s.native_stream_draws = BbStats::native_stream_draws.load(std::memory_order_relaxed);
    s.legacy_stream_draws = BbStats::legacy_stream_draws.load(std::memory_order_relaxed);
    s.desc_saved = BbStats::desc_push_saved.load(std::memory_order_relaxed);
    s.desc_total = BbStats::desc_push_total.load(std::memory_order_relaxed);
    s.dont_care_passes = BbStats::dont_care_passes.load(std::memory_order_relaxed);
    s.total_render_passes = BbStats::total_render_passes.load(std::memory_order_relaxed);
    s.async_comp_submits = BbStats::async_compute_submits.load(std::memory_order_relaxed);
    s.async_comp_busy_ns = BbStats::async_compute_busy_ns.load(std::memory_order_relaxed);
    s.async_comp_vsm = BbStats::async_compute_vsm_waves.load(std::memory_order_relaxed);
    s.async_comp_bloom = BbStats::async_compute_bloom_waves.load(std::memory_order_relaxed);
    s.hw_busy_ns = BbStats::hw_gpu_busy_ns.load(std::memory_order_relaxed);
    s.hw_gap_ns = BbStats::hw_gpu_gap_ns.load(std::memory_order_relaxed);
    s.hw_inter_gap_ns = BbStats::hw_gpu_inter_gap_ns.load(std::memory_order_relaxed);
    s.hw_frames = BbStats::hw_gpu_frames.load(std::memory_order_relaxed);
    for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
        s.hw_cat_ns[c] = BbStats::hw_gpu_cat_ns[c].load(std::memory_order_relaxed);
    }
    for (std::size_t sc = 0; sc < BbStats::GpuSub_Count; ++sc) {
        s.hw_subcat_ns[sc] = BbStats::hw_gpu_subcat_ns[sc].load(std::memory_order_relaxed);
    }
    for (std::size_t i = 0; i < BbSections::Count; ++i) {
        s.ca[i] = BbSections::cycles_a[i].load(std::memory_order_relaxed);
        s.cb[i] = BbSections::cycles_b[i].load(std::memory_order_relaxed);
    }
    if (BbSections::main_xray.installed.load(std::memory_order_relaxed)) {
        s.main_xray_ok = true;
        const std::size_t gcnt = std::min<std::size_t>(
            BbSections::main_xray.group_count.load(std::memory_order_acquire),
            BbSections::MainXRay::MaxGroups);
        for (std::size_t g = 0; g < gcnt; ++g) {
            const std::uint64_t cyc =
                BbSections::main_xray.cycles_t0[g].load(std::memory_order_relaxed);
            if (cyc == 0u) {
                continue;
            }
            std::size_t bi = 4u;
            if (BbSections::main_xray.name_ready[g].load(std::memory_order_acquire)) {
                const char* nm = BbSections::main_xray.names[g];
                if (std::strcmp(nm, "AdhocDraw") == 0) {
                    bi = 0u;
                } else if (std::strcmp(nm, "MoveMapStep") == 0) {
                    bi = 1u;
                } else if (std::strcmp(nm, "GraphicsStep") == 0 ||
                           std::strcmp(nm, "LocationStep") == 0) {
                    bi = 2u;
                } else if (std::strncmp(nm, "Havok", 5) == 0) {
                    bi = 3u;
                }
            }
            s.main_xray_buckets[bi] += cyc;
        }
    }
#ifndef _WIN32
    s.thread_cpu = CaptureLinuxThreadCpuSamples();
#endif
    s.shadow_mdi = Vulkan::VkShadowMdiPass::SnapshotTelemetryGlobal();
    s.gbuf_mdi = Vulkan::VkGbufMdiPass::SnapshotTelemetryGlobal();
    s.bindless = Vulkan::BindlessRegistry::SnapshotTelemetryGlobal();
    s.static_reg = Vulkan::StaticMeshRegistry::SnapshotTelemetryGlobal();
    s.clustered_lights = Vulkan::VkClusteredLightPass::SnapshotTelemetryGlobal();
    s.gpu_skinning = Vulkan::VkGpuSkinningPass::SnapshotTelemetryGlobal();
    return s;
}

struct AbTelemetryBench {
    static constexpr std::uint32_t kWarmupFrames = 15u;
    static constexpr std::uint32_t kCaptureFrames = 120u;

    enum class State : int {
        Idle = 0,
        Warmup = 1,
        Capturing = 2,
        Done = 3,
    };

    std::atomic<bool> active{false};
    std::mutex mtx;
    State state{State::Idle};
    std::uint32_t warmup_done{0};
    std::uint32_t capture_done{0};
    std::uint32_t snapshot_seq{0};
    std::uint64_t last_seen_frame{0};
    AbRawSnapshot start{};
    double ms_sum{0.0};
    double ms_sq_sum{0.0};
    std::array<float, 256> ms_samples{};
    std::uint32_t ms_count{0};
    std::string session_file_path;
    std::string last_text;
};

AbTelemetryBench g_ab_bench{};

std::string FormatAbSnapshotReport(std::uint32_t snap_id, const AbRawSnapshot& a,
                                   const AbRawSnapshot& b, double ms_sum, double ms_sq_sum,
                                   const float* ms_samples, std::uint32_t ms_count,
                                   const HudBreakdown& h) {
    const auto d64 = [](std::uint64_t end_v, std::uint64_t start_v) noexcept -> std::uint64_t {
        return end_v >= start_v ? (end_v - start_v) : 0ULL;
    };
    const std::uint64_t df = std::max<std::uint64_t>(
        1ULL, static_cast<std::uint64_t>(static_cast<std::uint32_t>(b.frames) -
                                         static_cast<std::uint32_t>(a.frames)));
    const std::uint64_t d_fg = d64(b.fg_frames, a.fg_frames);
    const std::uint64_t disp_frames = df + d_fg;
    const double dt = std::max(1e-4, std::chrono::duration<double>(b.tp - a.tp).count());
    const double inv_f = 1.0 / double(df);
    const std::uint64_t dtsc = b.tsc > a.tsc ? (b.tsc - a.tsc) : 1ULL;
    const double cyc_per_ms = double(dtsc) / (dt * 1000.0);
    const auto cyc_to_ms = [&](std::uint64_t c) -> double {
        return cyc_per_ms > 0.0 ? (double(c) / cyc_per_ms) * inv_f : 0.0;
    };
    const auto ns_to_ms = [&](std::uint64_t ns) -> double {
        return (double(ns) * 1e-6) * inv_f;
    };

    const double fps = double(disp_frames) / dt;
    const double frame_ms = (dt * 1000.0) / double(disp_frames);
    double jitter_ms = 0.0;
    float p50_ms = 0.0f, p95_ms = 0.0f, p99_ms = 0.0f, max_ms = 0.0f;
    if (ms_count > 1u) {
        const double mean_p = ms_sum / double(ms_count);
        const double var_p = std::max(0.0, (ms_sq_sum / double(ms_count)) - mean_p * mean_p);
        jitter_ms = std::sqrt(var_p);
    }
    if (ms_count > 0u) {
        std::vector<float> sorted(ms_samples, ms_samples + ms_count);
        std::sort(sorted.begin(), sorted.end());
        p50_ms = sorted[ms_count / 2u];
        p95_ms = sorted[(ms_count * 95u) / 100u];
        p99_ms = sorted[(ms_count * 99u) / 100u];
        max_ms = sorted[ms_count - 1u];
    }

    const double draws_pf = double(d64(b.draws, a.draws)) * inv_f;
    const double disps_pf = double(d64(b.dispatches, a.dispatches)) * inv_f;
    const double submits_pf = double(d64(b.submits, a.submits)) * inv_f;

    std::array<std::uint64_t, BbSections::Count> dca{}, dcb{};
    for (std::size_t i = 0; i < BbSections::Count; ++i) {
        dca[i] = d64(b.ca[i], a.ca[i]);
        dcb[i] = d64(b.cb[i], a.cb[i]);
    }

    // CPU 1 Game Engine
    const double idle_a_ms = ns_to_ms(d64(b.idle_ns, a.idle_ns));
    const double raw_gnm_wait_ms = ns_to_ms(d64(b.gnm_wait_ns, a.gnm_wait_ns));
    const std::uint64_t d_main_cpu_f = d64(b.main_cpu_frames, a.main_cpu_frames);
    double c1_work_ms = idle_a_ms;
    double c1_gnm_ms = std::min(raw_gnm_wait_ms, frame_ms);
    if (d_main_cpu_f > 0u) {
        const double raw_m = (double(d64(b.main_cpu_ns, a.main_cpu_ns)) * 1e-6) / double(d_main_cpu_f);
        c1_work_ms = std::clamp(raw_m, 0.02, std::max(0.02, frame_ms));
        c1_gnm_ms = std::min(raw_gnm_wait_ms, std::max(0.0, frame_ms - c1_work_ms));
    }
    const int cap_limit = BbFrameRate::EffectiveLimit();
    const std::uint64_t d_pacer_f = d64(b.pacer_frames, a.pacer_frames);
    double c1_cap_ms = 0.0, c1_ll_ms = 0.0, c1_sync_ms = 0.0;
    if (d_pacer_f > 0u) {
        const double max_non_cpu = std::max(0.0, frame_ms - c1_work_ms - c1_gnm_ms);
        const double meas_pace =
            (double(d64(b.pacer_sleep_ns, a.pacer_sleep_ns)) * 1e-6) / double(d_pacer_f);
        const double meas_ll =
            (double(d64(b.ll_sleep_ns, a.ll_sleep_ns)) * 1e-6) / double(d_pacer_f);
        c1_cap_ms = cap_limit > 0 ? std::clamp(meas_pace, 0.0, max_non_cpu) : 0.0;
        c1_ll_ms = std::clamp(meas_ll, 0.0, std::max(0.0, max_non_cpu - c1_cap_ms));
        const double raw_sync =
            d_main_cpu_f > 0u
                ? ((double(d64(b.main_sync_wait_ns, a.main_sync_wait_ns)) * 1e-6) /
                   double(d_main_cpu_f))
                : 0.0;
        c1_sync_ms = std::clamp(raw_sync - c1_gnm_ms, 0.0,
                                std::max(0.0, max_non_cpu - c1_cap_ms - c1_ll_ms));
    }
    const double c1_adhoc = b.main_xray_ok ? cyc_to_ms(d64(b.main_xray_buckets[0], a.main_xray_buckets[0])) : 0.0;
    const double c1_movemap = b.main_xray_ok ? cyc_to_ms(d64(b.main_xray_buckets[1], a.main_xray_buckets[1])) : 0.0;
    const double c1_gfxloc = b.main_xray_ok ? cyc_to_ms(d64(b.main_xray_buckets[2], a.main_xray_buckets[2])) : 0.0;
    const double c1_havok = b.main_xray_ok ? cyc_to_ms(d64(b.main_xray_buckets[3], a.main_xray_buckets[3])) : 0.0;
    const double c1_misc = b.main_xray_ok ? cyc_to_ms(d64(b.main_xray_buckets[4], a.main_xray_buckets[4])) : 0.0;
    const double c1_other =
        b.main_xray_ok
            ? std::max(0.0, c1_work_ms - (c1_adhoc + c1_movemap + c1_gfxloc + c1_havok + c1_misc))
            : 0.0;

    // CPU 2 & CPU 3 + PipeXRay (exact parity with UpdateHudBreakdown)
    const double gpu_present_ms = ns_to_ms(d64(b.present_ns, a.present_ns));
    const double raw_sync_rec_ms = ns_to_ms(d64(b.sync_rec_ns, a.sync_rec_ns));
    const double sync_rec_ms = std::max(0.0, raw_sync_rec_ms - gpu_present_ms);
    const double host_copy_ms = ns_to_ms(d64(b.host_copy_ns, a.host_copy_ns));
    const double present_sync_ms = gpu_present_ms + sync_rec_ms + host_copy_ms;
    const double swap_acq_ms = ns_to_ms(d64(b.swap_acq_ns, a.swap_acq_ns));
    const double swap_acq_pending_acq_ms =
        ns_to_ms(d64(b.swap_acq_pending_acq_ns, a.swap_acq_pending_acq_ns));
    const double swap_acq_khr_ms = ns_to_ms(d64(b.swap_acq_khr_ns, a.swap_acq_khr_ns));
    const double swap_acq_fence_ms = ns_to_ms(d64(b.swap_acq_fence_ns, a.swap_acq_fence_ns));
    const double swap_acq_pending_img_ms =
        ns_to_ms(d64(b.swap_acq_pending_img_ns, a.swap_acq_pending_img_ns));
    const double swap_acq_max_ms = double(b.swap_acq_max_ns) * 1e-6;
    const double swap_pres_ms = ns_to_ms(d64(b.swap_pres_ns, a.swap_pres_ns));
    const double sync_strm_kib_pf =
        (double(d64(b.sync_stream.streamed_bytes, a.sync_stream.streamed_bytes)) / 1024.0) * inv_f;
    const double sync_strm_cp_pf =
        double(d64(b.sync_stream.streamed_copies, a.sync_stream.streamed_copies)) * inv_f;
    const double sync_strm_max_kib = double(b.sync_stream.max_copy_bytes) / 1024.0;
    const double sync_strm_big_pf =
        double(d64(b.sync_stream.promoted_big_blocks, a.sync_stream.promoted_big_blocks)) * inv_f;

    const double a_decode_ms = cyc_to_ms(dca[BbSections::ADecode]);
    const double a_ring_ms = cyc_to_ms(dca[BbSections::ARing]);
    const double a_drain_ms = cyc_to_ms(d64(b.pipe_drain_cyc, a.pipe_drain_cyc));
    const double a_flush_ms = cyc_to_ms(dca[BbSections::Flush]);
    const double a_pm4_ms = std::max(0.0, a_decode_ms - a_ring_ms);
    const double a_total_ms = a_pm4_ms + a_ring_ms + a_drain_ms;

    const double raw_b_total_ms = cyc_to_ms(d64(b.pipe_busy_cyc, a.pipe_busy_cyc));
    const double b_total_ms = std::max(0.0, raw_b_total_ms - gpu_present_ms);
    const double b_vram_ms = cyc_to_ms(dcb[BbSections::ObtainVram]);
    double b_bind_buf_ms = cyc_to_ms(dcb[BbSections::BindBuffers]);
    double b_vtx_idx_ms =
        cyc_to_ms(dcb[BbSections::ResolveVertexBuffers] + dcb[BbSections::ResolveIndexBuffer]);
    double b_bind_tex_ms = cyc_to_ms(dcb[BbSections::BindTextures]);
    double b_pipe_bind_ms = cyc_to_ms(dcb[BbSections::PipelineBind]);
    double b_prep_state_ms = cyc_to_ms(dcb[BbSections::PrepareRenderState]);
    double b_begin_rp_ms = cyc_to_ms(dcb[BbSections::BeginRendering]);
    double b_emit_vtx_ms = cyc_to_ms(dcb[BbSections::EmitVertexBuffers]);
    double b_dyn_state_ms = cyc_to_ms(dcb[BbSections::UpdateDynamicState]);
    double b_kick_ms = cyc_to_ms(dcb[BbSections::Kick]);
    double b_motion_hle_ms =
        cyc_to_ms(dcb[BbSections::Motion] + dcb[BbSections::Preupload] +
                  dcb[BbSections::DispatchRecord]);
    const double b_buffers_ms = b_bind_buf_ms + b_vtx_idx_ms + b_vram_ms;
    const double b_tex_desc_ms = b_bind_tex_ms + b_pipe_bind_ms;
    const double b_state_pass_ms = b_prep_state_ms + b_begin_rp_ms + b_emit_vtx_ms +
                                   b_dyn_state_ms + b_kick_ms + b_motion_hle_ms;
    const double b_tasks_ms = std::max(0.0, cyc_to_ms(dcb[BbSections::Task]) - gpu_present_ms);
    const double b_packet_misc_ms = std::max(
        0.0, b_total_ms - (b_buffers_ms + b_tex_desc_ms + b_state_pass_ms + b_tasks_ms));

    const double pipe_pkts_pf = double(d64(b.pipe_pkts, a.pipe_pkts)) * inv_f;
    const double pipe_tasks_pf = double(d64(b.pipe_tasks, a.pipe_tasks)) * inv_f;
    const double res_pkts_pf = double(d64(b.res_pkts, a.res_pkts)) * inv_f;
    const double res_busy_ms = cyc_to_ms(d64(b.res_busy_cyc, a.res_busy_cyc));
    const double b_wait_res_ms = cyc_to_ms(d64(b.b_wait_res_cyc, a.b_wait_res_cyc));
    const double b_draw_rec_ms = cyc_to_ms(dcb[BbSections::DrawRecord]);
    const double b_disp_rec_ms = cyc_to_ms(dcb[BbSections::DispatchRecord]);
    const double b_packet_ms = std::max(0.0, cyc_to_ms(dcb[BbSections::Packet]) - gpu_present_ms);
    const double b_unpack_ms =
        std::max(0.0, b_packet_ms - b_draw_rec_ms - b_tasks_ms - b_disp_rec_ms);
    double b_draw_misc_ms =
        std::max(0.0, b_draw_rec_ms - (b_buffers_ms + b_tex_desc_ms + b_state_pass_ms));

    const double a_tasks_ms = std::max(0.0, cyc_to_ms(dca[BbSections::Task]) - gpu_present_ms);
    const double a_sync_base_ms = a_flush_ms + a_tasks_ms + a_drain_ms;
    const double a_draw_ms = cyc_to_ms(dca[BbSections::ADraw]);
    const double a_pipeline_ms = cyc_to_ms(dca[BbSections::APipeline]);
    const double a_postdraw_ms = cyc_to_ms(dca[BbSections::APostDraw]);
    const std::uint64_t dfh = d64(b.fpso_hits, a.fpso_hits);
    const std::uint64_t dff = d64(b.fpso_full, a.fpso_full);
    const double fpso_pct = (dfh + dff) > 0u ? (100.0 * double(dfh) / double(dfh + dff)) : 100.0;
    const double fpso_full_pf = double(dff) * inv_f;

    const bool a_pipelined = (b_total_ms >= 0.02);
    double a_2a = 0.0, a_2b = 0.0, a_2c = 0.0, a_2d = 0.0, a_2e = 0.0;
    if (a_pipelined) {
        const double a_post_only = std::max(0.0, a_postdraw_ms - a_ring_ms);
        const double a_draw_misc = std::max(0.0, a_draw_ms - a_pipeline_ms - a_postdraw_ms);
        a_2b = a_pipeline_ms;
        a_2c = a_post_only;
        a_2d = a_ring_ms;
        a_2e = a_draw_misc + a_sync_base_ms;
        a_2a = std::max(0.0, a_total_ms - (a_2b + a_2c + a_2d + a_2e));
    } else {
        const double a_buf_only = cyc_to_ms(dca[BbSections::BindBuffers] +
                                            dca[BbSections::ResolveVertexBuffers] +
                                            dca[BbSections::ResolveIndexBuffer]);
        a_2b = a_buf_only + a_ring_ms;
        a_2c = cyc_to_ms(dca[BbSections::BindTextures] + dca[BbSections::PipelineBind]);
        const double a_dd = cyc_to_ms(dca[BbSections::DrawRecord] + dca[BbSections::DispatchRecord]);
        a_2d = std::max(0.0, a_dd - (a_buf_only + a_2c));
        a_2e = a_sync_base_ms;
        a_2a = std::max(0.0, a_total_ms - (a_2b + a_2c + a_2d + a_2e));
        b_bind_buf_ms = cyc_to_ms(dca[BbSections::BindBuffers]);
        b_vtx_idx_ms =
            cyc_to_ms(dca[BbSections::ResolveVertexBuffers] + dca[BbSections::ResolveIndexBuffer]);
        b_bind_tex_ms = cyc_to_ms(dca[BbSections::BindTextures]);
        b_pipe_bind_ms = cyc_to_ms(dca[BbSections::PipelineBind]);
        b_prep_state_ms = cyc_to_ms(dca[BbSections::PrepareRenderState]);
        b_begin_rp_ms = cyc_to_ms(dca[BbSections::BeginRendering]);
        b_emit_vtx_ms = cyc_to_ms(dca[BbSections::EmitVertexBuffers]);
        b_dyn_state_ms = cyc_to_ms(dca[BbSections::UpdateDynamicState]);
        b_kick_ms = cyc_to_ms(dca[BbSections::Kick]);
        b_motion_hle_ms = cyc_to_ms(dca[BbSections::Motion] + dca[BbSections::Preupload] +
                                    dca[BbSections::DispatchRecord]);
        const double u_sum = b_prep_state_ms + b_begin_rp_ms + b_emit_vtx_ms + b_dyn_state_ms +
                             b_kick_ms + b_motion_hle_ms;
        b_draw_misc_ms = std::max(0.0, cyc_to_ms(dca[BbSections::DrawRecord]) -
                                           (a_buf_only + a_2c + u_sum));
    }

    // GPU HW Timestamps
    const std::uint64_t d_hw_f = d64(b.hw_frames, a.hw_frames);
    const double inv_hw = d_hw_f > 0u ? (1.0 / double(d_hw_f)) : 0.0;
    const double gpu_busy = double(d64(b.hw_busy_ns, a.hw_busy_ns)) * 1e-6 * inv_hw;
    const double gpu_gap = double(d64(b.hw_gap_ns, a.hw_gap_ns)) * 1e-6 * inv_hw;
    const double gpu_inter = double(d64(b.hw_inter_gap_ns, a.hw_inter_gap_ns)) * 1e-6 * inv_hw;
    std::array<double, BbStats::GpuCat_Count> cat{};
    for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
        cat[c] = double(d64(b.hw_cat_ns[c], a.hw_cat_ns[c])) * 1e-6 * inv_hw;
    }
    std::array<double, BbStats::GpuSub_Count> sub{};
    for (std::size_t sc = 0; sc < BbStats::GpuSub_Count; ++sc) {
        sub[sc] = double(d64(b.hw_subcat_ns[sc], a.hw_subcat_ns[sc])) * 1e-6 * inv_hw;
    }

    // Mode line metadata
    const auto& cfg = BbSettings::Get();
    const auto out_dim = BbSettings::CurrentOutput();
    const auto sh_mode = Vulkan::GetShadowMdiMode();
    const bool sh_force = cfg.dbg_shadow_mdi_force_legacy.load(std::memory_order_relaxed);
    const bool sh_bisect =
        BbUnifiedBisect::IsAllEverythingActive(cfg) ||
        (cfg.dbg_draw_bisect.load(std::memory_order_relaxed) &&
         cfg.dbg_draw_filter.load(std::memory_order_relaxed) == BbUnifiedBisect::kFilterShadowPasses &&
         cfg.dbg_draw_force_legacy_shadows.load(std::memory_order_relaxed));
    const char* sh_str =
        sh_mode == Vulkan::ShadowMdiMode::Off ? "OFF(env=0)"
        : sh_mode == Vulkan::ShadowMdiMode::DryRunAudit ? "AUDIT(env=2)"
        : sh_force ? "OFF(ForceLegacy)"
        : sh_bisect ? "OFF(BisectLegacy)"
                    : "ON";
    const auto gb_mode = Vulkan::GetGbufMdiMode();
    const bool gb_force = cfg.dbg_gbuf_mdi_force_legacy.load(std::memory_order_relaxed);
    const bool gb_blocked = Vulkan::StaticMeshRegistry::IsGbufMotionOrProxyBlockedGlobal() ||
                            !Vulkan::BindlessRegistry::IsAvailableGlobal();
    const bool gb_hiz_env = Vulkan::GetGbufHiZEnvEnabled();
    const bool gb_hiz_cfg = cfg.dbg_gbuf_mdi_hiz_enable.load(std::memory_order_relaxed);
    const bool gb_lod_env = Vulkan::GetGbufLodEnvEnabled();
    const bool gb_lod_cfg = cfg.dbg_gbuf_mdi_gpu_lod_enable.load(std::memory_order_relaxed);
    const bool gb_dp_locked_off = Vulkan::GetGbufDepthPrepassEnvLockedOff();
    const bool gb_dp_force_off =
        cfg.dbg_gbuf_mdi_depth_prepass_force_off.load(std::memory_order_relaxed);
    const char* gb_str =
        gb_mode == Vulkan::GbufMdiMode::Off ? "OFF(env=0)"
        : gb_mode == Vulkan::GbufMdiMode::DryRunAudit ? "AUDIT(env=2)"
        : gb_force ? "OFF(ForceLegacy)"
        : gb_blocked ? "OFF(Target/Bindless)"
                     : "ON";
    const char* hiz_str =
        !gb_hiz_env ? "OFF(env=0)"
        : gb_force ? "OFF(GbufLegacy)"
        : !gb_hiz_cfg ? "OFF(ForceLegacy)"
                      : "ON";
    const char* lod_str =
        !gb_lod_env ? "OFF(env=0)"
        : (gb_force && sh_force) ? "OFF(MdiLegacy)"
        : !gb_lod_cfg ? "OFF(ForceLegacy)"
                      : "ON";
    const char* dp_str =
        gb_dp_locked_off ? "OFF(env=0)"
        : gb_force ? "OFF(GbufLegacy)"
        : gb_dp_force_off ? "OFF(Default)"
                          : "ON";
    const char* bl_str =
        !b.bindless.available ? "OFF"
        : (b.bindless.mode == Vulkan::BindlessMode::Active ? "ON" : "AUDIT");
    const auto cl_mode = b.clustered_lights.mode;
    const bool cl_force = cfg.dbg_clustered_lights_force_legacy.load(std::memory_order_relaxed);
    const char* cl_str =
        cl_mode == Vulkan::ClusteredLightsMode::Off ? "OFF(env=0)"
        : cl_mode == Vulkan::ClusteredLightsMode::Audit ? "AUDIT(env=2)"
        : cl_force ? "OFF(ForceLegacy)"
        : b.clustered_lights.recent_overflow ? "OFF(Overflow)"
                                             : "ON";
    const auto skin_mode = b.gpu_skinning.mode;
    const bool skin_force = cfg.dbg_gpu_skinning_force_legacy.load(std::memory_order_relaxed);
    const char* skin_str =
        skin_mode == Vulkan::GpuSkinningMode::Off ? "OFF(env=0)"
        : skin_mode == Vulkan::GpuSkinningMode::Audit ? "AUDIT(env=2)"
        : skin_force ? "OFF(ForceLegacy)"
                     : "ON";
    const auto skin_gb_mode = b.gpu_skinning.gbuf_mode;
    const bool skin_gb_force = cfg.dbg_skin_gbuf_force_legacy.load(std::memory_order_relaxed);
    const char* skin_gb_str =
        (skin_mode == Vulkan::GpuSkinningMode::Off ||
         skin_gb_mode == Vulkan::GpuSkinGbufMode::Off) ? "OFF(env=0)"
        : (skin_mode == Vulkan::GpuSkinningMode::Audit ||
           skin_gb_mode == Vulkan::GpuSkinGbufMode::Audit) ? "AUDIT(env=2)"
        : skin_force ? "OFF(SkinLegacy)"
        : skin_gb_force ? "OFF(ForceLegacy)"
                        : "ON";
    const bool skin_vel_env = Vulkan::IsGpuSkinVelEnvEnabledGlobal();
    const bool skin_vel_force = cfg.dbg_skin_vel_force_legacy.load(std::memory_order_relaxed);
    const char* skin_vel_str =
        (skin_mode == Vulkan::GpuSkinningMode::Off || !skin_vel_env) ? "OFF(env=0)"
        : (skin_mode == Vulkan::GpuSkinningMode::Audit) ? "AUDIT(env=2)"
        : !BbSettings::NativePostFxActive() ? "OFF(Yebis2)"
        : skin_force ? "OFF(SkinLegacy)"
        : skin_vel_force ? "OFF(ForceLegacy)"
                         : "ON";
    const int legacy_toggle_cnt =
        (sh_force ? 1 : 0) + (gb_force ? 1 : 0) + (cl_force ? 1 : 0) + (skin_force ? 1 : 0) +
        (skin_gb_force ? 1 : 0) + (skin_vel_force ? 1 : 0) + (!gb_hiz_cfg ? 1 : 0) +
        (!gb_lod_cfg ? 1 : 0);
    const char* freeze_str = BbCheats::IsWorldFreezeAbLive() ? "ON" : "OFF";
    static constexpr const char* kSqNames[5] = {"Off", "Low", "Default", "High", "Ultra"};
    const int sq_idx = std::clamp(cfg.shadow_quality.load(std::memory_order_relaxed), 0, 4);
    const char* dyn_sh_name =
        BbSettings::DynamicShadowsModeLogName(BbSettings::EffectiveDynamicShadowsMode());
    const std::string up_label = BbSysInfo::FormatActiveUpscalerLabel();
    const std::string loc_label = BbGuestHooks::CurrentLocationLabel();
    const std::string loc_pose = BbGuestHooks::CurrentLocationTelemetrySuffix();
    const bool ns_on = bb_native_stream::Enabled();
    const std::string stamp_iso = FormatAbTimestamp(true);

    // Extra F9 / 15s-HUD metrics computed over the exact 120f window
    const double base_fps = double(df) / dt;
    const double base_frame_ms = (dt * 1000.0) / double(df);
    const double low1_fps = p99_ms > 0.05f ? (1000.0 / double(p99_ms)) : 0.0;
    const double cpu_sum_ms = c1_work_ms + a_total_ms + b_total_ms;
    const double gpu_busy_pct =
        base_frame_ms > 0.05 ? std::clamp(100.0 * gpu_busy / base_frame_ms, 0.0, 100.0) : 0.0;
    const double b_busy_pct =
        base_frame_ms > 0.05 ? std::clamp(100.0 * b_total_ms / base_frame_ms, 0.0, 100.0) : 0.0;
    const double pipe_drains_pf = double(d64(b.pipe_drains, a.pipe_drains)) * inv_f;
    const double res_wakes_pf = double(d64(b.res_wakes, a.res_wakes)) * inv_f;
    const double faults_ps = double(d64(b.faults, a.faults)) / dt;
    const double eop_pf = double(d64(b.eop, a.eop)) * inv_f;
    const std::uint64_t dh = d64(b.native_buf_hits, a.native_buf_hits);
    const std::uint64_t dm = d64(b.native_buf_misses, a.native_buf_misses);
    const double nat_buf_pct = (dh + dm) > 0u ? (100.0 * double(dh) / double(dh + dm)) : 0.0;
    const std::uint64_t dth = d64(b.native_tex_hits, a.native_tex_hits);
    const std::uint64_t dtm = d64(b.native_tex_misses, a.native_tex_misses);
    const double nat_tex_pct = (dth + dtm) > 0u ? (100.0 * double(dth) / double(dth + dtm)) : 0.0;
    const std::uint64_t dns = d64(b.native_stream_draws, a.native_stream_draws);
    const std::uint64_t dls = d64(b.legacy_stream_draws, a.legacy_stream_draws);
    const double nat_strm_pct = (dns + dls) > 0u ? (100.0 * double(dns) / double(dns + dls)) : 0.0;
    const std::uint64_t dds = d64(b.desc_saved, a.desc_saved);
    const std::uint64_t ddt = d64(b.desc_total, a.desc_total);
    const double desc_saved_pct = ddt > 0u ? (100.0 * double(dds) / double(ddt)) : 0.0;
    const std::uint64_t d_dc = d64(b.dont_care_passes, a.dont_care_passes);
    const std::uint64_t d_rp = d64(b.total_render_passes, a.total_render_passes);
    const double ac_busy_ms = ns_to_ms(d64(b.async_comp_busy_ns, a.async_comp_busy_ns));
    const double ac_sub_pf = double(d64(b.async_comp_submits, a.async_comp_submits)) * inv_f;
    const std::uint64_t d_ac_vsm = d64(b.async_comp_vsm, a.async_comp_vsm);
    const std::uint64_t d_ac_bloom = d64(b.async_comp_bloom, a.async_comp_bloom);

    const double a_fpso_sig_ms = cyc_to_ms(dca[BbSections::AFpsoSig]);
    const double a_fpso_flat_ms = cyc_to_ms(dca[BbSections::AFpsoFlat]);
    const double a_fpso_match_ms = cyc_to_ms(dca[BbSections::AFpsoMatch]);
    const double a_cull_batch_ms = cyc_to_ms(dca[BbSections::ACullBatch]);
    const double a_cull_micro_ms = cyc_to_ms(dca[BbSections::ACullMicro]);
    const double a_cull_vsm_ms = cyc_to_ms(dca[BbSections::ACullVsm]);
    const double a_cull_light_ms = cyc_to_ms(dca[BbSections::ACullLight]);
    const double a_cull_vel_ms = cyc_to_ms(dca[BbSections::ACullVel]);
    const double a_cull_vfx_ms = cyc_to_ms(dca[BbSections::ACullVfx]);
    const double b_occ_sort_ms =
        cyc_to_ms(a_pipelined ? dcb[BbSections::BOccSort] : dca[BbSections::BOccSort]);
    const double b_draw_emit_ms =
        cyc_to_ms(a_pipelined ? dcb[BbSections::BDrawEmit] : dca[BbSections::BDrawEmit]);

    // Bottleneck verdict over the 120f window (mirrors F9 LIMIT logic)
    const char* limit_name = "GPU";
    double limit_ms = gpu_busy;
    if (cap_limit > 0 && c1_cap_ms >= 0.40) {
        limit_name = "FPS Cap";
        limit_ms = base_frame_ms;
    } else {
        struct Cand { const char* name; double ms; };
        const Cand cands[] = {
            {"GPU", gpu_busy},
            {"CPU 1 (Game Engine)", c1_work_ms},
            {a_pipelined ? (ns_on ? "CPU 2 (Native Stream)" : "CPU 2 (Stage A)")
                         : "CPU 2 (Unified)", a_total_ms},
            {ns_on ? "CPU 3 (Vulkan Record)" : "CPU 3 (Stage B)", b_total_ms},
        };
        limit_name = cands[0].name;
        limit_ms = cands[0].ms;
        for (const auto& c : cands) {
            if (c.ms > limit_ms) {
                limit_name = c.name;
                limit_ms = c.ms;
            }
        }
    }

    char fg_str[64] = "";
    if (d_fg > 0u) {
        const int fg_mult = std::clamp(BbStats::fg_multiplier.load(std::memory_order_relaxed), 2, 4);
        const int fg_be = BbStats::fg_backend.load(std::memory_order_relaxed);
        const std::uint64_t d_fgh = d64(b.fg_hudless, a.fg_hudless);
        const std::uint64_t d_fgd = d64(b.fg_dispatches, a.fg_dispatches);
        const double hudless_pct = d_fgd > 0u ? (100.0 * double(d_fgh) / double(d_fgd)) : 0.0;
        std::snprintf(fg_str, sizeof(fg_str), " | FG=%s %dx (Base %.1f FPS, HUDless %.0f%%)",
                      fg_be == 2 ? "DLSS" : "FSR3", fg_mult, base_fps, hudless_pct);
    } else if (const int fg_eff = BbSettings::EffectiveFrameGen();
               fg_eff != BbSettings::FrameGenOff) {
        std::snprintf(fg_str, sizeof(fg_str), " | FG=%s(idle)",
                      BbSettings::IsDlssFrameGen(fg_eff) ? "DLSS" : "FSR3");
    }
    char ll_str[48] = "";
    {
        const int ll_b = cfg.low_latency_backend.load(std::memory_order_relaxed);
        const int ll_m = Vulkan::LowLatency::EffectiveMode(
            ll_b, cfg.low_latency.load(std::memory_order_relaxed));
        const std::uint32_t pc_us = BbStats::reflex_pc_latency_us.load(std::memory_order_relaxed);
        if (ll_b == BbSettings::LowLatencyBackendNvReflex) {
            const char* m_str = ll_m == BbSettings::LowLatencyBoost ? "+Boost"
                                : (ll_m == BbSettings::LowLatencyOn ? "On" : "Off");
            if (ll_m != BbSettings::LowLatencyOff && pc_us > 0u) {
                std::snprintf(ll_str, sizeof(ll_str), " | Reflex=%s (%.1fms PC)", m_str,
                              double(pc_us) / 1000.0);
            } else {
                std::snprintf(ll_str, sizeof(ll_str), " | Reflex=%s", m_str);
            }
        } else if (ll_b == BbSettings::LowLatencyBackendAmdAntiLag) {
            std::snprintf(ll_str, sizeof(ll_str), " | AntiLag2=%s",
                          ll_m != BbSettings::LowLatencyOff ? "On" : "Off");
        }
    }

    std::string out;
    out.reserve(6144u);
    AppendLogFmt(
        out,
        "\n=== [AB-SNAPSHOT #%u BEGIN] (%s) ===\n"
        "Mode (%d/8 Legacy): ShadowMDI=%s | GbufMDI=%s | GbufHiZ=%s | GbufLOD=%s | DepthPrePass=%s | "
        "Bindless=%s | ClusteredLights=%s | GpuSkinning=%s | SkinGbuf=%s | SkinVel=%s | WorldFreeze=%s\n"
        "Scene: ShadowQuality=%s/%s | Res=%dx%d->%dx%d | Cap=%d | Up=%s (%s)%s%s | Loc=%s%s\n"
        "Perf (%lluf / %.2fs): FPS=%.1f (%.2f ms/f, 1%%Low=%.1f, Jit=%.2f ms, "
        "p50=%.2f p95=%.2f p99=%.2f max=%.2f) | Draws/f=%.1f | Disp/f=%.1f | Subm/f=%.1f\n"
        "Summary: LIMIT=%s (%.2f ms) | CPU_Sum(1+2+3)=%.2f ms | HW_GPU_Busy=%.2f ms (%.0f%% of frame)\n"
        "RHI Health (120f): Faults=%.1f/s | EoP=%.1f/f | PipeDrains=%.1f/f | B-Busy=%.0f%% | "
        "NatBuf=%.1f%% | NatTex=%.1f%% | NatStrm=%.1f%% | DescSaved=%.1f%% | DontCare=%llu/%llu | "
        "AsyncComp=%.2f ms (Sub=%.1f/f, VSM=+%llu, Bloom=+%llu)\n"
        "CPU 1 Game Engine: Work %.2f ms (AdhocDraw %.2f | MoveMap %.2f | GfxLoc %.2f | Havok %.2f | Misc %.2f | Other %.2f) | "
        "ThreadSync %.2f | FpsCapSleep %.2f | LLSleep %.2f | GnmWait %.2f ms\n"
        "%s: Total %.2f ms -> [%s %.2f | %s %.2f | %s %.2f | %s %.2f | %s %.2f]\n"
        "%s: Total %.2f ms -> [3a.Buffers %.2f | 3b.Tex+Desc %.2f | 3c.Pass+Draw+Disp %.2f | 3d.Tasks %.2f | %s %.2f]\n"
        "PipeXRay/f: Pkts %.0f (Tasks %.0f, Resolve %.0f / %.2f ms, ResWakes %.0f, B_WaitRes %.2f ms) | "
        "FastPSO %.1f%% (full %.0f/f, Sig %.2f Flat %.2f Match %.2f) | "
        "A_Cull[Tot %.2f Micro %.2f Vsm %.2f Light %.2f Vel %.2f Vfx %.2f] | "
        "B_Sub[Unpack %.2f DrawMisc %.2f (OccSort %.2f DrawEmit %.2f) BindBuf %.2f VtxIdx %.2f "
        "(SyncStrm %.1f KiB/f, %.1f cp/f, max %.1f KiB, bigBlk %.1f/f) "
        "BindTex %.2f PipeBind %.2f PrepSt %.2f BeginRP %.2f EmitVtx %.2f DynSt %.2f Kick %.2f Mot %.2f]\n",
        snap_id, stamp_iso.c_str(),
        legacy_toggle_cnt, sh_str, gb_str, hiz_str, lod_str, dp_str, bl_str, cl_str, skin_str,
        skin_gb_str, skin_vel_str, freeze_str,
        kSqNames[sq_idx], dyn_sh_name,
        cfg.active_render_width.load(std::memory_order_relaxed),
        cfg.active_render_height.load(std::memory_order_relaxed),
        out_dim.width, out_dim.height, cap_limit,
        up_label.c_str(), BbSettings::PresetName(BbSettings::RenderPreset()),
        fg_str, ll_str, loc_label.c_str(), loc_pose.c_str(),
        static_cast<unsigned long long>(df), dt, fps, frame_ms, low1_fps, jitter_ms,
        p50_ms, p95_ms, p99_ms, max_ms, draws_pf, disps_pf, submits_pf,
        limit_name, limit_ms, cpu_sum_ms, gpu_busy, gpu_busy_pct,
        faults_ps, eop_pf, pipe_drains_pf, b_busy_pct, nat_buf_pct, nat_tex_pct, nat_strm_pct,
        desc_saved_pct, static_cast<unsigned long long>(d_dc),
        static_cast<unsigned long long>(d_rp), ac_busy_ms, ac_sub_pf,
        static_cast<unsigned long long>(d_ac_vsm), static_cast<unsigned long long>(d_ac_bloom),
        c1_work_ms, c1_adhoc, c1_movemap, c1_gfxloc, c1_havok, c1_misc, c1_other,
        c1_sync_ms, c1_cap_ms, c1_ll_ms, c1_gnm_ms,
        a_pipelined ? (ns_on ? "CPU 2 Native Stream" : "CPU 2 Stage A")
                    : (ns_on ? "CPU 2 Native Vulkan (Unified)" : "CPU 2 DirectVk (Unified)"),
        a_total_ms,
        a_pipelined ? (ns_on ? "2a.CmdStream" : "2a.PM4+Regs") : "2a.Cmd+Cull+PSO", a_2a,
        a_pipelined ? (ns_on ? "2b.DirectPso" : "2b.FastPSO") : "2b.Buf+Vtx+Ring", a_2b,
        a_pipelined ? (ns_on ? "2c.StreamPack" : "2c.PostDraw") : "2c.Tex+PushDesc", a_2c,
        a_pipelined ? "2d.Ring" : "2d.Pass+State+Draw", a_2d,
        a_pipelined ? (ns_on ? "2e.Cull+Sync" : "2e.Misc+Sync") : "2e.Submit+Sync", a_2e,
        ns_on ? "CPU 3 Vulkan Record" : "CPU 3 Stage B",
        b_total_ms, b_buffers_ms, b_tex_desc_ms, b_state_pass_ms, b_tasks_ms,
        ns_on ? "3e.UI+Bridge" : "3e.Packet+Regs", b_packet_misc_ms,
        pipe_pkts_pf, pipe_tasks_pf, res_pkts_pf, res_busy_ms, res_wakes_pf, b_wait_res_ms,
        fpso_pct, fpso_full_pf, a_fpso_sig_ms, a_fpso_flat_ms, a_fpso_match_ms,
        a_cull_batch_ms, a_cull_micro_ms, a_cull_vsm_ms, a_cull_light_ms, a_cull_vel_ms,
        a_cull_vfx_ms,
        b_unpack_ms, b_draw_misc_ms, b_occ_sort_ms, b_draw_emit_ms, b_bind_buf_ms, b_vtx_idx_ms,
        sync_strm_kib_pf, sync_strm_cp_pf, sync_strm_max_kib, sync_strm_big_pf,
        b_bind_tex_ms, b_pipe_bind_ms, b_prep_state_ms, b_begin_rp_ms, b_emit_vtx_ms,
        b_dyn_state_ms, b_kick_ms, b_motion_hle_ms);

#ifndef _WIN32
    // Exact per-thread OS CPU time over this exact 120f window (matches SampleThreadCpu)
    if (!a.thread_cpu.empty() && !b.thread_cpu.empty()) {
        struct TRow {
            double ms;
            const char* name;
        };
        std::vector<TRow> trows;
        trows.reserve(b.thread_cpu.size());
        double all_ms = 0.0;
        for (const auto& cur : b.thread_cpu) {
            std::uint64_t prev_ns = 0u;
            bool found = false;
            for (const auto& prv : a.thread_cpu) {
                if (prv.tid == cur.tid) {
                    prev_ns = prv.runtime_ns;
                    found = true;
                    break;
                }
            }
            if (!found || cur.runtime_ns <= prev_ns) {
                continue;
            }
            const double ms = (double(cur.runtime_ns - prev_ns) * 1e-6) * inv_f;
            if (ms < 0.005) {
                continue;
            }
            all_ms += ms;
            trows.push_back({ms, cur.name});
        }
        std::sort(trows.begin(), trows.end(),
                  [](const TRow& x, const TRow& y) { return x.ms > y.ms; });
        AppendLogFmt(out, "Threads CPU (120f OS): All=%.2f ms/f |", all_ms);
        const std::size_t max_show = std::min<std::size_t>(trows.size(), 10u);
        for (std::size_t i = 0; i < max_show; ++i) {
            AppendLogFmt(out, "%s %s %.2f", i ? "," : "", trows[i].name, trows[i].ms);
        }
        out += "\n";
    }
#endif

    AppendLogFmt(
        out,
        "GPU Render Passes (%lluf): TotalBusy %.2f ms | MidBubble %.2f ms | InterWait %.2f ms | PresentSync %.2f ms | AcqWait %.2f ms (PendingAcq %.2f | AcquireKHR %.2f | AcqFence %.2f | PendingImg %.2f | AcqMax %.2f ms) | PresKHR %.2f ms\n"
        "  1.Shadow %.2f ms (1a.CSM/Spot %.2f | 1b.VSM/PCF %.2f) | 2.GBuf %.2f ms (2a.World/Chr %.2f | 2b.Foliage %.2f)\n"
        "  3.SSAO %.2f ms (3a.RawGen %.2f | 3b.Blur/Up %.3f) | 4.DefPBR %.2f ms (4a.Sun/IBL/Local %.2f | 4b.Sky/Fog/Shafts %.2f | 4c.SSGI %.2f | 4d.VolFog %.2f)\n"
        "  5.SSR %.2f ms (5a.Raymarch %.2f | 5b.HiZ/Mips %.2f) | 6.FwdAlpha %.2f ms (6a.Hair/Blood/Water %.2f | 6b.Particles/VFX %.2f)\n"
        "  7.CompCopy %.2f ms (7a.ParticleCS %.2f | 7b.Copies/HLE %.2f) | %s %.2f ms (8a.DoF %.2f | 8b.MotBlur %.2f | 8c.Bloom/Glow %.2f | 8d.Tonemap/LUT %.2f)\n"
        "  9.AA/Upscale %.2f ms (9a.Upscaler %.2f) | 10.UI/Present %.2f ms (10a.ScaleformHUD %.2f | 10b.RCAS+Overlay+Flip %.2f)\n"
        "HW Sensors: CPU=%d%%/%d%% (%d MHz, %d C) | RAM Proc=%.2f GB (Sys %.2f/%.2f GB) | "
        "GPU=%.0f%%(Drv %d%%) %.1f W | %d MHz | %d C | VRAM Proc %.2f GB (Sys %.2f/%.2f GB)\n",
        static_cast<unsigned long long>(d_hw_f), gpu_busy, gpu_gap, gpu_inter, present_sync_ms,
        swap_acq_ms, swap_acq_pending_acq_ms, swap_acq_khr_ms, swap_acq_fence_ms,
        swap_acq_pending_img_ms, swap_acq_max_ms, swap_pres_ms,
        cat[0], sub[BbStats::GpuSub_Shadow_CascadeAtlas], sub[BbStats::GpuSub_Shadow_VsmAndPcf],
        cat[1], sub[BbStats::GpuSub_GBuf_WorldAndChr], sub[BbStats::GpuSub_GBuf_FoliageAndCloth],
        cat[2], sub[BbStats::GpuSub_Ssao_GenReproj], sub[BbStats::GpuSub_Ssao_BilateralBlur],
        cat[3], sub[BbStats::GpuSub_Def_DirectLocalPbr], sub[BbStats::GpuSub_Def_SkyFogShafts], sub[BbStats::GpuSub_Def_Ssgi], sub[BbStats::GpuSub_Def_VolFog],
        cat[4], sub[BbStats::GpuSub_Ssr_Raymarch], sub[BbStats::GpuSub_Ssr_HiZAndMips],
        cat[5], sub[BbStats::GpuSub_Fwd_HairClothAlpha], sub[BbStats::GpuSub_Fwd_SoftParticles],
        cat[6], sub[BbStats::GpuSub_Comp_ParticlesCs], sub[BbStats::GpuSub_Comp_CopiesAndHle],
        BbSettings::NativePostFxActive() ? "8.NativePostFX" : "8.Yebis2",
        cat[7], sub[BbStats::GpuSub_Post_DoF], sub[BbStats::GpuSub_Post_MotionBlur],
        sub[BbStats::GpuSub_Post_BloomGlare], sub[BbStats::GpuSub_Post_TonemapLut],
        cat[8], sub[BbStats::GpuSub_Aa_Upscaler],
        cat[9], sub[BbStats::GpuSub_Ui_ScaleformHud], sub[BbStats::GpuSub_Ui_RcasPresent],
        h.proc_cpu_pct, h.sys_cpu_pct, h.cpu_clock_mhz, h.cpu_temp_c,
        h.has_sys_ram ? h.ram_proc_gb : 0.0f, h.has_sys_ram ? h.ram_sys_used_gb : 0.0f,
        h.has_sys_ram ? h.ram_sys_total_gb : 0.0f,
        gpu_busy_pct, h.gpu_drv_util_pct, h.gpu_power_w, h.gpu_clock_mhz, h.gpu_temp_c,
        h.vram_proc_gb > 0.01f ? h.vram_proc_gb : h.vram_used_gb, h.vram_used_gb, h.vram_total_gb);

    // 1-line slice: [ShadowMDI] (120f deltas)
    {
        const auto& sa = a.shadow_mdi;
        const auto& sb = b.shadow_mdi;
        const std::uint64_t d_bat = d64(sb.pass.batches_culled, sa.pass.batches_culled);
        const std::uint64_t d_vws = d64(sb.pass.views_culled, sa.pass.views_culled);
        const std::uint64_t d_fac = d64(sb.pass.faces_drawn, sa.pass.faces_drawn);
        const std::uint64_t d_pcss = d64(sb.pass.pcss_faces, sa.pass.pcss_faces);
        const std::uint64_t d_vsm = d64(sb.pass.vsm_faces, sa.pass.vsm_faces);
        const std::uint64_t d_csm = d64(sb.pass.csm_cascades, sa.pass.csm_cascades);
        const std::uint64_t d_u32 = d64(sb.pass.u32_faces_drawn, sa.pass.u32_faces_drawn);
        const std::uint64_t d_lv = d64(sb.rb.local_views_sum, sa.rb.local_views_sum);
        const std::uint64_t d_ld = d64(sb.rb.local_draws_sum, sa.rb.local_draws_sum);
        const std::uint64_t d_li = d64(sb.rb.local_indices_sum, sa.rb.local_indices_sum);
        const std::uint64_t d_cv = d64(sb.rb.csm_views_sum, sa.rb.csm_views_sum);
        const std::uint64_t d_cd = d64(sb.rb.csm_draws_sum, sa.rb.csm_draws_sum);
        const std::uint64_t d_ci = d64(sb.rb.csm_indices_sum, sa.rb.csm_indices_sum);
        const double vpb = d_bat > 0u ? double(d_vws) / double(d_bat) : 0.0;
        const double avg_loc = d_lv > 0u ? double(d_ld) / double(d_lv) : 0.0;
        const double avg_loc_ki = d_lv > 0u ? double(d_li) / (1000.0 * double(d_lv)) : 0.0;
        const double avg_csm = d_cv > 0u ? double(d_cd) / double(d_cv) : 0.0;
        const double avg_csm_ki = d_cv > 0u ? double(d_ci) / (1000.0 * double(d_cv)) : 0.0;
        AppendLogFmt(
            out,
            "[ShadowMDI] batches=%llu (views/b=%.1f) faces=%llu (pcss=%llu vsm=%llu csm=%llu u32=%llu) "
            "avg_local=%.1fd (%.1fkIdx) avg_csm=%.1fd (%.1fkIdx) full_hits=%llu static_hits=%llu "
            "ovf=%llu ring_waits=%llu tgt_miss=%llu pipes=%u\n",
            static_cast<unsigned long long>(d_bat), vpb,
            static_cast<unsigned long long>(d_fac), static_cast<unsigned long long>(d_pcss),
            static_cast<unsigned long long>(d_vsm), static_cast<unsigned long long>(d_csm),
            static_cast<unsigned long long>(d_u32), avg_loc, avg_loc_ki, avg_csm, avg_csm_ki,
            static_cast<unsigned long long>(d64(sb.local_load_full_ok, sa.local_load_full_ok)),
            static_cast<unsigned long long>(d64(sb.local_load_static_ok, sa.local_load_static_ok)),
            static_cast<unsigned long long>(d64(sb.rb.bucket_overflows, sa.rb.bucket_overflows)),
            static_cast<unsigned long long>(d64(sb.rb.cull_ring_waits, sa.rb.cull_ring_waits)),
            static_cast<unsigned long long>(d64(sb.pass.target_misses, sa.pass.target_misses)),
            sb.pipelines);
    }

    // 1-line slice: [GbufMDI] (120f deltas)
    {
        const auto& ga = a.gbuf_mdi;
        const auto& gb = b.gbuf_mdi;
        const std::uint64_t d_fc = d64(gb.pass.frames_culled, ga.pass.frames_culled);
        const std::uint64_t d_fr = d64(gb.pass.frames_rendered, ga.pass.frames_rendered);
        const std::uint64_t d_rb = d64(gb.rb.frames_readback, ga.rb.frames_readback);
        const double f_rb = d_rb > 0u ? double(d_rb) : 1.0;
        const double f_tot = double(df);
        std::uint64_t tot_d = 0, tot_i = 0, d_1l = 0, d_near = 0, d_2la = 0, d_2lf = 0, d_cut = 0;
        for (std::size_t k = 0; k < Vulkan::kNumGbufMdiBuckets; ++k) {
            const std::uint64_t dk = d64(gb.rb.bucket_draws_sum[k], ga.rb.bucket_draws_sum[k]);
            const std::uint64_t ik = d64(gb.rb.bucket_indices_sum[k], ga.rb.bucket_indices_sum[k]);
            tot_d += dk;
            tot_i += ik;
            if (Vulkan::IsGbufMdiBucketNear(static_cast<std::uint32_t>(k))) {
                d_near += dk;
            }
            switch (Vulkan::ClassifyGbufMdiBucketPso(static_cast<std::uint32_t>(k))) {
            case 1u: d_1l += dk; break;
            case 2u: d_2la += dk; break;
            case 3u: d_2lf += dk; break;
            default: d_cut += dk; break;
            }
        }
        const std::uint64_t d_sk1 = d64(gb.skip.cpu1_skipped, ga.skip.cpu1_skipped);
        const std::uint64_t d_skr = d64(gb.skip.rt_skipped, ga.skip.rt_skipped);
        const double rend_d_pf =
            (d_fr > 0u && d_rb > 0u) ? double(d_1l + d_2la + d_2lf + d_cut) / f_rb : 0.0;
        const std::uint64_t d_hf = d64(gb.rb.hiz_frames_readback, ga.rb.hiz_frames_readback);
        const std::uint64_t d_hp1 = d64(gb.rb.p1_draws_sum, ga.rb.p1_draws_sum);
        const std::uint64_t d_hp2 = d64(gb.rb.p2_draws_sum, ga.rb.p2_draws_sum);
        const std::uint64_t d_hocc =
            d64(gb.rb.p1_occluded_draws_sum, ga.rb.p1_occluded_draws_sum);
        const std::uint64_t d_hresc =
            d64(gb.rb.p2_rescued_draws_sum, ga.rb.p2_rescued_draws_sum);
        const std::uint64_t d_hocc_i =
            d64(gb.rb.p1_occluded_indices_sum, ga.rb.p1_occluded_indices_sum);
        const std::uint64_t d_hresc_i =
            d64(gb.rb.p2_rescued_indices_sum, ga.rb.p2_rescued_indices_sum);
        const std::uint64_t h_occ_net = (d_hocc > d_hresc) ? (d_hocc - d_hresc) : 0u;
        const std::uint64_t h_idx_net = (d_hocc_i > d_hresc_i) ? (d_hocc_i - d_hresc_i) : 0u;
        const std::uint64_t h_tot_d = d_hp1 + d_hp2 + h_occ_net;
        const double f_hf = d_hf > 0u ? double(d_hf) : 1.0;
        const double h_p1_f = d_hf > 0u ? double(d_hp1) / f_hf : 0.0;
        const double h_p2_f = d_hf > 0u ? double(d_hp2) / f_hf : 0.0;
        const double h_occ_f = d_hf > 0u ? double(h_occ_net) / f_hf : 0.0;
        const double h_occ_pct =
            h_tot_d > 0u ? (100.0 * double(h_occ_net) / double(h_tot_d)) : 0.0;
        const double h_saved_ki = d_hf > 0u ? double(h_idx_net) / (f_hf * 1000.0) : 0.0;
        const std::uint64_t d_lod0 = d64(gb.rb.lod_draws_sum[0], ga.rb.lod_draws_sum[0]);
        const std::uint64_t d_lod1 = d64(gb.rb.lod_draws_sum[1], ga.rb.lod_draws_sum[1]);
        const std::uint64_t d_lod2 = d64(gb.rb.lod_draws_sum[2], ga.rb.lod_draws_sum[2]);
        const std::uint64_t d_dcull = d64(gb.rb.dist_culled_draws_sum, ga.rb.dist_culled_draws_sum);
        AppendLogFmt(
            out,
            "[GbufMDI] frames=%llu (rend=%llu rb=%llu) tgt_ok=%llu tgt_miss=%llu fetch_miss=%llu "
            "trig_st_bad=%llu | culled/f=%.1fd (%.1fkIdx) rend/f=%.1fd skip_cpu1/f=%.1f "
            "skip_rt/f=%.1f (skip_tot=%.1f) [1L=%.1f(near=%.1f) 2LAlb=%.1f 2LFull=%.1f Cutout=%.1f] | "
            "hiz(on=%u p1=%.1fd p2=%.1fd occ=%.1fd/%.1f%% saved=%.1fkIdx) | "
            "lod(on=%u 0=%.1f 1=%.1f 2=%.1f dist_cull=%.1f) | "
            "lset(res=%u ex=%u k0=%u miss=%u ucnt=%u) | ph_resync=%llu dup_ev=%llu ovf=%llu ring_waits=%llu\n",
            static_cast<unsigned long long>(d_fc), static_cast<unsigned long long>(d_fr),
            static_cast<unsigned long long>(d_rb),
            static_cast<unsigned long long>(d64(gb.pass.target_ok, ga.pass.target_ok)),
            static_cast<unsigned long long>(d64(gb.pass.target_misses, ga.pass.target_misses)),
            static_cast<unsigned long long>(
                d64(gb.pass.frame_fetch_misses, ga.pass.frame_fetch_misses)),
            static_cast<unsigned long long>(d64(gb.pass.trig_st_bad, ga.pass.trig_st_bad)),
            d_rb > 0u ? double(tot_d) / f_rb : 0.0,
            d_rb > 0u ? double(tot_i) / (f_rb * 1000.0) : 0.0,
            rend_d_pf, double(d_sk1) / f_tot, double(d_skr) / f_tot,
            double(d_sk1 + d_skr) / f_tot,
            d_rb > 0u ? double(d_1l) / f_rb : 0.0, d_rb > 0u ? double(d_near) / f_rb : 0.0,
            d_rb > 0u ? double(d_2la) / f_rb : 0.0, d_rb > 0u ? double(d_2lf) / f_rb : 0.0,
            d_rb > 0u ? double(d_cut) / f_rb : 0.0,
            gb.pass.last_hiz_active ? 1u : 0u, h_p1_f, h_p2_f, h_occ_f, h_occ_pct, h_saved_ki,
            gb.pass.last_gpu_lod_active ? 1u : 0u,
            d_rb > 0u ? double(d_lod0) / f_rb : 0.0,
            d_rb > 0u ? double(d_lod1) / f_rb : 0.0,
            d_rb > 0u ? double(d_lod2) / f_rb : 0.0,
            d_rb > 0u ? double(d_dcull) / f_rb : 0.0,
            gb.lset.resolved, gb.lset.fb_exact, gb.lset.fb_k0, gb.lset.miss, gb.lset.unique_cnt,
            static_cast<unsigned long long>(
                d64(gb.skip.placeholder_resynced, ga.skip.placeholder_resynced)),
            static_cast<unsigned long long>(d64(gb.dup_entities_evicted, ga.dup_entities_evicted)),
            static_cast<unsigned long long>(d64(gb.rb.bucket_overflows, ga.rb.bucket_overflows)),
            static_cast<unsigned long long>(d64(gb.rb.cull_ring_waits, ga.rb.cull_ring_waits)));
    }

    // 1-line slice: [Bindless] (live gauges + 120f deltas)
    {
        const auto& ba = a.bindless.stats;
        const auto& bb = b.bindless.stats;
        const double tex_pct =
            bb.mat_tex_total > 0u
                ? (100.0 * double(bb.mat_tex_resolved) / double(bb.mat_tex_total))
                : 0.0;
        AppendLogFmt(
            out,
            "[Bindless] tex=%u/%u (q=%llu recl=+%llu) | samp=%u/%u | mat=%u/%u (recl=+%llu) | "
            "mat_tex=%llu/%llu (%.1f%% pend=%llu matz=+%llu ret_hits=+%llu) | "
            "gbuf_static=%llu/%llu (%.1f%% | map=%.1f%%)\n",
            bb.tex_live, bb.tex_cap, static_cast<unsigned long long>(bb.tex_quarantined),
            static_cast<unsigned long long>(d64(bb.tex_reclaimed, ba.tex_reclaimed)),
            bb.sampler_live, bb.sampler_cap, bb.material_live, bb.material_cap,
            static_cast<unsigned long long>(d64(bb.material_reclaimed, ba.material_reclaimed)),
            static_cast<unsigned long long>(bb.mat_tex_resolved),
            static_cast<unsigned long long>(bb.mat_tex_total), tex_pct,
            static_cast<unsigned long long>(bb.mat_tex_pending),
            static_cast<unsigned long long>(d64(bb.mat_tex_materialized, ba.mat_tex_materialized)),
            static_cast<unsigned long long>(
                d64(bb.retired_range_sub_hits, ba.retired_range_sub_hits)),
            static_cast<unsigned long long>(bb.gbuf_audit.CoveredSubmeshes()),
            static_cast<unsigned long long>(bb.gbuf_audit.total_static_submeshes),
            bb.gbuf_audit.CoveragePercent(), bb.gbuf_audit.MapStaticCoveragePercent());
    }

    // 1-line slice: [StaticMeshReg] (live gauges + 120f deltas)
    {
        const auto& ra = a.static_reg.stats;
        const auto& rb = b.static_reg.stats;
        const double tot_e = double(std::max<std::uint64_t>(1ULL, rb.entities_registered));
        AppendLogFmt(
            out,
            "[StaticMeshReg] ents=%llu (Pure=%.1f%% Mixed=%.1f%% FB=%.1f%% ready=%llu) | "
            "meshes=%llu (dedup=%llu) insts=%llu dg=%llu | megaIB u16=%.2f/%.0f MiB u32=%.2f/%.0f MiB | "
            "rt_mixed_skip=+%llu wb_def=+%llu unavail=+%llu retire(m=+%llu i=+%llu dup=+%llu)\n",
            static_cast<unsigned long long>(rb.entities_registered),
            100.0 * double(rb.entities_pure_opaque) / tot_e,
            100.0 * double(rb.entities_mixed_mdi) / tot_e,
            100.0 * double(rb.entities_fallback) / tot_e,
            static_cast<unsigned long long>(rb.entities_ready),
            static_cast<unsigned long long>(rb.meshes_live),
            static_cast<unsigned long long>(rb.meshes_dedup_hits),
            static_cast<unsigned long long>(rb.instances_live),
            static_cast<unsigned long long>(rb.draw_groups_interned),
            double(rb.mega_ib_u16_used_bytes) / (1024.0 * 1024.0),
            double(rb.mega_ib_u16_cap_bytes) / (1024.0 * 1024.0),
            double(rb.mega_ib_u32_used_bytes) / (1024.0 * 1024.0),
            double(rb.mega_ib_u32_cap_bytes) / (1024.0 * 1024.0),
            static_cast<unsigned long long>(
                d64(rb.rt_mixed_submeshes_skipped, ra.rt_mixed_submeshes_skipped)),
            static_cast<unsigned long long>(
                d64(rb.pending_writeback_defers, ra.pending_writeback_defers)),
            static_cast<unsigned long long>(
                d64(rb.unavailable_buf_drops, ra.unavailable_buf_drops)),
            static_cast<unsigned long long>(d64(rb.retired_meshes, ra.retired_meshes)),
            static_cast<unsigned long long>(d64(rb.retired_instances, ra.retired_instances)),
            static_cast<unsigned long long>(d64(rb.dup_entities_evicted, ra.dup_entities_evicted)));
    }

    // 1-line slice: [ClusteredLights] (120f deltas)
    {
        const auto& ca = a.clustered_lights.stats;
        const auto& cb = b.clustered_lights.stats;
        const std::uint64_t d_fc = d64(cb.frames_culled, ca.frames_culled);
        const std::uint64_t d_fs = d64(cb.frames_shaded, ca.frames_shaded);
        const std::uint64_t d_rb = d64(cb.readbacks_completed, ca.readbacks_completed);
        const double f_c = d_fc > 0u ? double(d_fc) : 1.0;
        const double f_rb = d_rb > 0u ? double(d_rb) : 1.0;
        const double lights_pf = d_fc > 0u ? double(d64(cb.lights_total_sum, ca.lights_total_sum)) / f_c : 0.0;
        const double unsh_pf = d_fc > 0u ? double(d64(cb.unsh_lights_sum, ca.unsh_lights_sum)) / f_c : 0.0;
        const std::uint64_t d_ne = d64(cb.rb_non_empty_sum, ca.rb_non_empty_sum);
        const std::uint64_t d_idx = d64(cb.rb_indices_sum, ca.rb_indices_sum);
        const double avg_ne = d_rb > 0u ? double(d_ne) / f_rb : double(cb.last_non_empty_clusters);
        const double avg_per_ne = d_ne > 0u ? double(d_idx) / double(d_ne)
                                            : (cb.last_non_empty_clusters > 0u
                                                   ? double(cb.last_indices_written) /
                                                         double(cb.last_non_empty_clusters)
                                                   : 0.0);
        const double skip_pf = double(d64(cb.skipped_legacy_draws, ca.skipped_legacy_draws)) / double(df);
        const std::uint64_t d_c1 = d64(cb.cpu1_compacted_frames, ca.cpu1_compacted_frames);
        AppendLogFmt(
            out,
            "[ClusteredLights] mode=%s | cull/shade=%llu/%llu cpu1Cmp=%llu | "
            "lights/f=%.1f (unsh=%.1f) | grid(nonEmpty=%.1f/%u avgPerNE=%.2f peakMax=%u ovf=+%llu) | "
            "skip_legacy/f=%.2f | seq_sync=%llu/%llu(fb=%llu) drop=+%llu ring_waits=+%llu snap_miss=+%llu\n",
            cl_str, static_cast<unsigned long long>(d_fc), static_cast<unsigned long long>(d_fs),
            static_cast<unsigned long long>(d_c1), lights_pf, unsh_pf, avg_ne,
            Vulkan::kTotalClusters, avg_per_ne, cb.peak_lights_per_cluster,
            static_cast<unsigned long long>(d64(cb.total_overflow_events, ca.total_overflow_events)),
            skip_pf,
            static_cast<unsigned long long>(d64(cb.seq_sync_hits, ca.seq_sync_hits)),
            static_cast<unsigned long long>(d64(cb.seq_sync_misses, ca.seq_sync_misses)),
            static_cast<unsigned long long>(d64(cb.seq_fallback_latest, ca.seq_fallback_latest)),
            static_cast<unsigned long long>(d64(cb.snap_overwrites, ca.snap_overwrites)),
            static_cast<unsigned long long>(d64(cb.ring_waits, ca.ring_waits)),
            static_cast<unsigned long long>(d64(cb.snap_misses, ca.snap_misses)));
    }

    // 1-line slice: [GpuSkinning] (120f deltas)
    {
        const auto& sa = a.gpu_skinning;
        const auto& sb = b.gpu_skinning;
        const std::uint64_t d_fd = d64(sb.frames_dispatched, sa.frames_dispatched);
        const std::uint64_t d_tot = d64(sb.total_submeshes, sa.total_submeshes);
        const std::uint64_t d_cov = d64(sb.covered_submeshes, sa.covered_submeshes);
        const std::uint64_t d_pv = d64(sb.prev_valid_submeshes, sa.prev_valid_submeshes);
        const double cov_pct = d_tot > 0u ? (100.0 * double(d_cov) / double(d_tot)) : 0.0;
        const double pv_pct = d_cov > 0u ? (100.0 * double(d_pv) / double(d_cov)) : 0.0;
        const double f_d = d_fd > 0u ? double(d_fd) : 1.0;
        const double verts_pf =
            d_fd > 0u ? double(d64(sb.total_verts_skinned, sa.total_verts_skinned)) / f_d : 0.0;
        const double bones_pf =
            d_fd > 0u ? double(d64(sb.total_bones_uploaded, sa.total_bones_uploaded)) / f_d : 0.0;
        const std::uint64_t d_seq_miss = d64(sb.seq_miss, sa.seq_miss);
        AppendLogFmt(
            out,
            "[GpuSkinning] mode=%s gbuf=%s vel=%s | frames=%llu cov=%llu/%llu (%.1f%%) prev_valid=%.1f%% | "
            "verts/f=%.0f bones/f=%.0f (1s=%llu 2s=%llu u16b=%llu) | "
            "sh_mdi(draws=%llu cut=%llu rec=%llu skip_cpu1=%llu views=%llu) | "
            "sh_drop(ib=%llu vtx=%llu unexec_v=%llu unexec_d=%llu seq=%llu) | "
            "gb_mdi(draws=%llu rec=%llu skip_cpu1=%llu rt7=%llu) | "
            "gb_drop(ib=%llu vtx=%llu pipe=%llu unexec=%llu seq=%llu) | "
            "vel_mdi(draws=%llu rec=%llu skip_cpu1=%llu) | "
            "vel_drop(ib=%llu vtx=%llu tgt=%llu unexec=%llu seq=%llu) | "
            "fb(xpbd=%llu chr=%llu vfmt=%llu bone=%llu bud=%llu vb=%llu) | "
            "seq_sync=%llu/%llu drop=+%llu ring_waits=+%llu\n",
            skin_str, skin_gb_str, skin_vel_str, static_cast<unsigned long long>(d_fd),
            static_cast<unsigned long long>(d_cov), static_cast<unsigned long long>(d_tot),
            cov_pct, pv_pct, verts_pf, bones_pf,
            static_cast<unsigned long long>(d64(sb.single_stream_tasks, sa.single_stream_tasks)),
            static_cast<unsigned long long>(d64(sb.dual_stream_tasks, sa.dual_stream_tasks)),
            static_cast<unsigned long long>(d64(sb.u16_bone_idx_tasks, sa.u16_bone_idx_tasks)),
            static_cast<unsigned long long>(d64(sb.shadow_mdi_draws, sa.shadow_mdi_draws)),
            static_cast<unsigned long long>(
                d64(sb.shadow_mdi_cutout_draws, sa.shadow_mdi_cutout_draws)),
            static_cast<unsigned long long>(
                d64(sb.shadow_draws_recorded, sa.shadow_draws_recorded)),
            static_cast<unsigned long long>(
                d64(sb.shadow_skip_cpu1_submeshes, sa.shadow_skip_cpu1_submeshes)),
            static_cast<unsigned long long>(d64(sb.shadow_mdi_views, sa.shadow_mdi_views)),
            static_cast<unsigned long long>(d64(sb.sh_drop_ib, sa.sh_drop_ib)),
            static_cast<unsigned long long>(d64(sb.sh_drop_vtx, sa.sh_drop_vtx)),
            static_cast<unsigned long long>(
                d64(sb.sh_drop_unexec_views, sa.sh_drop_unexec_views)),
            static_cast<unsigned long long>(
                d64(sb.sh_drop_unexec_draws, sa.sh_drop_unexec_draws)),
            static_cast<unsigned long long>(d64(sb.sh_drop_seq, sa.sh_drop_seq)),
            static_cast<unsigned long long>(d64(sb.gbuf_mdi_draws, sa.gbuf_mdi_draws)),
            static_cast<unsigned long long>(
                d64(sb.gbuf_draws_recorded, sa.gbuf_draws_recorded)),
            static_cast<unsigned long long>(
                d64(sb.gbuf_skip_cpu1_submeshes, sa.gbuf_skip_cpu1_submeshes)),
            static_cast<unsigned long long>(d64(sb.gbuf_mdi_rt7_frames, sa.gbuf_mdi_rt7_frames)),
            static_cast<unsigned long long>(d64(sb.gb_drop_ib, sa.gb_drop_ib)),
            static_cast<unsigned long long>(d64(sb.gb_drop_vtx, sa.gb_drop_vtx)),
            static_cast<unsigned long long>(d64(sb.gb_drop_pipe, sa.gb_drop_pipe)),
            static_cast<unsigned long long>(d64(sb.gb_drop_unexec, sa.gb_drop_unexec)),
            static_cast<unsigned long long>(d64(sb.gb_drop_seq, sa.gb_drop_seq)),
            static_cast<unsigned long long>(d64(sb.vel_mdi_draws, sa.vel_mdi_draws)),
            static_cast<unsigned long long>(
                d64(sb.vel_draws_recorded, sa.vel_draws_recorded)),
            static_cast<unsigned long long>(
                d64(sb.vel_skip_cpu1_submeshes, sa.vel_skip_cpu1_submeshes)),
            static_cast<unsigned long long>(d64(sb.vel_drop_ib, sa.vel_drop_ib)),
            static_cast<unsigned long long>(d64(sb.vel_drop_vtx, sa.vel_drop_vtx)),
            static_cast<unsigned long long>(d64(sb.vel_drop_tgt, sa.vel_drop_tgt)),
            static_cast<unsigned long long>(d64(sb.vel_drop_unexec, sa.vel_drop_unexec)),
            static_cast<unsigned long long>(d64(sb.vel_drop_seq, sa.vel_drop_seq)),
            static_cast<unsigned long long>(d64(sb.fb_xpbd_cloth, sa.fb_xpbd_cloth)),
            static_cast<unsigned long long>(d64(sb.fb_chrmake_morph, sa.fb_chrmake_morph)),
            static_cast<unsigned long long>(d64(sb.fb_unsupported_vfmt, sa.fb_unsupported_vfmt)),
            static_cast<unsigned long long>(d64(sb.fb_no_bone_palette, sa.fb_no_bone_palette)),
            static_cast<unsigned long long>(d64(sb.fb_over_budget, sa.fb_over_budget)),
            static_cast<unsigned long long>(d64(sb.fb_unresolved_vb, sa.fb_unresolved_vb)),
            static_cast<unsigned long long>(d64(sb.seq_ok, sa.seq_ok)),
            static_cast<unsigned long long>(d_seq_miss),
            static_cast<unsigned long long>(d_seq_miss),
            static_cast<unsigned long long>(d64(sb.ring_waits, sa.ring_waits)));
    }

    {
        const auto rt = Vulkan::VkRtAccelManager::SnapshotStatsGlobal();
        const auto rt_sh = Vulkan::VkRtShadowsPass::SnapshotStatsGlobal();
        if (rt.hw_supported || rt.disabled_by_env) {
            if (rt.active || rt.TotalVramBytes() > 0u) {
                const char* omm_tag =
                    rt.omm_supported ? "ON"
                                     : (rt.omm_disabled_by_env ? "OFF(env)" : "N/A");
                AppendLogFmt(
                    out,
                    "[RTBVH] %.2f ms (St=%.2f Refit=%.2f TLAS=%.2f Dbg=%.2f) | "
                    "BLAS St=%u/%u Dyn=%u | OMM=%s(%u/%u, %.1f MiB) | "
                    "TLAS=%u (O=%u C=%u S=%u P=%u) | VRAM=%.1f MiB\n",
                    rt.TotalMs(), rt.ms_static_build, rt.ms_dynamic_refit, rt.ms_tlas_build,
                    rt.ms_debug_view, rt.static_blas_compacted, rt.static_blas_total,
                    rt.dynamic_blas_active, omm_tag, rt.static_omm_total, rt.static_cutout_total,
                    static_cast<double>(rt.vram_omm_bytes) / (1024.0 * 1024.0), rt.tlas_total,
                    rt.tlas_static_opaque, rt.tlas_static_cutout, rt.tlas_skinned,
                    rt.tlas_dynamic_prop,
                    static_cast<double>(rt.TotalVramBytes()) / (1024.0 * 1024.0));
            } else {
                AppendLogFmt(out, "[RTBVH] mode=OFF (0.00 ms | 0.0 MiB | %s)\n",
                             rt.hw_supported ? "HW_RT_READY" : "BB_HW_RT=0");
            }
            if (rt_sh.active || rt_sh.vram_bytes > 0u) {
                const char* mode_s = BbSettings::RtTierLogName(int(rt_sh.mode));
                AppendLogFmt(
                    out,
                    "[RTShadows] mode=%s | %.2f ms (Moon Tr/Tp/AT=%.2f/%.2f/%.2f [bar %.2f, at0/1/2=%.2f/%.2f/%.2f] | "
                    "Local Tr/Tp/AT=%.2f/%.2f/%.2f [bar %.2f, at0/1/2=%.2f/%.2f/%.2f]) | "
                    "LocLights=%u (CubesBypassed=%u) | VRAM=%.1f MiB\n",
                    mode_s, rt_sh.TotalMs(), rt_sh.ms_moon_trace, rt_sh.ms_moon_temporal,
                    rt_sh.MoonAtrousMs(), rt_sh.ms_moon_prebar, rt_sh.ms_moon_at0,
                    rt_sh.ms_moon_at1, rt_sh.ms_moon_at2, rt_sh.ms_local_trace,
                    rt_sh.ms_local_temporal, rt_sh.LocalAtrousMs(), rt_sh.ms_local_prebar,
                    rt_sh.ms_local_at0, rt_sh.ms_local_at1, rt_sh.ms_local_at2,
                    rt_sh.rt_local_lights_frame, rt_sh.cubemaps_bypassed_frame,
                    static_cast<double>(rt_sh.vram_bytes) / (1024.0 * 1024.0));
            } else {
                AppendLogFmt(out, "[RTShadows] mode=OFF (0.00 ms | 0.0 MiB)\n");
            }
            const auto rt_rf = Vulkan::VkRtReflectionsPass::SnapshotStatsGlobal();
            if (rt_rf.active || rt_rf.vram_bytes > 0u) {
                const char* mode_s = BbSettings::RtTierLogName(int(rt_rf.mode));
                const char* path_s =
                    rt_rf.hybrid_ssr
                        ? "Hybrid"
                        : (rt_rf.mode == 1u ? "LowRT" : (rt_rf.mode == 2u ? "AdaptRT" : "FullRT"));
                AppendLogFmt(
                    out,
                    "[RTRefl] mode=%s(%s) | %.2f ms (Pre=%.2f Trace=%.2f[SSR=%.2f Op=%.2f Cu=%.2f Sh=%.2f] "
                    "Temp=%.2f AT=%.2f Comp=%.2f | cpu=%.2f) | "
                    "RT=%.1f%% (Glossy=%u SSR=%u RT=%u [Scr=%u Off=%u Sky=%u]) | VRAM=%.1f MiB\n",
                    mode_s, path_s, rt_rf.total_ms, rt_rf.pre_ms,
                    rt_rf.trace_ms, rt_rf.ssr_ms, rt_rf.trace_opaque_ms, rt_rf.trace_cutout_ms,
                    rt_rf.shade_off_ms, rt_rf.temporal_ms, rt_rf.atrous_ms, rt_rf.composite_ms,
                    rt_rf.cpu_ms, rt_rf.rt_fallback_pct, rt_rf.glossy_samples, rt_rf.ssr_hits,
                    rt_rf.rt_rays, rt_rf.rt_screen_reuse, rt_rf.rt_offscreen_hits, rt_rf.sky_misses,
                    static_cast<double>(rt_rf.vram_bytes) / (1024.0 * 1024.0));
            } else {
                AppendLogFmt(out, "[RTRefl] mode=OFF (0.00 ms | 0.0 MiB)\n");
            }
            const auto rt_gi = Vulkan::VkRtGiPass::SnapshotStatsGlobal();
            if (rt_gi.rtao_active) {
                AppendLogFmt(
                    out,
                    "[RTAO] mode=ON%s | %.2f ms (Trace=%.2f Temporal=%.2f ATrous=%.2f) | "
                    "Rays=%u | Occ=%.1f%% | SharedPoolVRAM=%.1f MiB\n",
                    rt_gi.rtao_fused ? "(Fused+GI)" : "(Standalone)", rt_gi.rtao_total_ms,
                    rt_gi.rtao_trace_ms, rt_gi.rtao_denoise_ms, rt_gi.rtao_upsample_ms,
                    rt_gi.rtao_rays, rt_gi.ao_occluded_pct,
                    static_cast<double>(rt_gi.vram_bytes) / (1024.0 * 1024.0));
            } else {
                AppendLogFmt(out, "[RTAO] mode=OFF (0.00 ms)\n");
            }
            if (rt_gi.active || (!rt_gi.rtao_active && rt_gi.vram_bytes > 0u)) {
                const char* mode_s = BbSettings::RtTierLogName(int(rt_gi.mode));
                AppendLogFmt(
                    out,
                    "[RTGI] mode=%s%s | %.2f ms (Pre=%.2f Trace=%.2f Temp=%.2f AT=%.2f Comp=%.2f | cpu=%.2f) | "
                    "PrimaryRays=%u [Scr=%u Off=%u Sky=%u] | VRAM=%.1f MiB\n",
                    mode_s, rt_gi.rtao_fused ? "(Fused)" : "", rt_gi.total_ms, rt_gi.pre_ms,
                    rt_gi.trace_ms, rt_gi.temporal_ms, rt_gi.atrous_ms, rt_gi.composite_ms,
                    rt_gi.cpu_ms, rt_gi.traced_rays, rt_gi.screen_hits, rt_gi.offscreen_hits,
                    rt_gi.sky_misses, static_cast<double>(rt_gi.vram_bytes) / (1024.0 * 1024.0));
            } else {
                AppendLogFmt(out, "[RTGI] mode=OFF (0.00 ms | %.1f MiB)\n",
                             rt_gi.rtao_active
                                 ? (static_cast<double>(rt_gi.vram_bytes) / (1024.0 * 1024.0))
                                 : 0.0);
            }
            const auto rt_em = Vulkan::VkRtEmissivePool::SnapshotStatsGlobal();
            if (rt_em.active || rt_em.vram_bytes > 0u) {
                AppendLogFmt(
                    out,
                    "[RTEmissive] %.2f ms (Ext=%.2f CDF=%.2f) | Lights=%u "
                    "(Mesh=%u Jobs=%u Fire=%u VFX=%u Torch=%u BTL=%u Ovf=%u) | Flux=%.1f (Mesh=%.1f Fire=%.1f) | "
                    "VRAM=%.1f MiB\n",
                    rt_em.TotalMs(), rt_em.ms_extract, rt_em.ms_cdf, rt_em.total_lights,
                    rt_em.mesh_tris, rt_em.mesh_jobs, rt_em.fire_emitters, rt_em.vfx_emitters,
                    rt_em.torch_emitters, rt_em.btl_lights, rt_em.overflow_count, rt_em.total_flux,
                    rt_em.mesh_flux, rt_em.fire_flux,
                    static_cast<double>(rt_em.vram_bytes) / (1024.0 * 1024.0));
            }
            const auto rt_rdi = Vulkan::VkRtRestirDiPass::SnapshotStatsGlobal();
            if (rt_rdi.active || rt_rdi.vram_bytes > 0u) {
                AppendLogFmt(
                    out,
                    "[RtRestirDi] mode=%s %.2f ms (In=%.2f Sp=%.2f Tp=%.2f AT=%.2f Cp=%.2f) | "
                    "Rays=%u (Vis=%.0f%% Cfm=%u Em=%u BTL=%u) | VRAM=%.1f MiB\n",
                    (rt_rdi.mode >= 2u) ? "Full+Emissive" : "Emissive", rt_rdi.TotalMs(),
                    rt_rdi.ms_initial, rt_rdi.ms_spatial, rt_rdi.ms_temporal, rt_rdi.ms_atrous,
                    rt_rdi.ms_composite, rt_rdi.traced_rays, rt_rdi.VisiblePct(),
                    rt_rdi.spatial_confirm_rays, rt_rdi.emissive_wins, rt_rdi.btl_wins,
                    static_cast<double>(rt_rdi.vram_bytes) / (1024.0 * 1024.0));
            }
            const auto rt_hg = Vulkan::VkRtRadianceHashGrid::SnapshotStatsGlobal();
            if (rt_hg.active || rt_hg.vram_bytes > 0u) {
                AppendLogFmt(
                    out,
                    "[RTHashGrid] %.2f ms (Inj=%.2f Res=%.2f) | Cells=%u/%u (%.1f%% Upd=%u "
                    "Evict=%u Drop=%u) | VRAM=%.1f MiB\n",
                    rt_hg.TotalMs(), rt_hg.ms_inject, rt_hg.ms_resolve, rt_hg.active_cells,
                    rt_hg.capacity, rt_hg.OccupancyPct(), rt_hg.updated_cells, rt_hg.evicted_cells,
                    rt_hg.dropped_collisions,
                    static_cast<double>(rt_hg.vram_bytes) / (1024.0 * 1024.0));
            }
            const auto rt_pt = Vulkan::VkPathTracerPass::SnapshotStatsGlobal();
            if (rt_pt.active || rt_pt.vram_bytes > 0u) {
                const char* pt_tag = (rt_pt.mode >= 3u) ? "High"
                                                        : (rt_pt.mode == 2u ? "Medium"
                                                                            : (rt_pt.mode == 1u ? "Low" : "Off"));
                AppendLogFmt(
                    out,
                    "[RTPathTracing] mode=%s %.2f ms (Tr=%.2f RTp=%.2f RSp=%.2f DTp=%.2f AT=%.2f "
                    "Cp=%.2f) | Diff=%u Spec=%u HashGeo=%.0f%% (All=%.0f%% Sky=%.0f%% Wr=%u Cfm=%u "
                    "Sh2=%u) | VRAM=%.1f MiB\n",
                    pt_tag, rt_pt.TotalMs(), rt_pt.ms_trace, rt_pt.ms_restir_temp,
                    rt_pt.ms_restir_spat, rt_pt.ms_denoise_temp, rt_pt.ms_denoise_atrous,
                    rt_pt.ms_composite, rt_pt.diff_rays, rt_pt.spec_rays, rt_pt.HashGeoHitPct(),
                    rt_pt.HashHitPct(), rt_pt.SkyMissPct(), rt_pt.hash_writes,
                    rt_pt.spatial_confirm_rays, rt_pt.bounce_shadow_rays,
                    static_cast<double>(rt_pt.vram_bytes) / (1024.0 * 1024.0));
                if (BbSettings::HasCustomRtPathTracerCalibration()) {
                    const int m = static_cast<int>(rt_pt.mode);
                    AppendLogFmt(
                        out,
                        "[PT-Tune] Bounce=%.0f%% Spec=%.0f%% Sky=%.2f HashMB=%.0f%% Floor=%.3f "
                        "GlossMin=%.2f FF=(%.1f/%.1f) AT=%d Sh2=%d\n",
                        BbSettings::EffectiveRtPathTracerIntensity() * 100.0f,
                        BbSettings::EffectiveRtPtSpecIntensity() * 100.0f,
                        BbSettings::EffectiveRtPtSkyScale(),
                        BbSettings::EffectiveRtPtMultiBounceGain(m) * 100.0f,
                        BbSettings::EffectiveRtPtDarkFloor(),
                        BbSettings::EffectiveRtPtSpecGlossMin(m),
                        BbSettings::EffectiveRtPtFireflyDiff(),
                        BbSettings::EffectiveRtPtFireflySpec(),
                        BbSettings::EffectiveRtPtAtrousOverride(),
                        BbSettings::EffectiveRtPtSh2Mode());
                }
            }
        }
    }

    AppendLogFmt(out, "=== [AB-SNAPSHOT #%u END] ===\n", snap_id);
    return out;
}

} // namespace

void StartAbTelemetrySnapshot() noexcept {
    {
        std::scoped_lock lk{g_ab_bench.mtx};
        g_ab_bench.state = AbTelemetryBench::State::Warmup;
        g_ab_bench.warmup_done = 0u;
        g_ab_bench.capture_done = 0u;
        g_ab_bench.last_seen_frame = BbStats::frame_number.load(std::memory_order_relaxed);
        g_ab_bench.ms_sum = 0.0;
        g_ab_bench.ms_sq_sum = 0.0;
        g_ab_bench.ms_count = 0u;
        g_ab_bench.active.store(true, std::memory_order_release);
        BbSettings::Get().dbg_ab_snapshot_active.store(true, std::memory_order_relaxed);
    }
    AsyncTelemetryWorker::Get().WakeForSensors();
}

bool IsAbTelemetrySnapshotActive() noexcept {
    return g_ab_bench.active.load(std::memory_order_relaxed);
}

void GetAbTelemetrySnapshotUiState(int& out_state, std::uint32_t& out_progress,
                                   std::uint32_t& out_target, std::uint32_t& out_last_id,
                                   bool& out_has_text) noexcept {
    std::scoped_lock lk{g_ab_bench.mtx};
    out_state = static_cast<int>(g_ab_bench.state);
    if (g_ab_bench.state == AbTelemetryBench::State::Warmup) {
        out_progress = g_ab_bench.warmup_done;
        out_target = AbTelemetryBench::kWarmupFrames;
    } else if (g_ab_bench.state == AbTelemetryBench::State::Capturing) {
        out_progress = g_ab_bench.capture_done;
        out_target = AbTelemetryBench::kCaptureFrames;
    } else {
        out_progress = 0u;
        out_target = AbTelemetryBench::kCaptureFrames;
    }
    out_last_id = g_ab_bench.snapshot_seq;
    out_has_text = !g_ab_bench.last_text.empty();
}

std::string GetLastAbTelemetrySnapshotPath() {
    std::scoped_lock lk{g_ab_bench.mtx};
    return g_ab_bench.session_file_path;
}

std::string CopyLastAbTelemetrySnapshot() {
    std::scoped_lock lk{g_ab_bench.mtx};
    return g_ab_bench.last_text;
}

void AbSnapshotNotePresent(float ms) noexcept {
    if (!g_ab_bench.active.load(std::memory_order_relaxed)) {
        return;
    }
    if (ms <= 0.0f || ms >= 1000.0f) {
        return;
    }
    std::scoped_lock lk{g_ab_bench.mtx};
    if (g_ab_bench.state != AbTelemetryBench::State::Capturing) {
        return;
    }
    g_ab_bench.ms_sum += double(ms);
    g_ab_bench.ms_sq_sum += double(ms) * double(ms);
    if (g_ab_bench.ms_count < g_ab_bench.ms_samples.size()) {
        g_ab_bench.ms_samples[g_ab_bench.ms_count] = ms;
    }
    ++g_ab_bench.ms_count;
}

void TickAbTelemetrySnapshot(HudBreakdown& h) {
    if (!g_ab_bench.active.load(std::memory_order_acquire)) {
        return;
    }
    const std::uint64_t cur_frame = BbStats::frame_number.load(std::memory_order_relaxed);
    std::string completed_report;
    std::string file_path;
    std::string file_payload;
    {
        std::scoped_lock lk{g_ab_bench.mtx};
        if (g_ab_bench.state != AbTelemetryBench::State::Warmup &&
            g_ab_bench.state != AbTelemetryBench::State::Capturing) {
            g_ab_bench.active.store(false, std::memory_order_release);
            BbSettings::Get().dbg_ab_snapshot_active.store(false, std::memory_order_relaxed);
            return;
        }
        const std::uint32_t df32 =
            static_cast<std::uint32_t>(cur_frame) -
            static_cast<std::uint32_t>(g_ab_bench.last_seen_frame);
        if (df32 == 0u) {
            return;
        }
        g_ab_bench.last_seen_frame = cur_frame;
        if (g_ab_bench.state == AbTelemetryBench::State::Warmup) {
            g_ab_bench.warmup_done += df32;
            if (g_ab_bench.warmup_done >= AbTelemetryBench::kWarmupFrames) {
                g_ab_bench.state = AbTelemetryBench::State::Capturing;
                g_ab_bench.capture_done = 0u;
                g_ab_bench.ms_sum = 0.0;
                g_ab_bench.ms_sq_sum = 0.0;
                g_ab_bench.ms_count = 0u;
                BbStats::swapchain_acq_max_ns.store(0u, std::memory_order_relaxed);
                VideoCore::BufferCache::ResetSyncStreamWindowMax();
                g_ab_bench.start = CaptureAbRawSnapshot();
            }
            return;
        }
        g_ab_bench.capture_done += df32;
        if (g_ab_bench.capture_done < AbTelemetryBench::kCaptureFrames) {
            return;
        }
        const AbRawSnapshot end_snap = CaptureAbRawSnapshot();
        AsyncTelemetryWorker::Get().CopySensorsInto(h);
        const std::uint32_t seq = ++g_ab_bench.snapshot_seq;
        const std::uint32_t sample_cnt =
            std::min<std::uint32_t>(g_ab_bench.ms_count,
                                    static_cast<std::uint32_t>(g_ab_bench.ms_samples.size()));
        completed_report = FormatAbSnapshotReport(seq, g_ab_bench.start, end_snap,
                                                  g_ab_bench.ms_sum, g_ab_bench.ms_sq_sum,
                                                  g_ab_bench.ms_samples.data(), sample_cnt, h);
        const bool need_file_header = g_ab_bench.session_file_path.empty();
        if (need_file_header) {
            g_ab_bench.session_file_path = CreateAbSnapshotSessionFilePath();
        }
        file_path = g_ab_bench.session_file_path;
        if (need_file_header) {
            const std::string cpu_brand = BbSysInfo::CpuBrandString();
            const std::string settings_line = BbSysInfo::FormatActiveSettingsLine();
            AppendLogFmt(
                file_payload,
                "================================================================================\n"
                "Bloodborne PC Vulkan — Manual A/B Telemetry Snapshots (120f Zero-Overhead)\n"
                "Created: %s | CPU: %s\n"
                "%s\n"
                "================================================================================\n",
                FormatAbTimestamp(true).c_str(),
                cpu_brand.empty() ? "Unknown CPU" : cpu_brand.c_str(), settings_line.c_str());
        }
        file_payload += completed_report;
        g_ab_bench.last_text = completed_report;
        g_ab_bench.state = AbTelemetryBench::State::Done;
        g_ab_bench.active.store(false, std::memory_order_release);
        BbSettings::Get().dbg_ab_snapshot_active.store(false, std::memory_order_relaxed);
    }
    if (!completed_report.empty()) {
        if (!file_path.empty()) {
            AsyncTelemetryWorker::Get().EnqueueFileAppend(file_path, std::move(file_payload));
            AppendLogFmt(completed_report, "[AB-SNAPSHOT] Saved -> %s\n", file_path.c_str());
        }
        AsyncTelemetryWorker::Get().EnqueueThreadCpuAndFlush(false, 0, 0.0, false,
                                                             std::move(completed_report));
    }
}

static HudBreakdown g_hud{};

void FpsCounter() {
    const HudBreakdown& h = g_hud;
    const auto& s = BbSettings::Get();
    const bool xray = s.show_additional_debug.load(std::memory_order_relaxed);

    const ImGuiViewport* viewport = ImGui::GetMainViewport();
    const float sc = base_scale;
    const float pad = 12.0f * sc;

    // Push Bloodborne's gothic serif font BEFORE sizing so both F8 and F9 share the EXACT same
    // fixed horizontal width (only vertical Y grows/shrinks — zero awkward X sliding on F8<->F9!).
    ImFont* grimoire_font = BbCoopHud::GrimoireFont();
    const bool pushed_font = (grimoire_font != nullptr);
    if (pushed_font) {
        ImGui::PushFont(grimoire_font);
    }
    const float font_scale = pushed_font ? 0.65f : 0.70f;
    const float col_now_w = ImGui::CalcTextSize("99.99").x * font_scale + 6.0f * sc;
    const float col_avg_w = ImGui::CalcTextSize("99.99").x * font_scale + 6.0f * sc;
    const float col_pct_w = ImGui::CalcTextSize("Now%").x * font_scale + 6.0f * sc;
    const float col0_w = std::max(ImGui::CalcTextSize("  10b. RCAS, Overlay & Flip").x,
                                  ImGui::CalcTextSize("GPU 1. Shadows (CSM/VSM)").x) *
                             font_scale +
                         12.0f * sc;
    const float table_total_w =
        col0_w + col_now_w + col_avg_w + col_pct_w * 2.0f + 28.0f * sc;
    const float header_min_w =
        ImGui::CalcTextSize("1506x848->1440p · DLSS 4.5 M+RR+RCAS · Reflex+B 52.5ms").x *
            font_scale +
        4.0f * sc;
    const float inner_w = std::ceil(std::max(table_total_w, header_min_w));
    const float hud_w = std::min(inner_w + 28.0f * sc, viewport->WorkSize.x * 0.34f);

    ImGui::SetNextWindowPos(
        ImVec2(viewport->WorkPos.x + viewport->WorkSize.x - pad, viewport->WorkPos.y + pad),
        ImGuiCond_Always, ImVec2(1.0f, 0.0f));
    ImGui::SetNextWindowSizeConstraints(
        ImVec2(hud_w, 0.0f),
        ImVec2(hud_w, std::max(120.0f * sc, viewport->WorkSize.y - 2.0f * pad)));

    // Transparent ImGui chrome — we paint Bloodborne's native Open Grimoire dark parchment +
    // carved 9-slice GothicCard frame directly into the window draw list so it blends natively
    // with the game HUD and automatically respects BringWindowToDisplayBack when Insert opens.
    ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.0f * sc, 10.0f * sc));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4.0f * sc, 2.0f * sc));

    ImGui::Begin("##fps", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                     ImGuiWindowFlags_NoFocusOnAppearing |
                     ImGuiWindowFlags_NoBringToFrontOnFocus);
    if (menu_open.load(std::memory_order_relaxed)) {
        ImGui::BringWindowToDisplayBack(ImGui::GetCurrentWindow());
    }

    // Native Bloodborne Grimoire palette converted cleanly for both SDR & Native HDR10.
    const auto col4 = [](u8 r, u8 g, u8 b, float a = 1.0f) -> ImVec4 {
        return ImGui::ColorConvertU32ToFloat4(SwapchainCol32(r, g, b, a));
    };
    const ImVec4 c_gold    = col4(236, 212, 152, 0.98f); // Antique Bloodborne gold
    const ImVec4 c_ivory   = col4(220, 212, 194, 0.95f); // Warm parchment bone-white
    const ImVec4 c_dim     = col4(154, 146, 132, 0.88f); // Aged ash secondary ink
    const ImVec4 c_muted   = col4(114, 108, 98, 0.78f);  // Faint inactive sub-row ink
    const ImVec4 c_amber   = col4(242, 196, 108, 0.98f); // Burnished amber highlight
    const ImVec4 c_crimson = col4(236, 120, 96, 0.98f);  // Bloodborne crimson-coral hot load
    const ImVec4 c_jade    = col4(148, 214, 162, 0.96f); // Healthy / cool / FPS-cap jade
    const ImVec4 c_arcane  = col4(158, 218, 238, 0.96f); // Arcane cyan (RT BVH / PT / Refl)
    const ImVec4 c_ember   = col4(244, 186, 102, 0.96f); // Lantern ember (Emissive / ReSTIR DI)
    const ImVec4 c_silver  = col4(206, 190, 240, 0.96f); // Silver-violet (DLSS-RR)

    // Paint native Grimoire gothic parchment & carved frame behind all HUD rows.
    {
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const ImVec2 p0 = ImGui::GetWindowPos();
        const ImVec2 sz = ImGui::GetWindowSize();
        if (sz.x > 40.0f && sz.y > 40.0f) {
            const ImVec2 p1{p0.x + sz.x, p0.y + sz.y};
            const bool has_art = BbGrimoireArt::IsReady();
            BbGrimoireArt::SetMasterAlpha(1.0f);

            // Weathered antique dark parchment base (clean crisp edge — no outer shadow box)
            if (has_art && BbGrimoireArt::Has(BbGrimoireArt::Piece::ParchDark)) {
                BbGrimoireArt::DrawPiece(draw, BbGrimoireArt::Piece::ParchDark,
                                         {p0.x + 2.0f * sc, p0.y + 2.0f * sc},
                                         {p1.x - 2.0f * sc, p1.y - 2.0f * sc},
                                         0.92f, SwapchainCol32(66, 56, 44, 1.0f));
            }
            // Smoked obsidian ink wash for razor-sharp numeric contrast over bright snow/fire
            draw->AddRectFilled({p0.x + 2.0f * sc, p0.y + 2.0f * sc},
                                {p1.x - 2.0f * sc, p1.y - 2.0f * sc},
                                SwapchainCol32(10, 9, 8, has_art ? 0.68f : 0.88f), 0.0f);
            // Carved 9-slice GothicCard antique bronze frame
            if (has_art && BbGrimoireArt::Has(BbGrimoireArt::Piece::GothicCard)) {
                BbGrimoireArt::DrawNineSlice(draw, BbGrimoireArt::Piece::GothicCard, p0, p1,
                                             34.0f, 16.0f * sc, 0.94f,
                                             SwapchainCol32(238, 222, 190, 1.0f));
            } else {
                draw->AddRect(p0, p1, SwapchainCol32(186, 158, 108, 0.78f), 2.0f * sc, 0,
                              1.1f * sc);
                draw->AddRect({p0.x + 2.0f * sc, p0.y + 2.0f * sc},
                              {p1.x - 2.0f * sc, p1.y - 2.0f * sc},
                              SwapchainCol32(108, 92, 64, 0.44f), 1.0f * sc, 0, 1.0f);
            }
        }
    }

    const auto draw_gothic_rule = [&](float alpha = 0.74f) {
        ImGui::Dummy(ImVec2(0.0f, 3.0f * sc));
        ImDrawList* draw = ImGui::GetWindowDrawList();
        const ImVec2 wp = ImGui::GetWindowPos();
        const float ww = ImGui::GetWindowWidth();
        const float y = std::floor(ImGui::GetCursorScreenPos().y);
        const float x0 = wp.x + 12.0f * sc;
        const float x1 = wp.x + ww - 12.0f * sc;
        if (x1 > x0 + 24.0f) {
            if (BbGrimoireArt::IsReady() &&
                BbGrimoireArt::Has(BbGrimoireArt::Piece::TitleRuleCurl)) {
                BbGrimoireArt::SetMasterAlpha(1.0f);
                BbGrimoireArt::DrawTitleUnderline(draw, x0, x1, y, sc * 0.56f, alpha);
            } else {
                const float mid = (x0 + x1) * 0.5f;
                draw->AddLine({x0, y}, {x1, y}, SwapchainCol32(174, 148, 100, alpha * 0.72f),
                              1.0f);
                const float d = 2.2f * sc;
                draw->AddQuadFilled({mid, y - d}, {mid + d, y}, {mid, y + d}, {mid - d, y},
                                    SwapchainCol32(216, 188, 128, alpha));
            }
        }
        ImGui::Dummy(ImVec2(0.0f, 5.5f * sc));
    };

    const auto out = BbSettings::CurrentOutput();
    const int rw = s.active_render_width.load(std::memory_order_relaxed);
    const int rh = s.active_render_height.load(std::memory_order_relaxed);
    const int eff_up = BbSettings::EffectiveUpscaler();
    const int aa_mode = s.aa_mode.load(std::memory_order_relaxed);
    const int cur_p = s.dlss_preset.load(std::memory_order_relaxed);
    const bool upscaler_off =
        (s.upscaler.load(std::memory_order_relaxed) == BbSettings::UpscalerOff);
    const bool dlaa_cnn =
        (upscaler_off && aa_mode == BbSettings::AaDlaaCnn) || cur_p == 6 || cur_p == 5;
    const char* base_aa_str =
        eff_up == BbSettings::UpscalerFsr3     ? "FSR 3.1"
        : eff_up == BbSettings::UpscalerFsr4   ? "FSR 4"
        : eff_up == BbSettings::UpscalerFsr411 ? "FSR 4.1.1"
        : eff_up == BbSettings::UpscalerTaa    ? (aa_mode == BbSettings::AaSmaaT2x ? "SMAA T2x" : "TAA")
        : eff_up == BbSettings::UpscalerDlss
            ? (BbSettings::RenderPreset() == BbSettings::NativeAA
                   ? (dlaa_cnn       ? "DLAA 3"
                      : upscaler_off ? "DLAA 4 K"
                      : cur_p == 13  ? "DLAA 4.5 M"
                      : cur_p == 12  ? "DLAA 4.5 L"
                      : cur_p != 0   ? "DLAA 4 K"
                                     : "DLAA Auto")
                   : (cur_p == 13                   ? "DLSS 4.5 M"
                      : cur_p == 12                 ? "DLSS 4.5 L"
                      : (cur_p == 6 || cur_p == 5)  ? "DLSS 3"
                      : cur_p != 0                  ? "DLSS 4 K"
                                                    : "DLSS Auto"))
            : (aa_mode == BbSettings::AaSmaaT2x                ? "SMAA T2x"
               : aa_mode == BbSettings::AaSmaa                 ? "SMAA 1x"
               : s.effects[4].load(std::memory_order_relaxed)  ? "FXAA"
                                                               : "Off");
    char upscaler_str[56];
    const bool rr_on = (eff_up == BbSettings::UpscalerDlss) &&
                       BbStats::dlss_rr_active.load(std::memory_order_relaxed);
    const bool rcas_on = s.sharpen.load(std::memory_order_relaxed) &&
                         s.sharpness.load(std::memory_order_relaxed) > 0.01f;
    std::snprintf(upscaler_str, sizeof(upscaler_str), "%s%s%s", base_aa_str,
                  rr_on ? "+RR" : "", rcas_on ? "+RCAS" : "");

    // Unified font scale across F8 & F9 (computed above before sizing so X width is locked).
    ImGui::SetWindowFontScale(font_scale);

    const float now_fps = frame_ms_avg > 0.0f ? 1000.0f / frame_ms_avg : h.fps;
    const float now_ms = frame_ms_avg > 0.0f ? frame_ms_avg : h.frame_ms;
    const int fps_cap = h.fps_cap_active;
    char cap_buf[24];
    if (BbFastLoad::IsLoadingBurstActive()) {
        std::snprintf(cap_buf, sizeof(cap_buf), "Cap 500");
    } else if (fps_cap > 0) {
        if (BbFrameRate::IsBackgroundThrottled()) {
            std::snprintf(cap_buf, sizeof(cap_buf), "Cap %d(BG)", fps_cap);
        } else {
            std::snprintf(cap_buf, sizeof(cap_buf), "Cap %d", fps_cap);
        }
    } else {
        std::snprintf(cap_buf, sizeof(cap_buf), "Uncap");
    }

    // Row 1: Hero FPS / Frame Time / Jitter / Cap (warm antique gold)
    if (h.fg_active) {
        const int disp_mult = std::max(2, h.fg_mult);
        if (h.has_avg) {
            ImGui::TextColored(c_gold, "%.0f FPS (%.0fx%d · Avg %.0f) · %.2f ms · %s",
                               now_fps, h.base_fps, disp_mult, h.avg_fps, now_ms, cap_buf);
        } else {
            ImGui::TextColored(c_gold, "%.0f FPS (%.0fx%d) · %.2f ms · Jit %.2f · %s",
                               now_fps, h.base_fps, disp_mult, now_ms, h.jitter_ms, cap_buf);
        }
    } else if (h.has_avg) {
        ImGui::TextColored(c_gold, "%.0f FPS (Avg %.0f) · %.2f ms (%.2f) · %s",
                           now_fps, h.avg_fps, now_ms, h.avg_frame_ms, cap_buf);
    } else {
        ImGui::TextColored(c_gold, "%.0f FPS · %.2f ms · Jit %.2f · %s",
                           now_fps, now_ms, h.jitter_ms, cap_buf);
    }

    // Row 2: Resolution · AA/Upscaler · FG · Low Latency
    {
        char pipe_buf[128];
        int ppos = 0;
        const auto append_pipe = [&](const char* fmt, ...) {
            if (ppos < 0 || std::size_t(ppos) >= sizeof(pipe_buf)) {
                return;
            }
            va_list ap;
            va_start(ap, fmt);
            const int n = std::vsnprintf(pipe_buf + ppos, sizeof(pipe_buf) - std::size_t(ppos), fmt, ap);
            va_end(ap);
            if (n > 0) {
                ppos = std::min(ppos + n, int(sizeof(pipe_buf) - 1));
            }
        };
        if (rw == int(out.width) && rh == int(out.height)) {
            append_pipe("%dx%d", int(out.width), int(out.height));
        } else {
            append_pipe("%dx%d->%dp", rw, rh, int(out.height));
        }
        if (BbSettings::ResolutionNeedsRestart()) {
            append_pipe("*");
        }
        append_pipe(" · %s", upscaler_str);
        if (h.fg_active) {
            append_pipe(" · %s %dx", h.fg_backend == 2 ? "DLSS" : "FSR3",
                        std::max(2, h.fg_mult));
        } else if (const int fg_eff = BbSettings::EffectiveFrameGen();
                   fg_eff != BbSettings::FrameGenOff) {
            append_pipe(" · %s(idle)", BbSettings::IsDlssFrameGen(fg_eff) ? "DLSS" : "FSR3");
        }
        const int ll_b = s.low_latency_backend.load(std::memory_order_relaxed);
        const int ll_m = Vulkan::LowLatency::EffectiveMode(
            ll_b, s.low_latency.load(std::memory_order_relaxed));
        const std::uint32_t pc_us = BbStats::reflex_pc_latency_us.load(std::memory_order_relaxed);
        if (ll_b == BbSettings::LowLatencyBackendNvReflex) {
            const char* m_str = ll_m == BbSettings::LowLatencyBoost ? "+B"
                                : (ll_m == BbSettings::LowLatencyOn ? "" : " Off");
            if (ll_m != BbSettings::LowLatencyOff && pc_us > 0) {
                append_pipe(" · Reflex%s %.1fms", m_str, double(pc_us) / 1000.0);
            } else {
                append_pipe(" · Reflex%s", m_str[0] ? m_str : " On");
            }
        } else if (ll_b == BbSettings::LowLatencyBackendAmdAntiLag) {
            append_pipe(" · AntiLag2 %s", ll_m != BbSettings::LowLatencyOff ? "On" : "Off");
        }
        ImGui::TextColored(c_ivory, "%s", pipe_buf);
    }

    // Row 3: Live CPU · GPU sensors (compact, thermal-tinted)
    const float real_frame_ms =
        (h.fg_active && h.base_fps > 0.5f) ? (1000.0f / h.base_fps) : now_ms;
    const float gpu_busy_pct =
        real_frame_ms > 0.05f ? std::clamp(100.0f * h.hw_gpu_busy_ms / real_frame_ms, 0.0f, 100.0f)
                              : 0.0f;
    {
        char cpu_buf[56];
        int cpos = 0;
        if (h.proc_cpu_pct >= 0 && h.sys_cpu_pct >= 0) {
            cpos = std::snprintf(cpu_buf, sizeof(cpu_buf), "CPU %d/%d%%", h.proc_cpu_pct,
                                 h.sys_cpu_pct);
        } else if (h.sys_cpu_pct >= 0) {
            cpos = std::snprintf(cpu_buf, sizeof(cpu_buf), "CPU %d%%", h.sys_cpu_pct);
        } else {
            cpos = std::snprintf(cpu_buf, sizeof(cpu_buf), "CPU --");
        }
        if (cpos > 0 && std::size_t(cpos) < sizeof(cpu_buf) && h.cpu_temp_c > 0) {
            cpos += std::snprintf(cpu_buf + cpos, sizeof(cpu_buf) - std::size_t(cpos), " %dC",
                                  h.cpu_temp_c);
        }
        if (cpos > 0 && std::size_t(cpos) < sizeof(cpu_buf) && h.cpu_clock_mhz > 0) {
            std::snprintf(cpu_buf + cpos, sizeof(cpu_buf) - std::size_t(cpos), " %.1fG",
                          double(h.cpu_clock_mhz) / 1000.0);
        }
        const ImVec4 cpu_col = (h.cpu_temp_c >= 85 || h.sys_cpu_pct >= 85) ? c_crimson
                             : (h.cpu_temp_c >= 74 || h.sys_cpu_pct >= 60) ? c_amber
                                                                           : c_arcane;

        char gpu_buf[64];
        ImVec4 gpu_col = c_jade;
        if (h.has_gpu_sensors) {
            std::snprintf(gpu_buf, sizeof(gpu_buf), "GPU %.0f%%(%d%%) %dC %.0fW %.2fG",
                          gpu_busy_pct, h.gpu_drv_util_pct, h.gpu_temp_c, h.gpu_power_w,
                          double(h.gpu_clock_mhz) / 1000.0);
            gpu_col = (h.gpu_power_w >= 260.0f || h.gpu_temp_c >= 80)   ? c_crimson
                    : (h.gpu_power_w >= 160.0f || h.gpu_temp_c >= 70)   ? c_amber
                                                                        : c_jade;
        } else {
            std::snprintf(gpu_buf, sizeof(gpu_buf), "GPU %.0f%% Busy", gpu_busy_pct);
        }

        ImGui::TextColored(cpu_col, "%s", cpu_buf);
        ImGui::SameLine(0.0f, 0.0f);
        ImGui::TextColored(c_dim, " · ");
        ImGui::SameLine(0.0f, 0.0f);
        ImGui::TextColored(gpu_col, "%s", gpu_buf);
    }

    // Row 4: Memory (VRAM · RAM) & Draw/Submit Counts
    {
        char mem_draw_buf[112];
        int mpos = 0;
        const auto append_mem = [&](const char* fmt, ...) {
            if (mpos < 0 || std::size_t(mpos) >= sizeof(mem_draw_buf)) {
                return;
            }
            if (mpos > 0) {
                const int sep = std::snprintf(mem_draw_buf + mpos,
                                              sizeof(mem_draw_buf) - std::size_t(mpos), " · ");
                if (sep > 0) {
                    mpos = std::min(mpos + sep, int(sizeof(mem_draw_buf) - 1));
                }
            }
            va_list ap;
            va_start(ap, fmt);
            const int n =
                std::vsnprintf(mem_draw_buf + mpos, sizeof(mem_draw_buf) - std::size_t(mpos), fmt, ap);
            va_end(ap);
            if (n > 0) {
                mpos = std::min(mpos + n, int(sizeof(mem_draw_buf) - 1));
            }
        };
        if (h.vram_proc_gb > 0.01f || h.vram_used_gb > 0.01f) {
            if (h.vram_proc_gb > 0.01f && h.vram_used_gb > h.vram_proc_gb + 0.05f) {
                append_mem("VRAM %.2f/%.1fG", h.vram_proc_gb, h.vram_used_gb);
            } else {
                append_mem("VRAM %.2fG",
                           h.vram_proc_gb > 0.01f ? h.vram_proc_gb : h.vram_used_gb);
            }
        }
        if (h.has_sys_ram && h.ram_proc_gb > 0.01f) {
            append_mem("RAM %.1f/%.0fG", h.ram_proc_gb, h.ram_sys_used_gb);
        }
        append_mem("Drw %.0f · Sub %.1f", h.draws_pf, h.submits_pf);
        ImGui::TextColored(c_dim, "%s", mem_draw_buf);
    }

    // Row 5: Compact RHI Health Line (always in X-Ray F9, or in F8 on faults/EoP)
    const bool show_rhi_health = xray || h.faults_ps >= 1.0f || h.eop_pf >= 5.0f;
    if (show_rhi_health) {
        const ImVec4 health_col = (h.faults_ps < 10.0f && h.eop_pf < 5.0f) ? c_jade : c_crimson;
        if (bb_native_stream::Enabled()) {
            ImGui::TextColored(
                health_col,
                "RHI Flt %.0f/s · Dsp %.0f · B %.0f%% · Nat %.0f%% · Strm %.0f%% · Dsc %.0f%%",
                h.faults_ps, h.dispatches_pf, h.b_busy_pct,
                std::min(h.native_buf_pct, h.native_tex_pct), h.native_stream_pct,
                h.desc_saved_pct);
        } else {
            ImGui::TextColored(
                health_col,
                "RHI Flt %.0f/s · Dsp %.0f · B %.0f%% · Nat %.0f%% · Dsc %.0f%%",
                h.faults_ps, h.dispatches_pf, h.b_busy_pct,
                std::min(h.native_buf_pct, h.native_tex_pct), h.desc_saved_pct);
        }
    }

    draw_gothic_rule(0.75f);

    // Helper for crisp right-aligned numbers inside fixed-width columns (even with serif font).
    const auto text_right = [](const ImVec4& col, const char* fmt, ...) {
        char buf[32];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        const float cw = ImGui::GetColumnWidth();
        const float tw = ImGui::CalcTextSize(buf).x;
        if (cw > tw) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (cw - tw));
        }
        ImGui::TextColored(col, "%s", buf);
    };

    const ImU32 col_cat_bg = SwapchainCol32(204, 174, 118, 0.055f);
    const ImU32 col_hdr_bg = SwapchainCol32(204, 174, 118, 0.10f);

    const float col0_stretched =
        std::max(col0_w, ImGui::GetContentRegionAvail().x -
                             (col_now_w + col_avg_w + col_pct_w * 2.0f + 28.0f * sc));

    ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(3.5f * sc, 1.0f * sc));
    if (ImGui::BeginTable("##hud_breakdown", 5,
                          ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_NoPadOuterX)) {
        ImGui::TableSetupColumn("##c0", ImGuiTableColumnFlags_WidthFixed, col0_stretched);
        ImGui::TableSetupColumn("##c1", ImGuiTableColumnFlags_WidthFixed, col_now_w);
        ImGui::TableSetupColumn("##c2", ImGuiTableColumnFlags_WidthFixed, col_avg_w);
        ImGui::TableSetupColumn("##c3", ImGuiTableColumnFlags_WidthFixed, col_pct_w);
        ImGui::TableSetupColumn("##c4", ImGuiTableColumnFlags_WidthFixed, col_pct_w);
        ImGui::TableNextRow();
        ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, col_hdr_bg);
        ImGui::TableSetColumnIndex(0);
        ImGui::TextColored(c_gold, "Pass (ms)");
        ImGui::TableSetColumnIndex(1);
        text_right(c_dim, "Now");
        ImGui::TableSetColumnIndex(2);
        text_right(c_dim, "Avg");
        ImGui::TableSetColumnIndex(3);
        text_right(c_dim, "Now%%");
        ImGui::TableSetColumnIndex(4);
        text_right(c_dim, "Avg%%");

        const auto row_cpu = [&](const char* label_en, float ms, float avg_ms,
                                 bool highlight = false, bool is_sleep = false) {
            ImGui::TableNextRow();
            if (!is_sleep) {
                ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, col_cat_bg);
            }
            ImGui::TableSetColumnIndex(0);
            const ImVec4 col = is_sleep      ? c_muted
                             : highlight     ? c_gold
                             : ms >= 1.50f   ? c_crimson
                             : ms >= 0.75f   ? c_amber
                                             : c_ivory;
            ImGui::TextColored(col, "%s", label_en);
            ImGui::TableSetColumnIndex(1);
            text_right(col, "%.2f", ms);
            ImGui::TableSetColumnIndex(2);
            if (h.has_avg) {
                text_right(c_dim, "%.2f", avg_ms);
            } else {
                text_right(c_muted, "--");
            }
            ImGui::TableSetColumnIndex(3);
            const float f_pct =
                now_ms > 0.05f ? std::clamp(100.0f * ms / now_ms, 0.0f, 100.0f) : 0.0f;
            text_right(c_dim, "%.0f%%", f_pct);
            ImGui::TableSetColumnIndex(4);
            if (h.has_avg) {
                const float avg_pct = h.avg_frame_ms > 0.05f
                                          ? std::clamp(100.0f * avg_ms / h.avg_frame_ms, 0.0f, 100.0f)
                                          : 0.0f;
                text_right(c_muted, "%.0f%%", avg_pct);
            } else {
                text_right(c_muted, "--");
            }
        };

        const auto row_cpu_sub = [&](const char* label_en, float ms, float avg_ms) {
            if (ms < 0.025f && avg_ms < 0.025f) {
                return;
            }
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const ImVec4 col = ms >= 0.45f ? c_amber : c_dim;
            ImGui::TextColored(col, "%s", label_en);
            ImGui::TableSetColumnIndex(1);
            text_right(col, "%.2f", ms);
            ImGui::TableSetColumnIndex(2);
            if (h.has_avg) {
                text_right(c_muted, "%.2f", avg_ms);
            } else {
                text_right(c_muted, "--");
            }
            ImGui::TableSetColumnIndex(3);
            const float f_pct =
                now_ms > 0.05f ? std::clamp(100.0f * ms / now_ms, 0.0f, 100.0f) : 0.0f;
            text_right(c_muted, "%.0f%%", f_pct);
            ImGui::TableSetColumnIndex(4);
            if (h.has_avg) {
                const float avg_pct = h.avg_frame_ms > 0.05f
                                          ? std::clamp(100.0f * avg_ms / h.avg_frame_ms, 0.0f, 100.0f)
                                          : 0.0f;
                text_right(c_muted, "%.0f%%", avg_pct);
            } else {
                text_right(c_muted, "--");
            }
        };

        const auto row_gpu = [&](const char* label_en, float ms, float avg_ms,
                                 bool highlight = false) {
            ImGui::TableNextRow();
            ImGui::TableSetBgColor(ImGuiTableBgTarget_RowBg0, col_cat_bg);
            ImGui::TableSetColumnIndex(0);
            const ImVec4 col = highlight     ? c_gold
                             : ms >= 0.80f   ? c_crimson
                             : ms >= 0.35f   ? c_amber
                                             : c_ivory;
            ImGui::TextColored(col, "%s", label_en);
            ImGui::TableSetColumnIndex(1);
            text_right(col, "%.2f", ms);
            ImGui::TableSetColumnIndex(2);
            if (h.has_avg) {
                text_right(c_dim, "%.2f", avg_ms);
            } else {
                text_right(c_muted, "--");
            }
            ImGui::TableSetColumnIndex(3);
            const float gpu_share =
                h.hw_gpu_busy_ms > 0.01f
                    ? std::clamp(100.0f * ms / h.hw_gpu_busy_ms, 0.0f, 100.0f)
                    : 0.0f;
            text_right(col, "%.0f%%", gpu_share);
            ImGui::TableSetColumnIndex(4);
            if (h.has_avg) {
                const float avg_gpu_share =
                    h.avg_hw_gpu_busy_ms > 0.01f
                        ? std::clamp(100.0f * avg_ms / h.avg_hw_gpu_busy_ms, 0.0f, 100.0f)
                        : 0.0f;
                text_right(c_muted, "%.0f%%", avg_gpu_share);
            } else {
                text_right(c_muted, "--");
            }
        };

        const auto row_gpu_sub = [&](const char* label_en, BbStats::HudGpuSubCat sc_id,
                                     bool hide_if_zero = false) {
            const float ms = h.hw_gpu_subcat_ms[sc_id];
            const float avg_ms = h.avg_hw_gpu_subcat_ms[sc_id];
            const bool active_sub_5us = ms >= 0.0005f || avg_ms >= 0.0005f;
            if (hide_if_zero && ms < 0.025f && avg_ms < 0.025f) {
                return;
            }
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            const ImVec4 col = !active_sub_5us ? c_muted : (ms >= 0.25f ? c_amber : c_dim);
            ImGui::TextColored(col, "%s", label_en);
            ImGui::TableSetColumnIndex(1);
            if (ms >= 0.0005f && ms < 0.005f) {
                text_right(col, "<.01");
            } else {
                text_right(col, "%.2f", ms);
            }
            ImGui::TableSetColumnIndex(2);
            if (h.has_avg) {
                if (avg_ms >= 0.0005f && avg_ms < 0.005f) {
                    text_right(c_muted, "<.01");
                } else {
                    text_right(c_muted, "%.2f", avg_ms);
                }
            } else {
                text_right(c_muted, "--");
            }
            ImGui::TableSetColumnIndex(3);
            const float gpu_share =
                h.hw_gpu_busy_ms > 0.01f
                    ? std::clamp(100.0f * ms / h.hw_gpu_busy_ms, 0.0f, 100.0f)
                    : 0.0f;
            text_right(c_muted, "%.0f%%", gpu_share);
            ImGui::TableSetColumnIndex(4);
            if (h.has_avg) {
                const float avg_gpu_share =
                    h.avg_hw_gpu_busy_ms > 0.01f
                        ? std::clamp(100.0f * avg_ms / h.avg_hw_gpu_busy_ms, 0.0f, 100.0f)
                        : 0.0f;
                text_right(c_muted, "%.0f%%", avg_gpu_share);
            } else {
                text_right(c_muted, "--");
            }
        };

        // CPU section
        row_cpu("CPU 1. Game Engine",
                h.game_cpu_work_ms, h.avg_game_cpu_work_ms, h.bottleneck_kind == 1);
        if (xray && h.c1_xray_valid) {
            row_cpu_sub("  1a. Scene Prep (Adhoc)", h.c1_adhoc_ms, h.avg_c1_adhoc_ms);
            row_cpu_sub("  1b. World & AI (MoveMap)", h.c1_movemap_ms, h.avg_c1_movemap_ms);
            row_cpu_sub("  1c. Graphics & Loc", h.c1_gfx_loc_ms, h.avg_c1_gfx_loc_ms);
            row_cpu_sub("  1d. Physics & Cloth", h.c1_havok_ms, h.avg_c1_havok_ms);
            row_cpu_sub("  1e. UI & Misc Tasks", h.c1_misc_ms, h.avg_c1_misc_ms);
            row_cpu_sub("  1f. Main Loop & Hooks", h.c1_other_ms, h.avg_c1_other_ms);
        }
        const bool cap_sleeping =
            h.fps_cap_active > 0 && (h.fps_cap_sleep_ms >= 0.05f || h.avg_fps_cap_sleep_ms >= 0.05f);
        const bool thread_syncing =
            !cap_sleeping && (h.main_sync_wait_ms >= 0.25f || h.avg_main_sync_wait_ms >= 0.25f);
        const char* sync_row_label = cap_sleeping             ? "  FPS Cap + GnmSync"
                                   : (h.bottleneck_kind == 6) ? "  Gnm Sync (VSync)"
                                   : thread_syncing           ? "  Thread Sync Wait"
                                                              : "  Gnm Frame Sync";
        const float sync_row_now = cap_sleeping
                                       ? (h.fps_cap_sleep_ms + h.gnm_wait_ms)
                                       : (h.gnm_wait_ms + (thread_syncing ? h.main_sync_wait_ms : 0.0f));
        const float sync_row_avg = cap_sleeping
                                       ? (h.avg_fps_cap_sleep_ms + h.avg_gnm_wait_ms)
                                       : (h.avg_gnm_wait_ms + (thread_syncing ? h.avg_main_sync_wait_ms : 0.0f));
        row_cpu(sync_row_label, sync_row_now, sync_row_avg, h.bottleneck_kind == 4, true);

        const bool ns_hud = bb_native_stream::Enabled();
        const bool stage_b_active = (h.b_total_ms >= 0.02f || h.avg_b_total_ms >= 0.02f);
        row_cpu(stage_b_active
                    ? (ns_hud ? "CPU 2. Native Stream" : "CPU 2. Stage A (RHI)")
                    : (ns_hud ? "CPU 2. Native Vulkan" : "CPU 2. DirectVk RHI"),
                h.a_total_ms, h.avg_a_total_ms, h.bottleneck_kind == 2);
        if (xray) {
            if (h.a_pipelined_breakdown) {
                row_cpu_sub(ns_hud ? "  2a. DirectVk Stream" : "  2a. PM4 & Regs",
                            h.a_decode_pso_ms, h.avg_a_decode_pso_ms);
                row_cpu_sub(ns_hud ? "  2b. DirectPso Select" : "  2b. FastPSO Select",
                            h.a_buf_ring_ms, h.avg_a_buf_ring_ms);
                row_cpu_sub(ns_hud ? "  2c. NativeStream Pack" : "  2c. PostDraw & Pack",
                            h.a_tex_desc_ms, h.avg_a_tex_desc_ms);
                row_cpu_sub(ns_hud ? "  2d. ConstantRing" : "  2d. Ring Consts",
                            h.a_state_draw_ms, h.avg_a_state_draw_ms);
                row_cpu_sub(ns_hud ? "  2e. Cull, Batch & Sync" : "  2e. Misc & Sync",
                            h.a_submit_sync_ms, h.avg_a_submit_sync_ms);
            } else {
                row_cpu_sub("  2a. Stream, Cull & PSO", h.a_decode_pso_ms, h.avg_a_decode_pso_ms);
                row_cpu_sub("  2b. Buffers, Vtx & Ring", h.a_buf_ring_ms, h.avg_a_buf_ring_ms);
                row_cpu_sub("  2c. Textures & PushDesc", h.a_tex_desc_ms, h.avg_a_tex_desc_ms);
                row_cpu_sub("  2d. Passes & Draws", h.a_state_draw_ms, h.avg_a_state_draw_ms);
                row_cpu_sub("  2e. Tasks & Sync", h.a_submit_sync_ms, h.avg_a_submit_sync_ms);
            }
        }
        if (stage_b_active) {
            row_cpu(ns_hud ? "CPU 3. Vulkan Record" : "CPU 3. Stage B Record",
                    h.b_total_ms, h.avg_b_total_ms, h.bottleneck_kind == 3);
            if (xray) {
                row_cpu_sub("  3a. Buffers & VRAM", h.b_buffers_ms, h.avg_b_buffers_ms);
                row_cpu_sub("  3b. Textures & PushDesc", h.b_tex_desc_ms, h.avg_b_tex_desc_ms);
                row_cpu_sub("  3c. Passes & Draws", h.b_state_pass_ms, h.avg_b_state_pass_ms);
                row_cpu_sub("  3d. Async Tasks & Copies", h.b_tasks_ms, h.avg_b_tasks_ms);
                row_cpu_sub(ns_hud ? "  3e. Stream & UI Bridge" : "  3e. Packet & Regs",
                            h.b_packet_misc_ms, h.avg_b_packet_misc_ms);
            }
        }

        // Full 10-pass Hardware GPU Render Pass Breakdown
        static constexpr std::array<const char*, BbStats::GpuCat_Count> kPassLabels = {{
            "GPU 1. Shadows (CSM/VSM)",
            "GPU 2. G-Buffer (3D)",
            "GPU 3. Ambient Occlusion",
            "GPU 4. Deferred PBR & RT",
            "GPU 5. Reflections & Mips",
            "GPU 6. Forward Alpha/VFX",
            "GPU 7. Compute & Copies",
            "GPU 8. Native Post-FX",
            "GPU 9. AA / Upscaler / RR",
            "GPU 10. HUD & Present",
        }};
        const bool native_pfx_now = BbSettings::NativePostFxActive();
        for (std::size_t c = 0; c < BbStats::GpuCat_Count; ++c) {
            const char* pass_label =
                (c == BbStats::GpuCat_PostFxYebis && !native_pfx_now)
                    ? "GPU 8. Yebis 2 Post-FX"
                    : kPassLabels[c];
            row_gpu(pass_label, h.hw_gpu_cat_ms[c], h.avg_hw_gpu_cat_ms[c],
                    c == h.top_gpu_cat && h.hw_gpu_cat_ms[c] >= 0.25f);
            if (!xray) {
                continue;
            }
            switch (c) {
            case BbStats::GpuCat_Shadows:
                row_gpu_sub("  1a. CSM & Spot Depth", BbStats::GpuSub_Shadow_CascadeAtlas, true);
                row_gpu_sub("  1b. VSM Blur & RT/PCF", BbStats::GpuSub_Shadow_VsmAndPcf, true);
                break;
            case BbStats::GpuCat_GBuffer:
                row_gpu_sub("  2a. World & Chr (6-MRT)", BbStats::GpuSub_GBuf_WorldAndChr, true);
                row_gpu_sub("  2b. Foliage & Cutout", BbStats::GpuSub_GBuf_FoliageAndCloth, true);
                break;
            case BbStats::GpuCat_Ssao:
                row_gpu_sub("  3a. AO Raw & Reproj", BbStats::GpuSub_Ssao_GenReproj, true);
                row_gpu_sub("  3b. AO Bilateral Blur", BbStats::GpuSub_Ssao_BilateralBlur, true);
                break;
            case BbStats::GpuCat_DeferredLight:
                row_gpu_sub("  4a. Sun/IBL & Local PBR", BbStats::GpuSub_Def_DirectLocalPbr, true);
                row_gpu_sub("  4b. Sky, Fog & Shafts", BbStats::GpuSub_Def_SkyFogShafts, true);
                row_gpu_sub("  4c. GI / Path Tracing", BbStats::GpuSub_Def_Ssgi, true);
                row_gpu_sub("  4d. Volumetric Fog", BbStats::GpuSub_Def_VolFog, true);
                break;
            case BbStats::GpuCat_Ssr:
                row_gpu_sub("  5a. SSR / RT Refl", BbStats::GpuSub_Ssr_Raymarch, true);
                row_gpu_sub("  5b. Hi-Z & Glossy Mips", BbStats::GpuSub_Ssr_HiZAndMips, true);
                break;
            case BbStats::GpuCat_ForwardAlpha:
                row_gpu_sub("  6a. Hair, Cloth & Water", BbStats::GpuSub_Fwd_HairClothAlpha, true);
                row_gpu_sub("  6b. Soft Particles/VFX", BbStats::GpuSub_Fwd_SoftParticles, true);
                break;
            case BbStats::GpuCat_ComputeCopies:
                row_gpu_sub("  7a. Particle CS & RT BVH", BbStats::GpuSub_Comp_ParticlesCs, true);
                row_gpu_sub("  7b. Copies & HLE", BbStats::GpuSub_Comp_CopiesAndHle, true);
                break;
            case BbStats::GpuCat_PostFxYebis:
                row_gpu_sub("  8a. Depth of Field", BbStats::GpuSub_Post_DoF, true);
                row_gpu_sub("  8b. Motion Blur", BbStats::GpuSub_Post_MotionBlur, true);
                row_gpu_sub("  8c. Bloom & Glare", BbStats::GpuSub_Post_BloomGlare, true);
                row_gpu_sub("  8d. Tonemap & 3D LUT", BbStats::GpuSub_Post_TonemapLut, true);
                break;
            case BbStats::GpuCat_AntiAliasing:
                break;
            case BbStats::GpuCat_UiPresent:
                row_gpu_sub("  10a. Scaleform HUD/Menu", BbStats::GpuSub_Ui_ScaleformHud, true);
                row_gpu_sub("  10b. RCAS, Overlay & Flip", BbStats::GpuSub_Ui_RcasPresent, true);
                break;
            default:
                break;
            }
        }

        // Total Hardware GPU Busy + Mid-Frame Bubble + Inter-Frame Wait
        row_cpu("HW GPU Total Busy",
                h.hw_gpu_busy_ms, h.avg_hw_gpu_busy_ms, h.bottleneck_kind == 0);
        if (xray || h.hw_gpu_gap_ms >= 0.25f) {
            row_cpu("  GPU Mid-Frame Bubble",
                    h.hw_gpu_gap_ms, h.avg_hw_gpu_gap_ms, false, true);
        }
        row_cpu("  GPU Inter-Frame Wait",
                h.hw_gpu_inter_gap_ms, h.avg_hw_gpu_inter_gap_ms, false, true);

        ImGui::EndTable();
    }
    ImGui::PopStyleVar();

    // Compact Hardware RT & DLSS-RR Telemetry Sub-Table (locked strictly inside table_total_w,
    // so long RT counters NEVER push the F8/F9 HUD toward the center of the screen!).
    {
        const auto rt = Vulkan::VkRtAccelManager::SnapshotStatsGlobal();
        const bool rr_live = BbStats::dlss_rr_active.load(std::memory_order_relaxed);
        if (rt.hw_supported || rt.disabled_by_env || rr_live) {
            const auto rt_sh  = Vulkan::VkRtShadowsPass::SnapshotStatsGlobal();
            const auto rt_rf  = Vulkan::VkRtReflectionsPass::SnapshotStatsGlobal();
            const auto rt_gi  = Vulkan::VkRtGiPass::SnapshotStatsGlobal();
            const auto rt_em  = Vulkan::VkRtEmissivePool::SnapshotStatsGlobal();
            const auto rt_rdi = Vulkan::VkRtRestirDiPass::SnapshotStatsGlobal();
            const auto rt_hg  = Vulkan::VkRtRadianceHashGrid::SnapshotStatsGlobal();
            const auto rt_pt  = Vulkan::VkPathTracerPass::SnapshotStatsGlobal();
            const bool any_rt_on = rt.active || rt.TotalVramBytes() > 0u || rt_sh.active ||
                                   rt_rf.active || rt_gi.active || rt_gi.rtao_active ||
                                   rt_em.active || rt_rdi.active || rt_hg.active || rt_pt.active ||
                                   rr_live;
            draw_gothic_rule(0.60f);
            if (!any_rt_on) {
                ImGui::TextColored(c_muted, "Ray Tracing: Off (0.00 ms · 0 M · %s)",
                                   rt.hw_supported ? "HW RT Ready" : "BB_HW_RT=0");
            } else {
                const float content_x0 = ImGui::GetCursorPosX();
                const float content_w = std::max(table_total_w, ImGui::GetContentRegionAvail().x);

                const auto rt_row = [&](const ImVec4& col, const char* name, float ms,
                                        double mib, const char* detail_fmt = nullptr, ...) {
                    char vbuf[40];
                    std::snprintf(vbuf, sizeof(vbuf), "%.2fms · %.1fM", ms, mib);
                    const float vw = ImGui::CalcTextSize(vbuf).x;
                    ImGui::TextColored(col, "%s", name);
                    ImGui::SameLine();
                    const float rx = content_x0 + content_w - vw;
                    if (rx > ImGui::GetCursorPosX() + 4.0f * sc) {
                        ImGui::SetCursorPosX(rx);
                    }
                    ImGui::TextColored(col, "%s", vbuf);
                    if (xray && detail_fmt) {
                        char dbuf[128];
                        va_list ap;
                        va_start(ap, detail_fmt);
                        std::vsnprintf(dbuf, sizeof(dbuf), detail_fmt, ap);
                        va_end(ap);
                        ImGui::TextColored(c_muted, "  %s", dbuf);
                    }
                };

                if (rt.active || rt.TotalVramBytes() > 0u) {
                    const char* omm_tag = rt.omm_supported       ? "OMM"
                                        : rt.omm_disabled_by_env ? "OMM:off"
                                                                 : "noOMM";
                    rt_row(c_arcane, "RT BVH", rt.TotalMs(),
                           double(rt.TotalVramBytes()) / (1024.0 * 1024.0),
                           "BLAS %u/%u+%u · %s %u/%u · TLAS %u",
                           rt.static_blas_compacted, rt.static_blas_total,
                           rt.dynamic_blas_active, omm_tag, rt.static_omm_total,
                           rt.static_cutout_total, rt.tlas_total);
                }
                if (rt_sh.active || rt_sh.vram_bytes > 0u) {
                    rt_row(c_jade, "RT Shadows", rt_sh.TotalMs(),
                           double(rt_sh.vram_bytes) / (1024.0 * 1024.0),
                           "Moon %.2f/%.2f/%.2f · Loc %.2f (%uL/%uC)",
                           rt_sh.ms_moon_trace, rt_sh.ms_moon_temporal, rt_sh.MoonAtrousMs(),
                           rt_sh.ms_local_trace + rt_sh.ms_local_temporal + rt_sh.LocalAtrousMs(),
                           rt_sh.rt_local_lights_frame, rt_sh.cubemaps_bypassed_frame);
                }
                if (rt_rf.active || rt_rf.vram_bytes > 0u) {
                    rt_row(c_arcane, "RT Reflections", rt_rf.total_ms,
                           double(rt_rf.vram_bytes) / (1024.0 * 1024.0),
                           "RT %.0f%% · Tr %.2f Tp %.2f AT %.2f Cp %.2f",
                           rt_rf.rt_fallback_pct, rt_rf.trace_ms, rt_rf.temporal_ms,
                           rt_rf.atrous_ms, rt_rf.composite_ms);
                }
                if (rt_gi.rtao_active && !rt_gi.rtao_fused) {
                    rt_row(c_jade, "RTAO", rt_gi.rtao_total_ms,
                           rt_gi.active ? 0.0 : (double(rt_gi.vram_bytes) / (1024.0 * 1024.0)),
                           "Tr %.2f · Dn %.2f · Up %.2f · Occ %.0f%%",
                           rt_gi.rtao_trace_ms, rt_gi.rtao_denoise_ms, rt_gi.rtao_upsample_ms,
                           rt_gi.ao_occluded_pct);
                }
                if (rt_gi.active || (!rt_gi.rtao_active && rt_gi.vram_bytes > 0u)) {
                    rt_row(c_jade, rt_gi.rtao_fused ? "RT-GI+AO" : "RT-GI", rt_gi.total_ms,
                           double(rt_gi.vram_bytes) / (1024.0 * 1024.0),
                           "Tr %.2f · Tp %.2f · AT %.2f · Cp %.2f",
                           rt_gi.trace_ms, rt_gi.temporal_ms, rt_gi.atrous_ms, rt_gi.composite_ms);
                }
                if (rt_em.active || rt_em.vram_bytes > 0u) {
                    char em_lbl[40];
                    std::snprintf(em_lbl, sizeof(em_lbl), "RT Emissive (%uL)", rt_em.total_lights);
                    rt_row(c_ember, em_lbl, rt_em.TotalMs(),
                           double(rt_em.vram_bytes) / (1024.0 * 1024.0));
                }
                if (rt_rdi.active || rt_rdi.vram_bytes > 0u) {
                    char rdi_lbl[32];
                    std::snprintf(rdi_lbl, sizeof(rdi_lbl), "RT ReSTIR DI [%s]",
                                  (rt_rdi.mode >= 2u) ? "Full" : "Em");
                    rt_row(c_ember, rdi_lbl, rt_rdi.TotalMs(),
                           double(rt_rdi.vram_bytes) / (1024.0 * 1024.0),
                           "Rays %.0fk (Vis %.0f%% · Em:%.0fk B:%.0fk)",
                           double(rt_rdi.traced_rays) * 1e-3, rt_rdi.VisiblePct(),
                           double(rt_rdi.emissive_wins) * 1e-3,
                           double(rt_rdi.btl_wins) * 1e-3);
                }
                if (rt_hg.active || rt_hg.vram_bytes > 0u) {
                    char hg_lbl[40];
                    std::snprintf(hg_lbl, sizeof(hg_lbl), "RT Hash Grid (%.0fk)",
                                  double(rt_hg.active_cells) * 1e-3);
                    rt_row(c_arcane, hg_lbl, rt_hg.TotalMs(),
                           double(rt_hg.vram_bytes) / (1024.0 * 1024.0));
                }
                if (rt_pt.active || rt_pt.vram_bytes > 0u) {
                    char pt_lbl[32];
                    const char* pt_tag = (rt_pt.mode >= 3u) ? "Hi"
                                       : (rt_pt.mode == 2u) ? "Med"
                                       : (rt_pt.mode == 1u) ? "Low"
                                                            : "Off";
                    std::snprintf(pt_lbl, sizeof(pt_lbl), "RT Path Trace [%s]", pt_tag);
                    rt_row(c_arcane, pt_lbl, rt_pt.TotalMs(),
                           double(rt_pt.vram_bytes) / (1024.0 * 1024.0),
                           "Tr %.2f RGI %.2f Dn %.2f Cp %.2f · H %.0f%%",
                           rt_pt.ms_trace, rt_pt.ms_restir_temp + rt_pt.ms_restir_spat,
                           rt_pt.ms_denoise_temp + rt_pt.ms_denoise_atrous, rt_pt.ms_composite,
                           rt_pt.HashHitPct());
                }
                if (rr_live) {
                    const int rrp = BbStats::dlss_rr_preset_used.load(std::memory_order_relaxed);
                    const char* rrp_s = rrp == 6 ? "F" : (rrp == 5 ? "E" : (rrp == 4 ? "D" : "Auto"));
                    const double rr_mib =
                        double(BbStats::dlss_rr_guide_vram_bytes.load(std::memory_order_relaxed)) /
                        (1024.0 * 1024.0);
                    char vbuf[40];
                    std::snprintf(vbuf, sizeof(vbuf), "Active · %.1fM", rr_mib);
                    const float vw = ImGui::CalcTextSize(vbuf).x;
                    ImGui::TextColored(c_silver, "DLSS-RR [%s]", rrp_s);
                    ImGui::SameLine();
                    const float rx = content_x0 + content_w - vw;
                    if (rx > ImGui::GetCursorPosX() + 4.0f * sc) {
                        ImGui::SetCursorPosX(rx);
                    }
                    ImGui::TextColored(c_silver, "%s", vbuf);
                }
            }
        }
    }

    draw_gothic_rule(0.75f);
    const ImVec4 limit_col = (h.bottleneck_kind == 5 || h.bottleneck_kind == 6) ? c_jade : c_gold;
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + std::max(table_total_w, 340.0f * sc));
    ImGui::TextColored(limit_col, "LIMIT: %s (%.2f ms · Avg %.2f)",
                       h.bottleneck_en, h.bottleneck_ms, h.avg_bottleneck_ms);
    ImGui::PopTextWrapPos();

    ImGui::SetWindowFontScale(1.0f);
    ImGui::End();

    if (pushed_font) {
        ImGui::PopFont();
    }
    ImGui::PopStyleVar(4);
    ImGui::PopStyleColor(2);
}


void WakeTelemetrySensors() noexcept {
    AsyncTelemetryWorker::Get().WakeForSensors();
}

namespace {

void PollAutobenchHarness() noexcept {
    static const char* cmd_path_env = std::getenv("BB_AUTOBENCH_CMD");
    if (!cmd_path_env || cmd_path_env[0] == '\0') {
        return;
    }
    static std::uint32_t tick_n = 0u;
    static std::uint32_t in_world_frames = 0u;
    ++tick_n;

    const std::string loc_suffix = BbGuestHooks::CurrentLocationTelemetrySuffix();
    const bool loading_now = BbFastLoad::IsLoadingBurstActive();
    const bool in_world = !loc_suffix.empty() && !loading_now;
    if (in_world) {
        ++in_world_frames;
    } else if (loc_suffix.empty()) {
        in_world_frames = 0u;
    }

    const std::string cmd_path{cmd_path_env};
    const std::string status_path = cmd_path + ".status";
    const std::string status_tmp = cmd_path + ".status.tmp";
    const std::string ack_path = cmd_path + ".ack";
    const std::string ack_tmp = cmd_path + ".ack.tmp";

    auto write_status = [&]() {
        int ab_state = 0;
        std::uint32_t ab_prog = 0, ab_tgt = 120, ab_last_id = 0;
        bool ab_has_txt = false;
        GetAbTelemetrySnapshotUiState(ab_state, ab_prog, ab_tgt, ab_last_id, ab_has_txt);
        const auto& s = BbSettings::Get();
        const std::string full_loc = BbGuestHooks::CurrentLocationLabel() + loc_suffix;
        if (std::FILE* fp = std::fopen(status_tmp.c_str(), "wb")) {
            std::fprintf(
                fp,
                "in_world=%d\nin_world_frames=%u\nloc=%s\nab_state=%d\nab_last_id=%u\n"
                "gpu_prof_active=%d\nrt_preset=%s\ndlss_rr=%d\ndlss_rr_live=%d\njitter=%d\n"
                "world_freeze=%d\n",
                in_world ? 1 : 0, in_world_frames, full_loc.c_str(), ab_state, ab_last_id,
                Vulkan::GpuProfiler::IsManualCaptureActive() ? 1 : 0,
                BbSettings::RtPresetName(BbSettings::EffectiveRtPreset()),
                s.dlss_ray_reconstruction.load(std::memory_order_relaxed) ? 1 : 0,
                BbStats::dlss_rr_active.load(std::memory_order_relaxed) ? 1 : 0,
                s.jitter.load(std::memory_order_relaxed) ? 1 : 0,
                BbCheats::IsWorldFreezeAbLive() ? 1 : 0);
            std::fclose(fp);
            std::rename(status_tmp.c_str(), status_path.c_str());
        }
    };

    if ((tick_n % 15u) == 1u) {
        write_status();
    }
    if ((tick_n % 6u) != 0u) {
        return;
    }

    std::FILE* fp = std::fopen(cmd_path.c_str(), "rb");
    if (!fp) {
        return;
    }
    std::string content;
    char buf[512];
    while (std::fgets(buf, sizeof(buf), fp)) {
        content += buf;
    }
    std::fclose(fp);
    std::remove(cmd_path.c_str());

    auto& s = BbSettings::Get();
    std::string seq_str = "0";
    bool apply_fx = false;
    bool trigger_ab = false;
    bool trigger_gpu = false;
    bool trigger_quit = false;

    std::size_t pos = 0u;
    while (pos < content.size()) {
        std::size_t eol = content.find('\n', pos);
        if (eol == std::string::npos) {
            eol = content.size();
        }
        std::string line = content.substr(pos, eol - pos);
        pos = eol + 1u;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) {
            line.pop_back();
        }
        const std::size_t eq = line.find('=');
        if (eq == std::string::npos) {
            continue;
        }
        const std::string k = line.substr(0u, eq);
        const std::string v = line.substr(eq + 1u);
        if (k == "seq") {
            seq_str = v;
        } else if (k == "rt_preset") {
            int p = BbSettings::Values::RtPresetOff;
            if (v == "hybrid_low") p = BbSettings::Values::RtPresetHybridLow;
            else if (v == "hybrid_med" || v == "hybrid_medium") p = BbSettings::Values::RtPresetHybridMedium;
            else if (v == "hybrid_high") p = BbSettings::Values::RtPresetHybridHigh;
            else if (v == "path_low") p = BbSettings::Values::RtPresetPathLow;
            else if (v == "path_med" || v == "path_medium") p = BbSettings::Values::RtPresetPathMedium;
            else if (v == "path_high") p = BbSettings::Values::RtPresetPathHigh;
            else if (v == "custom") p = BbSettings::Values::RtPresetCustom;
            BbSettings::SetRtPreset(p);
            apply_fx = true;
        } else if (k == "upscaler") {
            int u = BbSettings::UpscalerOff;
            if (v == "fsr3") u = BbSettings::UpscalerFsr3;
            else if (v == "fsr4") u = BbSettings::UpscalerFsr4;
            else if (v == "fsr411") u = BbSettings::UpscalerFsr411;
            else if (v == "taa") u = BbSettings::UpscalerTaa;
            else if (v == "dlss") u = BbSettings::UpscalerDlss;
            s.upscaler.store(u, std::memory_order_relaxed);
        } else if (k == "preset") {
            s.preset.store(std::clamp(std::atoi(v.c_str()), 0, 4), std::memory_order_relaxed);
        } else if (k == "dlss_rr") {
            s.dlss_ray_reconstruction.store(std::atoi(v.c_str()) != 0, std::memory_order_relaxed);
        } else if (k == "dlss_rr_preset") {
            const int p = std::atoi(v.c_str());
            s.dlss_rr_preset.store((p == 4 || p == 5 || p == 6) ? p : 0, std::memory_order_relaxed);
        } else if (k == "jitter") {
            s.jitter.store(std::atoi(v.c_str()) != 0, std::memory_order_relaxed);
        } else if (k == "fg") {
            s.frame_generation.store(std::clamp(std::atoi(v.c_str()), 0, 4),
                                     std::memory_order_relaxed);
        } else if (k == "fps_cap") {
            s.fps_limit_auto.store(false, std::memory_order_relaxed);
            s.fps_limit.store(std::clamp(std::atoi(v.c_str()), 0, 500),
                              std::memory_order_relaxed);
        } else if (k == "world_freeze") {
            s.dbg_freeze_world_ab.store(std::atoi(v.c_str()) != 0, std::memory_order_relaxed);
        } else if (k == "pt_reset") {
            if (std::atoi(v.c_str()) != 0) {
                BbSettings::ResetRtPathTracerCalibration();
            }
        } else if (k == "pt_bounce") {
            BbSettings::SetRtPathTracerIntensity(std::strtof(v.c_str(), nullptr));
        } else if (k == "pt_spec") {
            s.dbg_rt_pt_spec_intensity.store(std::strtof(v.c_str(), nullptr),
                                             std::memory_order_relaxed);
        } else if (k == "pt_sky") {
            s.dbg_rt_pt_sky_scale.store(std::strtof(v.c_str(), nullptr), std::memory_order_relaxed);
        } else if (k == "pt_mb") {
            s.dbg_rt_pt_multibounce_gain.store(std::strtof(v.c_str(), nullptr),
                                               std::memory_order_relaxed);
        } else if (k == "pt_floor") {
            s.dbg_rt_pt_dark_floor.store(std::strtof(v.c_str(), nullptr),
                                         std::memory_order_relaxed);
        } else if (k == "pt_gloss") {
            s.dbg_rt_pt_spec_gloss_min.store(std::strtof(v.c_str(), nullptr),
                                             std::memory_order_relaxed);
        } else if (k == "pt_ff_diff") {
            s.dbg_rt_pt_firefly_diff.store(std::strtof(v.c_str(), nullptr),
                                           std::memory_order_relaxed);
        } else if (k == "pt_ff_spec") {
            s.dbg_rt_pt_firefly_spec.store(std::strtof(v.c_str(), nullptr),
                                           std::memory_order_relaxed);
        } else if (k == "pt_atrous") {
            s.dbg_rt_pt_atrous_override.store(std::atoi(v.c_str()), std::memory_order_relaxed);
        } else if (k == "pt_sh2") {
            s.dbg_rt_pt_sh2_mode.store(std::atoi(v.c_str()), std::memory_order_relaxed);
        } else if (k == "pt_debug") {
            BbSettings::SetRtPathTracerDebugMode(std::atoi(v.c_str()));
        } else if (k == "rt_refl_debug") {
            BbSettings::SetRtReflectionsDebugMode(std::atoi(v.c_str()));
        } else if (k == "rt_bvh_debug") {
            BbSettings::SetRtBvhDebugMode(std::atoi(v.c_str()));
        } else if (k == "warp_lamp") {
            const int bid = std::atoi(v.c_str());
            if (bid > 0) {
                (void)BbCheats::QueueWarpToLamp(bid);
            }
        } else if (k == "teleport") {
            BbCheats::TeleportTarget parsed{};
            if (BbCheats::ParseTeleportInput(v.c_str(), parsed)) {
                (void)BbCheats::QueueTeleportToPosition(
                    parsed.x, parsed.y, parsed.z, parsed.has_map ? parsed.packed_map : 0u, 0,
                    parsed.has_cam, parsed.cam_yaw_deg, parsed.cam_pitch_deg, parsed.has_char_rot,
                    parsed.char_rot_deg);
            }
        } else if (k == "snap_ab") {
            trigger_ab = (std::atoi(v.c_str()) != 0);
        } else if (k == "snap_gpu") {
            trigger_gpu = (std::atoi(v.c_str()) != 0);
        } else if (k == "scan_mismatches") {
            if (!v.empty()) {
                const std::string loc = BbGuestHooks::CurrentLocationLabel() +
                                        BbGuestHooks::CurrentLocationTelemetrySuffix();
                char hdr[512];
                std::snprintf(
                    hdr, sizeof(hdr),
                    "[MismatchScanContext] Loc=\"%s\" | Up=%s AA=%d UiUpscale=%d AF=%d",
                    loc.c_str(),
                    BbSettings::UpscalerName(s.upscaler.load(std::memory_order_relaxed)),
                    s.aa_mode.load(std::memory_order_relaxed),
                    s.ui_upscale.load(std::memory_order_relaxed) ? 1 : 0,
                    s.anisotropic.load(std::memory_order_relaxed));
                Vulkan::BbDrawBisect::RequestSceneMismatchScan(hdr, v);
            }
        } else if (k == "dump_frame_passes") {
            if (!v.empty()) {
                Vulkan::BbDrawBisect::RequestFramePassDump(v);
            }
        } else if (k == "quit") {
            trigger_quit = (std::atoi(v.c_str()) != 0);
        }
    }

    if (apply_fx) {
        BbGuestHooks::ApplyGameEffects();
    }
    BbSysInfo::LogSettingsIfChanged();
    if (trigger_ab) {
        StartAbTelemetrySnapshot();
    }
    if (trigger_gpu) {
        Vulkan::GpuProfiler::RequestManualCapture(/*per_draw=*/true);
    }
    write_status();

    if (std::FILE* afp = std::fopen(ack_tmp.c_str(), "wb")) {
        std::fprintf(afp, "seq=%s\n", seq_str.c_str());
        std::fclose(afp);
        std::rename(ack_tmp.c_str(), ack_path.c_str());
    }
    if (trigger_quit) {
        RequestCleanWindowQuit();
    }
}

} // namespace

void TickTelemetryAndHud() {
    UpdateHudBreakdown(g_hud);
    TickAbTelemetrySnapshot(g_hud);
    PollAutobenchHarness();
}

} // namespace BbOverlay::Detail

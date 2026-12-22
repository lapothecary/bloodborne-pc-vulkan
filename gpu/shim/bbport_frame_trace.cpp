// SPDX-License-Identifier: GPL-2.0-or-later
#include "bbport_frame_trace.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <numeric>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "bbport_frame_rate.h"
#include "bbport_frame_trace_png.h"
#include "bbport_guest_hooks.h"
#include "bbport_overlay.h"
#include "bbport_settings.h"
#include "bbport_system_info.h"
#include "bbport_toggles.h"
#include "common/path_util.h"

namespace BbFrameTrace {

namespace {

struct StoredFrame {
    FrameRecord rec{};
    u64 hw_queue_end_ns = 0;
    u64 hw_dequeued_ns = 0;
    u64 hw_display_ns = 0; // first_pixel_out (preferred) or first_pixel_vis
    bool hw_same_clock = false;
    bool has_hw_timing = false;
};

struct SeriesStats {
    double avg = 0.0;
    double p50 = 0.0;
    double p95 = 0.0;
    double p99 = 0.0;
    double p99_9 = 0.0;
    double max_v = 0.0;
    double sd = 0.0;
    double lt2_pct = 0.0;
    double lt4_pct = 0.0;
    double lt8_pct = 0.0;
    double lt12_pct = 0.0;
    double gt12_pct = 0.0;
    double max_diff_ms = 0.0;
    u32 count = 0;
    u32 diff_gt12_count = 0;
    u32 over_20 = 0;
    u32 over_25 = 0;
    u32 over_33 = 0;
};

SeriesStats ComputeStats(const std::vector<double>& vals, bool compute_diffs) {
    SeriesStats s{};
    if (vals.empty()) {
        return s;
    }
    s.count = u32(vals.size());
    double sum = 0.0;
    for (double v : vals) {
        sum += v;
        if (v > s.max_v) s.max_v = v;
        if (v > 20.0) ++s.over_20;
        if (v > 25.0) ++s.over_25;
        if (v > 33.0) ++s.over_33;
    }
    s.avg = sum / double(vals.size());
    double var = 0.0;
    for (double v : vals) {
        const double d = v - s.avg;
        var += d * d;
    }
    s.sd = vals.size() > 1 ? std::sqrt(var / double(vals.size() - 1)) : 0.0;

    std::vector<double> sorted = vals;
    std::sort(sorted.begin(), sorted.end());
    auto pct = [&](double p) {
        const std::size_t idx =
            std::min(sorted.size() - 1, static_cast<std::size_t>(double(sorted.size()) * p / 100.0));
        return sorted[idx];
    };
    s.p50 = pct(50.0);
    s.p95 = pct(95.0);
    s.p99 = pct(99.0);
    s.p99_9 = pct(99.9);

    if (compute_diffs && vals.size() > 1) {
        u32 b2 = 0, b4 = 0, b8 = 0, b12 = 0, bgt = 0;
        double max_d = 0.0;
        for (std::size_t i = 1; i < vals.size(); ++i) {
            const double d = std::fabs(vals[i] - vals[i - 1]);
            if (d > max_d) max_d = d;
            if (d < 2.0) ++b2;
            else if (d < 4.0) ++b4;
            else if (d < 8.0) ++b8;
            else if (d < 12.0) ++b12;
            else ++bgt;
        }
        const double inv = 100.0 / double(vals.size() - 1);
        s.lt2_pct = double(b2) * inv;
        s.lt4_pct = double(b4) * inv;
        s.lt8_pct = double(b8) * inv;
        s.lt12_pct = double(b12) * inv;
        s.gt12_pct = double(bgt) * inv;
        s.diff_gt12_count = bgt;
        s.max_diff_ms = max_d;
    }
    return s;
}

std::string JsonEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (char c : in) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(c);
        } else if (static_cast<unsigned char>(c) >= 0x20) {
            out.push_back(c);
        }
    }
    return out;
}

std::string FormatTimestamp(bool iso) {
    const std::time_t now = std::time(nullptr);
    std::tm tm_val{};
#ifdef _WIN32
    localtime_s(&tm_val, &now);
#else
    localtime_r(&now, &tm_val);
#endif
    char buf[64]{};
    std::strftime(buf, sizeof(buf), iso ? "%Y-%m-%dT%H:%M:%S" : "%Y%m%d_%H%M%S", &tm_val);
    return buf;
}

// Shared state between UI/Present/Writer threads.
std::atomic<int> g_state{int(State::Idle)};
std::atomic<float> g_target_sec{30.0f};
std::atomic<float> g_elapsed_sec{0.0f};
std::atomic<u32> g_frames_recorded{0};
std::atomic<bool> g_hw_present_timing_seen{false};
std::atomic<bool> g_stop_requested{false};

std::mutex g_status_mutex;
std::string g_last_saved_file;
std::string g_last_summary;

// Present-thread-only capture state (zero mutex on hot per-frame append).
u64 g_grace_start_ns = 0;
u64 g_record_start_ns = 0;
u32 g_drain_frames_left = 0;
Meta g_active_meta{};
std::string g_start_location;
std::vector<StoredFrame> g_frames;
std::unordered_map<u64, u32> g_pid_to_index;

// Present-thread accumulator for privacy-safe aggregate system/background resource sensors
// (reads cached lock-free BbStats::sensor_* atomics updated asynchronously by bb:Telemetry).
struct BgLoadAccum {
    double sum_sys_cpu = 0.0, sum_proc_cpu = 0.0, sum_bg_cpu = 0.0;
    u32 n_sys_cpu = 0, n_bg_cpu = 0;
    double sum_gpu_drv = 0.0;
    u32 n_gpu_drv = 0;
    double sum_vram_proc_mb = 0.0, sum_vram_sys_mb = 0.0, sum_vram_tot_mb = 0.0, sum_bg_vram_mb = 0.0;
    u32 n_vram = 0, n_bg_vram = 0;
    double sum_ram_proc_mb = 0.0, sum_ram_sys_mb = 0.0, sum_ram_tot_mb = 0.0, sum_bg_ram_mb = 0.0;
    u32 n_ram = 0, n_bg_ram = 0;

    void Reset() noexcept {
        *this = BgLoadAccum{};
    }

    void Sample() noexcept {
        const int sys_c = BbStats::sensor_sys_cpu_pct.load(std::memory_order_relaxed);
        const int proc_c = BbStats::sensor_proc_cpu_pct.load(std::memory_order_relaxed);
        if (sys_c >= 0) {
            sum_sys_cpu += double(sys_c);
            ++n_sys_cpu;
            if (proc_c >= 0) {
                sum_proc_cpu += double(proc_c);
                sum_bg_cpu += double(std::max(0, sys_c - proc_c));
                ++n_bg_cpu;
            }
        }
        const int gpu_u = BbStats::sensor_gpu_drv_util_pct.load(std::memory_order_relaxed);
        if (gpu_u >= 0) {
            sum_gpu_drv += double(gpu_u);
            ++n_gpu_drv;
        }
        const u32 vp = BbStats::sensor_vram_proc_mb.load(std::memory_order_relaxed);
        const u32 vs = BbStats::sensor_vram_sys_mb.load(std::memory_order_relaxed);
        const u32 vt = BbStats::sensor_vram_total_mb.load(std::memory_order_relaxed);
        if (vs > 0 || vt > 0) {
            sum_vram_proc_mb += double(vp);
            sum_vram_sys_mb += double(vs);
            sum_vram_tot_mb += double(vt);
            ++n_vram;
            if (vp > 0 && vs > 0) {
                sum_bg_vram_mb += double(vs > vp ? (vs - vp) : 0u);
                ++n_bg_vram;
            }
        }
        const u32 rp = BbStats::sensor_ram_proc_mb.load(std::memory_order_relaxed);
        const u32 rs = BbStats::sensor_ram_sys_mb.load(std::memory_order_relaxed);
        const u32 rt = BbStats::sensor_ram_total_mb.load(std::memory_order_relaxed);
        if (rs > 0 && rt > 0) {
            sum_ram_proc_mb += double(rp);
            sum_ram_sys_mb += double(rs);
            sum_ram_tot_mb += double(rt);
            ++n_ram;
            if (rp > 0) {
                sum_bg_ram_mb += double(rs > rp ? (rs - rp) : 0u);
                ++n_bg_ram;
            }
        }
    }

    void ApplyTo(Meta& m) const noexcept {
        constexpr double kInv1024 = 1.0 / 1024.0;
        if (n_sys_cpu > 0) {
            m.sys_cpu_pct = float(sum_sys_cpu / double(n_sys_cpu));
        }
        if (n_bg_cpu > 0) {
            m.proc_cpu_pct = float(sum_proc_cpu / double(n_bg_cpu));
            m.bg_cpu_pct = float(sum_bg_cpu / double(n_bg_cpu));
        }
        if (n_gpu_drv > 0) {
            m.gpu_drv_util_pct = float(sum_gpu_drv / double(n_gpu_drv));
        }
        if (n_vram > 0) {
            m.vram_proc_gb = float((sum_vram_proc_mb / double(n_vram)) * kInv1024);
            m.vram_sys_gb = float((sum_vram_sys_mb / double(n_vram)) * kInv1024);
            m.vram_total_gb = float((sum_vram_tot_mb / double(n_vram)) * kInv1024);
        }
        if (n_bg_vram > 0) {
            m.bg_vram_gb = float((sum_bg_vram_mb / double(n_bg_vram)) * kInv1024);
        }
        if (n_ram > 0) {
            m.ram_proc_gb = float((sum_ram_proc_mb / double(n_ram)) * kInv1024);
            m.ram_sys_gb = float((sum_ram_sys_mb / double(n_ram)) * kInv1024);
            m.ram_total_gb = float((sum_ram_tot_mb / double(n_ram)) * kInv1024);
        }
        if (n_bg_ram > 0) {
            m.bg_ram_gb = float((sum_bg_ram_mb / double(n_bg_ram)) * kInv1024);
        }
    }
};
BgLoadAccum g_bg_accum{};

// Auto-capture via BB_TRACE_FRAMES=<sec> (starts once gameplay draws >= 80 for 3 seconds).
bool g_env_checked = false;
float g_env_auto_sec = 0.0f;
bool g_env_auto_fired = false;
u64 g_env_gameplay_since_ns = 0;

std::mutex g_writer_mutex;
std::thread g_writer_thread;

void JoinWriterLocked() {
    if (g_writer_thread.joinable()) {
        g_writer_thread.join();
    }
}

void WriteJsonTrace(std::vector<StoredFrame> frames, Meta meta) {
    if (frames.size() < 2) {
        return;
    }
    const std::string stamp_file = FormatTimestamp(false);
    const std::string stamp_iso = FormatTimestamp(true);
    std::error_code ec;
    std::filesystem::path log_dir{"logs"};
    std::string display_dir = "logs";
    if (!std::filesystem::is_directory(log_dir, ec) &&
        !std::filesystem::create_directories(log_dir, ec)) {
        log_dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
        std::filesystem::create_directories(log_dir, ec);
        display_dir = "user/log";
    }
    const std::string filename = "frametime_" + stamp_file + ".json";
    const std::filesystem::path full_path = log_dir / filename;

    const u64 t0_ns = frames.front().rec.present_ts_ns;
    const u64 t1_ns = frames.back().rec.present_ts_ns;
    const double duration_s = t1_ns > t0_ns ? double(t1_ns - t0_ns) / 1e9 : 0.0;

    std::vector<double> bp_vals;
    std::vector<double> dc_vals;
    std::vector<double> ud_vals;
    std::vector<double> qend_vals;
    std::vector<double> q2d_vals;
    std::vector<double> gpubusy_vals;
    bp_vals.reserve(frames.size());
    dc_vals.reserve(frames.size());
    ud_vals.reserve(frames.size());
    qend_vals.reserve(frames.size());
    q2d_vals.reserve(frames.size());
    gpubusy_vals.reserve(frames.size());

    std::vector<double> per_frame_dc(frames.size(), 0.0);
    std::vector<double> per_frame_ud(frames.size(), 0.0);
    std::vector<double> per_frame_qend(frames.size(), 0.0);
    std::vector<double> per_frame_q2d(frames.size(), 0.0);

    u64 prev_hw_disp_ns = 0;
    u32 hw_disp_count = 0;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        const auto& sf = frames[i];
        if (sf.rec.pres_dt_ms > 0.0f && sf.rec.pres_dt_ms < 2000.0f) {
            bp_vals.push_back(double(sf.rec.pres_dt_ms));
        }
        if (sf.rec.gpu_busy_ms > 0.0f) {
            gpubusy_vals.push_back(double(sf.rec.gpu_busy_ms));
        }
        if (sf.has_hw_timing) {
            if (sf.hw_display_ns != 0) {
                ++hw_disp_count;
                if (prev_hw_disp_ns != 0 && sf.hw_display_ns > prev_hw_disp_ns) {
                    const double dc_ms = double(sf.hw_display_ns - prev_hw_disp_ns) / 1e6;
                    if (dc_ms > 0.0 && dc_ms < 2000.0) {
                        per_frame_dc[i] = dc_ms;
                        dc_vals.push_back(dc_ms);
                    }
                }
                prev_hw_disp_ns = sf.hw_display_ns;
                if (sf.hw_same_clock && sf.rec.present_call_ns != 0 &&
                    sf.hw_display_ns >= sf.rec.present_call_ns) {
                    const double ud_ms = double(sf.hw_display_ns - sf.rec.present_call_ns) / 1e6;
                    if (ud_ms < 500.0) {
                        per_frame_ud[i] = ud_ms;
                        ud_vals.push_back(ud_ms);
                    }
                }
                if (sf.hw_queue_end_ns != 0 && sf.hw_display_ns >= sf.hw_queue_end_ns) {
                    const double q2d_ms = double(sf.hw_display_ns - sf.hw_queue_end_ns) / 1e6;
                    if (q2d_ms < 500.0) {
                        per_frame_q2d[i] = q2d_ms;
                        q2d_vals.push_back(q2d_ms);
                    }
                }
            }
            if (sf.hw_queue_end_ns != 0 && sf.hw_same_clock && sf.rec.present_call_ns != 0) {
                const double qend_ms =
                    sf.hw_queue_end_ns >= sf.rec.present_call_ns
                        ? double(sf.hw_queue_end_ns - sf.rec.present_call_ns) / 1e6
                        : 0.0;
                if (qend_ms < 500.0) {
                    per_frame_qend[i] = qend_ms;
                    qend_vals.push_back(qend_ms);
                }
            }
        }
    }

    const SeriesStats st_bp = ComputeStats(bp_vals, true);
    const SeriesStats st_dc = ComputeStats(dc_vals, true);
    const SeriesStats st_ud = ComputeStats(ud_vals, false);
    const SeriesStats st_qend = ComputeStats(qend_vals, false);
    const SeriesStats st_q2d = ComputeStats(q2d_vals, false);
    const SeriesStats st_gpu = ComputeStats(gpubusy_vals, false);
    u64 tot_csm_builds = 0, tot_csm_fallbacks = 0, tot_csm_invals = 0;
    u64 tot_csm_inval_dg = 0, tot_csm_inval_splits = 0, tot_csm_nodes = 0;
    for (const auto& f : frames) {
        tot_csm_builds += f.rec.csm_builds;
        tot_csm_fallbacks += f.rec.csm_fallbacks;
        tot_csm_invals += f.rec.csm_invals;
        tot_csm_inval_dg += f.rec.csm_inval_dg;
        tot_csm_inval_splits += f.rec.csm_inval_splits;
        tot_csm_nodes += f.rec.csm_static_nodes;
    }

    std::FILE* fp = std::fopen(full_path.string().c_str(), "wb");
    if (!fp) {
        std::printf("[FrameTrace] ERROR: could not write %s\n", full_path.string().c_str());
        std::fflush(stdout);
        return;
    }

    auto write_stats = [&](const char* key, const SeriesStats& s, bool comma) {
        std::fprintf(
            fp,
            "    \"%s\": {\"count\": %u, \"avg\": %.3f, \"p50\": %.3f, \"p95\": %.3f, "
            "\"p99\": %.3f, \"p99_9\": %.3f, \"max\": %.3f, \"sd\": %.3f, "
            "\"diff_lt2_pct\": %.2f, \"diff_lt4_pct\": %.2f, \"diff_lt8_pct\": %.2f, "
            "\"diff_lt12_pct\": %.2f, \"diff_gt12_pct\": %.2f, \"diff_gt12_count\": %u, "
            "\"max_diff_ms\": %.3f, \"over_20ms\": %u, \"over_25ms\": %u, \"over_33ms\": %u}%s\n",
            key, s.count, s.avg, s.p50, s.p95, s.p99, s.p99_9, s.max_v, s.sd, s.lt2_pct,
            s.lt4_pct, s.lt8_pct, s.lt12_pct, s.gt12_pct, s.diff_gt12_count, s.max_diff_ms,
            s.over_20, s.over_25, s.over_33, comma ? "," : "");
    };

    const double game_gpu_pct =
        (st_gpu.count > 0 && st_bp.avg > 0.01)
            ? std::clamp(100.0 * st_gpu.avg / st_bp.avg, 0.0, 100.0)
            : -1.0;
    const double bg_gpu_pct =
        (meta.gpu_drv_util_pct >= 0.0f && game_gpu_pct >= 0.0)
            ? std::max(0.0, double(meta.gpu_drv_util_pct) - game_gpu_pct)
            : -1.0;

    std::fprintf(fp, "{\n");
    std::fprintf(fp, "  \"Format\": \"bb_vulkan_frame_trace_v1\",\n");
    std::fprintf(fp, "  \"Info\": {\n");
    std::fprintf(fp, "    \"CreationDate\": \"%s\",\n", stamp_iso.c_str());
    std::fprintf(fp, "    \"Location\": \"%s\",\n", JsonEscape(meta.location).c_str());
    std::fprintf(fp, "    \"GPU\": \"%s\",\n", JsonEscape(meta.gpu_name).c_str());
    std::fprintf(fp, "    \"CPU\": \"%s\",\n", JsonEscape(meta.cpu_name).c_str());
    std::fprintf(fp, "    \"Driver\": \"%s\",\n", JsonEscape(meta.driver_info).c_str());
    std::fprintf(fp, "    \"PresentMode\": \"%s\",\n", JsonEscape(meta.present_mode).c_str());
    std::fprintf(fp, "    \"PresentQueue\": \"%s\",\n", JsonEscape(meta.present_queue_tag).c_str());
    std::fprintf(fp, "    \"SwapchainImages\": %u,\n", meta.swapchain_images);
    std::fprintf(fp, "    \"Upscaler\": \"%s\",\n", JsonEscape(meta.upscaler_label).c_str());
    std::fprintf(fp, "    \"Resolution\": \"%ux%u\",\n", meta.width, meta.height);
    std::fprintf(fp, "    \"RefreshHz\": %d,\n", meta.display_hz);
    std::fprintf(fp, "    \"HwRefreshMs\": %.3f,\n", double(meta.hw_refresh_ns) / 1e6);
    std::fprintf(fp, "    \"FpsCap\": %d,\n", meta.fps_cap);
    std::fprintf(fp, "    \"LowLatency\": \"%s\",\n", JsonEscape(meta.low_latency).c_str());
    std::fprintf(fp, "    \"PostBlitPace\": %d,\n", meta.post_blit_pace ? 1 : 0);
    std::fprintf(fp, "    \"StrictPresentOrder\": %d,\n", meta.strict_present_order ? 1 : 0);
    std::fprintf(fp, "    \"PresentTimingActive\": %d,\n", meta.present_timing_active ? 1 : 0);
    std::fprintf(fp, "    \"PresentTimingStages\": \"0x%x\",\n", meta.present_timing_stages);
    std::fprintf(fp, "    \"SysCpuPct\": %.1f,\n", double(meta.sys_cpu_pct));
    std::fprintf(fp, "    \"ProcCpuPct\": %.1f,\n", double(meta.proc_cpu_pct));
    std::fprintf(fp, "    \"BgCpuPct\": %.1f,\n", double(meta.bg_cpu_pct));
    std::fprintf(fp, "    \"GpuDrvUtilPct\": %.1f,\n", double(meta.gpu_drv_util_pct));
    std::fprintf(fp, "    \"GameGpuPct\": %.1f,\n", game_gpu_pct);
    std::fprintf(fp, "    \"BgGpuPct\": %.1f,\n", bg_gpu_pct);
    std::fprintf(fp, "    \"VramProcGb\": %.2f,\n", double(meta.vram_proc_gb));
    std::fprintf(fp, "    \"VramSysGb\": %.2f,\n", double(meta.vram_sys_gb));
    std::fprintf(fp, "    \"VramTotalGb\": %.2f,\n", double(meta.vram_total_gb));
    std::fprintf(fp, "    \"BgVramGb\": %.2f,\n", double(meta.bg_vram_gb));
    std::fprintf(fp, "    \"RamProcGb\": %.2f,\n", double(meta.ram_proc_gb));
    std::fprintf(fp, "    \"RamSysGb\": %.2f,\n", double(meta.ram_sys_gb));
    std::fprintf(fp, "    \"RamTotalGb\": %.2f,\n", double(meta.ram_total_gb));
    std::fprintf(fp, "    \"BgRamGb\": %.2f,\n", double(meta.bg_ram_gb));
    std::fprintf(fp, "    \"DurationSec\": %.3f,\n", duration_s);
    std::fprintf(fp, "    \"FrameCount\": %zu,\n", frames.size());
    std::fprintf(fp, "    \"HwDisplayTimingCount\": %u\n", hw_disp_count);
    std::fprintf(fp, "  },\n");

    std::fprintf(fp, "  \"Summary\": {\n");
    write_stats("MsBetweenPresents", st_bp, true);
    write_stats("MsBetweenDisplayChange", st_dc, true);
    write_stats("MsUntilDisplayed", st_ud, true);
    write_stats("MsUntilQueueEnd", st_qend, true);
    write_stats("MsQueueEndToDisplay", st_q2d, true);
    write_stats("GpuBusy", st_gpu, true);
    std::fprintf(
        fp,
        "    \"CsmTelemetry\": {\"builds\": %llu, \"fallbacks\": %llu, \"invals\": %llu, "
        "\"inval_drawgroup\": %llu, \"inval_splits\": %llu, \"static_nodes\": %llu}\n",
        static_cast<unsigned long long>(tot_csm_builds),
        static_cast<unsigned long long>(tot_csm_fallbacks),
        static_cast<unsigned long long>(tot_csm_invals),
        static_cast<unsigned long long>(tot_csm_inval_dg),
        static_cast<unsigned long long>(tot_csm_inval_splits),
        static_cast<unsigned long long>(tot_csm_nodes));
    std::fprintf(fp, "  },\n");

    std::fprintf(fp, "  \"CaptureData\": {\n");
    auto write_farr = [&](const char* name, auto getter, const char* fmt_str, bool comma) {
        std::fprintf(fp, "    \"%s\": [", name);
        for (std::size_t i = 0; i < frames.size(); ++i) {
            if (i > 0) std::fputc(',', fp);
            std::fprintf(fp, fmt_str, getter(i));
        }
        std::fprintf(fp, "]%s\n", comma ? "," : "");
    };
    auto write_uarr = [&](const char* name, auto getter, bool comma) {
        std::fprintf(fp, "    \"%s\": [", name);
        for (std::size_t i = 0; i < frames.size(); ++i) {
            if (i > 0) std::fputc(',', fp);
            std::fprintf(fp, "%u", getter(i));
        }
        std::fprintf(fp, "]%s\n", comma ? "," : "");
    };

    write_farr("TimeInSeconds", [&](std::size_t i) {
        return frames[i].rec.present_ts_ns >= t0_ns
                   ? double(frames[i].rec.present_ts_ns - t0_ns) / 1e9
                   : 0.0;
    }, "%.4f", true);
    write_uarr("FrameNumber", [&](std::size_t i) { return frames[i].rec.frame_number; }, true);
    write_farr("MsBetweenPresents", [&](std::size_t i) { return double(frames[i].rec.pres_dt_ms); }, "%.3f", true);
    write_farr("MsBetweenDisplayChange", [&](std::size_t i) { return per_frame_dc[i]; }, "%.3f", true);
    write_farr("MsUntilDisplayed", [&](std::size_t i) { return per_frame_ud[i]; }, "%.3f", true);
    write_farr("MsUntilQueueEnd", [&](std::size_t i) { return per_frame_qend[i]; }, "%.3f", true);
    write_farr("MsQueueEndToDisplay", [&](std::size_t i) { return per_frame_q2d[i]; }, "%.3f", true);
    write_farr("MsInPresentAPI", [&](std::size_t i) { return double(frames[i].rec.pres_api_ms); }, "%.3f", true);
    write_farr("GpuBusy", [&](std::size_t i) { return double(frames[i].rec.gpu_busy_ms); }, "%.3f", true);
    write_farr("WaitQMs", [&](std::size_t i) { return double(frames[i].rec.wait_q_ms); }, "%.3f", true);
    write_farr("AcqMs", [&](std::size_t i) { return double(frames[i].rec.acq_ms); }, "%.3f", true);
    write_farr("RecMs", [&](std::size_t i) { return double(frames[i].rec.rec_ms); }, "%.3f", true);
    write_farr("WaitSubMs", [&](std::size_t i) { return double(frames[i].rec.w_sub_ms); }, "%.3f", true);
    write_farr("FlushMs", [&](std::size_t i) { return double(frames[i].rec.flush_ms); }, "%.3f", true);
    write_farr("WaitGpuMs", [&](std::size_t i) { return double(frames[i].rec.w_gpu_ms); }, "%.3f", true);
    write_farr("PaceMs", [&](std::size_t i) { return double(frames[i].rec.pace_ms); }, "%.3f", true);
    write_farr("PaceOverMs", [&](std::size_t i) { return double(frames[i].rec.pace_over_ms); }, "%.3f", true);
    write_farr("MainMs", [&](std::size_t i) { return double(frames[i].rec.main_ms); }, "%.3f", true);
    write_farr("GnmMs", [&](std::size_t i) { return double(frames[i].rec.gnm_ms); }, "%.3f", true);
    write_farr("StageBMs", [&](std::size_t i) { return double(frames[i].rec.sb_ms); }, "%.3f", true);
    write_uarr("QueuedPresents", [&](std::size_t i) { return frames[i].rec.queued_presents; }, true);
    write_uarr("Draws", [&](std::size_t i) { return frames[i].rec.draws; }, true);
    write_uarr("CsmBuilds", [&](std::size_t i) { return frames[i].rec.csm_builds; }, true);
    write_uarr("CsmFallbacks", [&](std::size_t i) { return frames[i].rec.csm_fallbacks; }, true);
    write_uarr("CsmInvals", [&](std::size_t i) { return frames[i].rec.csm_invals; }, true);
    write_uarr("CsmInvalDrawGroup", [&](std::size_t i) { return frames[i].rec.csm_inval_dg; }, true);
    write_uarr("CsmInvalSplits", [&](std::size_t i) { return frames[i].rec.csm_inval_splits; }, true);
    write_uarr("CsmStaticNodes", [&](std::size_t i) { return frames[i].rec.csm_static_nodes; }, false);
    std::fprintf(fp, "  }\n}\n");
    std::fclose(fp);

    // Generate companion CapFrameX-style PNG chart on this same background writer thread.
    const std::string png_filename = "frametime_" + stamp_file + ".png";
    const std::filesystem::path png_path = log_dir / png_filename;
    bool png_ok = false;
    {
        auto to_png_stats = [](const SeriesStats& s) {
            BbFrameTracePng::Stats out{};
            out.avg = s.avg;
            out.p50 = s.p50;
            out.p95 = s.p95;
            out.p99 = s.p99;
            out.max_v = s.max_v;
            out.lt2_pct = s.lt2_pct;
            out.lt4_pct = s.lt4_pct;
            out.lt8_pct = s.lt8_pct;
            out.lt12_pct = s.lt12_pct;
            out.gt12_pct = s.gt12_pct;
            out.count = s.count;
            out.over_20 = s.over_20;
            out.diff_gt12_count = s.diff_gt12_count;
            out.max_diff_ms = s.max_diff_ms;
            return out;
        };
        BbFrameTracePng::ChartInput ci{};
        ci.timestamp_iso = stamp_iso;
        ci.gpu_name = meta.gpu_name;
        ci.cpu_name = meta.cpu_name;
        ci.present_mode = meta.present_mode;
        ci.present_queue_tag = meta.present_queue_tag;
        ci.upscaler_label = meta.upscaler_label;
        ci.low_latency = meta.low_latency;
        ci.location = meta.location;
        ci.width = meta.width;
        ci.height = meta.height;
        ci.display_hz = meta.display_hz;
        ci.fps_cap = meta.fps_cap;
        ci.duration_s = duration_s;
        ci.pres_stats = to_png_stats(st_bp);
        ci.disp_stats = to_png_stats(st_dc);
        ci.gpu_p50_ms = st_gpu.p50;
        ci.until_disp_p50_ms = st_ud.p50;
        ci.bg_cpu_pct = double(meta.bg_cpu_pct);
        ci.sys_cpu_pct = double(meta.sys_cpu_pct);
        ci.bg_gpu_pct = bg_gpu_pct;
        ci.gpu_drv_util_pct = double(meta.gpu_drv_util_pct);
        ci.bg_vram_gb = double(meta.bg_vram_gb);
        ci.vram_sys_gb = double(meta.vram_sys_gb);
        ci.vram_total_gb = double(meta.vram_total_gb);
        ci.bg_ram_gb = double(meta.bg_ram_gb);
        ci.ram_sys_gb = double(meta.ram_sys_gb);
        ci.ram_total_gb = double(meta.ram_total_gb);
        ci.time_s.reserve(frames.size());
        ci.pres_ms.reserve(frames.size());
        ci.gpu_busy_ms.reserve(frames.size());
        for (const auto& sf : frames) {
            ci.time_s.push_back(sf.rec.present_ts_ns >= t0_ns
                                    ? double(sf.rec.present_ts_ns - t0_ns) / 1e9
                                    : 0.0);
            ci.pres_ms.push_back(double(sf.rec.pres_dt_ms));
            ci.gpu_busy_ms.push_back(double(sf.rec.gpu_busy_ms));
        }
        png_ok = BbFrameTracePng::WriteFrametimePngFile(ci, png_path.string());
    }

    char sum_buf[512]{};
    if (st_dc.count > 0) {
        std::snprintf(
            sum_buf, sizeof(sum_buf),
            "%zu f (%.1fs) | Pres p50 %.2f p99 %.2f max %.2f (<2ms: %.1f%%) | "
            "Disp p50 %.2f p99 %.2f max %.2f (ud %.2f, q2d %.2f ms)",
            frames.size(), duration_s, st_bp.p50, st_bp.p99, st_bp.max_v, st_bp.lt2_pct,
            st_dc.p50, st_dc.p99, st_dc.max_v, st_ud.p50, st_q2d.p50);
    } else {
        std::snprintf(
            sum_buf, sizeof(sum_buf),
            "%zu f (%.1fs) | Pres p50 %.2f p95 %.2f p99 %.2f max %.2f ms | "
            "<2ms: %.1f%% <4ms: %.1f%% >12ms: %.2f%% | GPU p50 %.2f ms",
            frames.size(), duration_s, st_bp.p50, st_bp.p95, st_bp.p99, st_bp.max_v,
            st_bp.lt2_pct, st_bp.lt4_pct, st_bp.gt12_pct, st_gpu.p50);
    }

    std::printf("[FrameTrace] Saved %s%s\n", full_path.string().c_str(),
                png_ok ? (" + " + png_filename).c_str() : "");
    std::printf("[FrameTrace] %s%s%s\n",
                meta.location.empty() ? "" : ("Loc: " + meta.location + " | ").c_str(),
                sum_buf, "");
    std::fflush(stdout);

    const std::string display_path = display_dir + "/" + filename + (png_ok ? " (+ .png)" : "");
    {
        std::scoped_lock lk{g_status_mutex};
        g_last_saved_file = display_path;
        g_last_summary = sum_buf;
    }

    char toast[256]{};
    std::snprintf(toast, sizeof(toast),
                  BbSettings::MenuText("Trace saved: %s (<2ms: %.1f%%)",
                                       "Трейс сохранён: %s (<2ms: %.1f%%)"),
                  display_path.c_str(), st_bp.lt2_pct);
    BbOverlay::ShowToast(toast, 4.5f);
}

void FinalizeAndLaunchWriter() {
    g_state.store(int(State::Idle), std::memory_order_release);
    g_stop_requested.store(false, std::memory_order_relaxed);
    std::vector<StoredFrame> out_frames = std::move(g_frames);
    Meta out_meta = g_active_meta;
    g_bg_accum.ApplyTo(out_meta);
    g_bg_accum.Reset();
    if (out_meta.cpu_name.empty()) {
        out_meta.cpu_name = BbSysInfo::CpuBrandString();
    }
    if (out_meta.upscaler_label.empty()) {
        out_meta.upscaler_label = BbSysInfo::FormatActiveUpscalerLabel();
    }
    const std::string end_loc = BbGuestHooks::CurrentLocationLabel() + BbGuestHooks::CurrentLocationTelemetrySuffix();
    if (g_start_location.empty()) {
        out_meta.location = end_loc;
    } else if (end_loc.empty() || end_loc == g_start_location) {
        out_meta.location = g_start_location;
    } else {
        out_meta.location = g_start_location + " -> " + end_loc;
    }
    g_start_location.clear();
    g_frames.clear();
    g_pid_to_index.clear();
    if (out_frames.size() < 2) {
        return;
    }
    std::scoped_lock lk{g_writer_mutex};
    JoinWriterLocked();
    g_writer_thread = std::thread([f = std::move(out_frames), m = std::move(out_meta)]() mutable {
        WriteJsonTrace(std::move(f), std::move(m));
    });
}

} // namespace

void ArmFromMenu(float duration_sec) {
    const int cur = g_state.load(std::memory_order_acquire);
    if (cur != int(State::Idle)) {
        return;
    }
    g_target_sec.store(std::clamp(duration_sec, 5.0f, 120.0f), std::memory_order_relaxed);
    g_elapsed_sec.store(0.0f, std::memory_order_relaxed);
    g_frames_recorded.store(0, std::memory_order_relaxed);
    g_stop_requested.store(false, std::memory_order_relaxed);
    g_state.store(int(State::ArmedWaitClose), std::memory_order_release);
    BbOverlay::ShowToast(
        BbSettings::MenuText("Frametime trace armed (30s) — close Insert and play!",
                             "Запись фреймтайма (30с) готова — закрой Insert и беги!"),
        3.5f);
}

void StopEarly() {
    const int cur = g_state.load(std::memory_order_acquire);
    if (cur == int(State::ArmedWaitClose) || cur == int(State::Gracing)) {
        g_state.store(int(State::Idle), std::memory_order_release);
        BbOverlay::ShowToast(BbSettings::MenuText("Frametime trace cancelled",
                                                  "Запись фреймтайма отменена"),
                             2.0f);
    } else if (cur == int(State::Recording)) {
        g_stop_requested.store(true, std::memory_order_release);
    }
}

bool Active() noexcept {
    if (g_state.load(std::memory_order_relaxed) != int(State::Idle)) {
        return true;
    }
    static const bool has_env_trace = []() noexcept {
        const char* env = std::getenv("BB_TRACE_FRAMES");
        return env && env[0] != '\0';
    }();
    return has_env_trace && !g_env_auto_fired;
}

void NotePresentTimingSupport(bool active) noexcept {
    g_hw_present_timing_seen.store(active, std::memory_order_relaxed);
}

bool ShouldRequestPresentTiming() noexcept {
    return g_state.load(std::memory_order_relaxed) == int(State::Recording);
}

bool ShouldDrainPresentTiming() noexcept {
    const int st = g_state.load(std::memory_order_relaxed);
    return st == int(State::Recording) || st == int(State::Draining);
}

void OnFramePresented(const FrameRecord& rec, const Meta& meta, bool menu_open) {
    g_hw_present_timing_seen.store(meta.present_timing_active, std::memory_order_relaxed);

    // Optional headless/CLI auto-capture: BB_TRACE_FRAMES=<seconds> starts automatically once
    // steady gameplay (draws >= 80) has run for 3 seconds.
    if (!g_env_checked) {
        g_env_checked = true;
        if (const char* env = std::getenv("BB_TRACE_FRAMES"); env && env[0] != '\0') {
            const float sec = std::strtof(env, nullptr);
            if (sec >= 1.0f) {
                g_env_auto_sec = std::clamp(sec, 5.0f, 120.0f);
            }
        }
    }
    if (g_env_auto_sec > 0.0f && !g_env_auto_fired &&
        g_state.load(std::memory_order_relaxed) == int(State::Idle)) {
        if (rec.draws >= 80 && !menu_open) {
            if (g_env_gameplay_since_ns == 0) {
                g_env_gameplay_since_ns = rec.present_ts_ns;
            } else if (rec.present_ts_ns >= g_env_gameplay_since_ns + 3'000'000'000ull) {
                g_env_auto_fired = true;
                g_target_sec.store(g_env_auto_sec, std::memory_order_relaxed);
                g_elapsed_sec.store(0.0f, std::memory_order_relaxed);
                g_frames_recorded.store(0, std::memory_order_relaxed);
                g_frames.clear();
                g_frames.reserve(12000);
                g_pid_to_index.clear();
                g_pid_to_index.reserve(12000);
                g_bg_accum.Reset();
                g_record_start_ns = rec.present_ts_ns;
                g_active_meta = meta;
                g_start_location = BbGuestHooks::CurrentLocationLabel() + BbGuestHooks::CurrentLocationTelemetrySuffix();
                g_state.store(int(State::Recording), std::memory_order_release);
                std::printf("[FrameTrace] Auto-recording %.0fs trace (BB_TRACE_FRAMES)...\n",
                            double(g_env_auto_sec));
                std::fflush(stdout);
            }
        } else {
            g_env_gameplay_since_ns = 0;
        }
    }

    const int st = g_state.load(std::memory_order_acquire);
    if (st == int(State::Idle)) {
        return;
    }
    if (st == int(State::ArmedWaitClose)) {
        if (!menu_open) {
            g_grace_start_ns = rec.present_ts_ns;
            g_state.store(int(State::Gracing), std::memory_order_release);
        }
        return;
    }
    if (st == int(State::Gracing)) {
        if (menu_open) {
            g_state.store(int(State::ArmedWaitClose), std::memory_order_release);
            return;
        }
        if (rec.present_ts_ns >= g_grace_start_ns + 500'000'000ull) {
            g_frames.clear();
            g_frames.reserve(12000);
            g_pid_to_index.clear();
            g_pid_to_index.reserve(12000);
            g_bg_accum.Reset();
            g_record_start_ns = rec.present_ts_ns;
            g_active_meta = meta;
            g_start_location =
                BbGuestHooks::CurrentLocationLabel() + BbGuestHooks::CurrentLocationTelemetrySuffix();
            g_frames_recorded.store(0, std::memory_order_relaxed);
            g_elapsed_sec.store(0.0f, std::memory_order_relaxed);
            g_state.store(int(State::Recording), std::memory_order_release);
            BbOverlay::ShowToast(
                BbSettings::MenuText("Recording 30s frametime trace...",
                                     "Идёт запись 30с трейса фреймтайма..."),
                2.5f);
        }
        return;
    }
    if (st == int(State::Draining)) {
        if (g_drain_frames_left == 0 || --g_drain_frames_left == 0) {
            FinalizeAndLaunchWriter();
        }
        return;
    }

    // State::Recording
    const u32 idx = u32(g_frames.size());
    StoredFrame sf{};
    sf.rec = rec;
    g_frames.push_back(sf);
    g_bg_accum.Sample();
    if (rec.timing_present_id != 0) {
        g_pid_to_index[rec.timing_present_id] = idx;
    }
    g_frames_recorded.store(idx + 1u, std::memory_order_relaxed);
    const float elapsed =
        rec.present_ts_ns >= g_record_start_ns
            ? float(double(rec.present_ts_ns - g_record_start_ns) / 1e9)
            : 0.0f;
    g_elapsed_sec.store(elapsed, std::memory_order_relaxed);

    const float target = g_target_sec.load(std::memory_order_relaxed);
    if (g_stop_requested.load(std::memory_order_acquire) || elapsed >= target ||
        g_frames.size() >= 60000u) {
        g_active_meta = meta;
        if (meta.present_timing_active) {
            g_drain_frames_left = 8u;
            g_state.store(int(State::Draining), std::memory_order_release);
        } else {
            FinalizeAndLaunchWriter();
        }
    }
}

void OnPresentTimingsDrained(std::span<const Vulkan::PresentTimingSample> samples) {
    if (samples.empty() || g_pid_to_index.empty()) {
        return;
    }
    for (const auto& s : samples) {
        if (s.present_id == 0) {
            continue;
        }
        const auto it = g_pid_to_index.find(s.present_id);
        if (it == g_pid_to_index.end()) {
            continue;
        }
        auto& sf = g_frames[it->second];
        if (s.queue_end_ns != 0) {
            sf.hw_queue_end_ns = s.queue_end_ns;
        }
        if (s.dequeued_ns != 0) {
            sf.hw_dequeued_ns = s.dequeued_ns;
        }
        const u64 disp_ns =
            s.first_pixel_out_ns != 0 ? s.first_pixel_out_ns : s.first_pixel_vis_ns;
        if (disp_ns != 0) {
            sf.hw_display_ns = disp_ns;
        }
        if (s.same_clock_as_host) {
            sf.hw_same_clock = true;
        }
        sf.has_hw_timing =
            (sf.hw_display_ns != 0 || sf.hw_queue_end_ns != 0 || sf.hw_dequeued_ns != 0);
    }
}

UiStatus GetUiStatus() {
    UiStatus u{};
    u.state = static_cast<State>(g_state.load(std::memory_order_acquire));
    u.elapsed_sec = g_elapsed_sec.load(std::memory_order_relaxed);
    u.target_sec = g_target_sec.load(std::memory_order_relaxed);
    u.frames_recorded = g_frames_recorded.load(std::memory_order_relaxed);
    u.hw_present_timing = g_hw_present_timing_seen.load(std::memory_order_relaxed);
    {
        std::scoped_lock lk{g_status_mutex};
        u.last_saved_file = g_last_saved_file;
        u.last_summary = g_last_summary;
    }
    return u;
}

void Shutdown() {
    const int st = g_state.load(std::memory_order_acquire);
    if (st == int(State::Recording) || st == int(State::Draining)) {
        FinalizeAndLaunchWriter();
    } else {
        g_state.store(int(State::Idle), std::memory_order_release);
    }
    std::scoped_lock lk{g_writer_mutex};
    JoinWriterLocked();
}

} // namespace BbFrameTrace

// SPDX-License-Identifier: GPL-2.0-or-later
// bb_hitch.log V2: zero-hot-path-I/O async hitch telemetry, deterministic root-cause classifier,
// wall-clock timestamps, per-session rotation (bb_hitch.log -> bb_hitch.prev.log), and exit summary.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#ifdef __linux__
#include <pthread.h>
#endif

namespace BbHitchLog {

enum class HitchCause : std::uint8_t {
    Unknown = 0,
    PsoSync,
    SpvSync,
    VramGc,
    TexStream,
    GpuSpike,
    WsiAcquire,
    PresentStall,
    GxWait,
    OsPreempt,
    CpuGame,
    CsmRebuild,
    Readback,
    Unfocused,
    Loading,
    kCount,
};

constexpr const char* CauseName(HitchCause c) noexcept {
    switch (c) {
    case HitchCause::PsoSync: return "PSO_SYNC";
    case HitchCause::SpvSync: return "SPV_SYNC";
    case HitchCause::VramGc: return "VRAM_GC";
    case HitchCause::TexStream: return "TEX_STREAM";
    case HitchCause::GpuSpike: return "GPU_SPIKE";
    case HitchCause::WsiAcquire: return "WSI_ACQUIRE";
    case HitchCause::PresentStall: return "PRESENT_STALL";
    case HitchCause::GxWait: return "GX_WAIT";
    case HitchCause::OsPreempt: return "OS_PREEMPT";
    case HitchCause::CpuGame: return "CPU1_GAME";
    case HitchCause::CsmRebuild: return "CSM_REBUILD";
    case HitchCause::Readback: return "GPU_READBACK";
    case HitchCause::Unfocused: return "UNFOCUSED";
    case HitchCause::Loading: return "LOADING";
    case HitchCause::Unknown:
    case HitchCause::kCount:
    default: return "UNKNOWN";
    }
}

struct FrameHitchMetrics {
    double wall_ms = 0.0;
    double main_cpu_ms = 0.0;
    double main_wait_ms = 0.0;
    double gnm_wait_ms = 0.0;
    double spv_ms = 0.0;
    double pso_ms = 0.0;
    double gpu_wait_ms = 0.0;
    double gpu_busy_ms = 0.0;
    double acq_ms = 0.0;
    double pres_ms = 0.0;
    std::uint64_t spv_cnt = 0;
    std::uint64_t pso_cnt = 0;
    std::uint64_t pso_inflight = 0;
    std::uint64_t gc_freed = 0;
    std::uint64_t tex_cnt = 0;
    double tex_mib = 0.0;
    std::uint64_t rdbk = 0;
    std::uint64_t csm_fallbacks = 0;
    std::uint64_t csm_builds = 0;
    bool focused = true;
    bool loading = false;
};

inline HitchCause ClassifyFrameHitch(const FrameHitchMetrics& m) noexcept {
    if (!m.focused) {
        return HitchCause::Unfocused;
    }
    if (m.loading) {
        return HitchCause::Loading;
    }
    if (m.pso_cnt > 0 && (m.pso_ms >= 3.0 || m.pso_ms >= m.wall_ms * 0.25)) {
        return HitchCause::PsoSync;
    }
    if (m.spv_cnt > 0 && (m.spv_ms >= 3.0 || m.spv_ms >= m.wall_ms * 0.25)) {
        return HitchCause::SpvSync;
    }
    if (m.gc_freed >= 16) {
        return HitchCause::VramGc;
    }
    if (m.acq_ms >= 6.0 && m.acq_ms >= m.wall_ms * 0.30) {
        return HitchCause::WsiAcquire;
    }
    if (m.pres_ms >= 6.0 && m.pres_ms >= m.wall_ms * 0.30) {
        return HitchCause::PresentStall;
    }
    if (m.rdbk >= 2 && m.gpu_wait_ms >= 4.0) {
        return HitchCause::Readback;
    }
    if (m.gpu_wait_ms >= 6.0 &&
        (m.gpu_wait_ms >= m.wall_ms * 0.35 || m.gpu_busy_ms >= m.wall_ms * 0.50)) {
        return HitchCause::GpuSpike;
    }
    if ((m.tex_cnt >= 8 || m.tex_mib >= 4.0) &&
        (m.main_wait_ms >= m.wall_ms * 0.25 || m.gpu_wait_ms >= 2.0 || m.tex_mib >= 12.0)) {
        return HitchCause::TexStream;
    }
    if ((m.csm_fallbacks > 0 || m.csm_builds >= 4) && m.main_cpu_ms >= 6.0) {
        return HitchCause::CsmRebuild;
    }
    if (m.gnm_wait_ms >= 6.0 && m.gnm_wait_ms >= m.wall_ms * 0.30) {
        return HitchCause::GxWait;
    }
    if (m.main_cpu_ms >= m.wall_ms * 0.55) {
        return HitchCause::CpuGame;
    }
    if (m.main_wait_ms >= m.wall_ms * 0.55) {
        return HitchCause::OsPreempt;
    }
    if (m.gpu_busy_ms >= m.wall_ms * 0.60) {
        return HitchCause::GpuSpike;
    }
    return HitchCause::Unknown;
}

struct PresentHitchMetrics {
    double dt_ms = 0.0;
    double wait_q_ms = 0.0;
    double w_sub_ms = 0.0;
    double w_ren_ms = 0.0;
    double pace_ms = 0.0;
    double pace_over_ms = 0.0;
    double acq_ms = 0.0;
    double pres_ms = 0.0;
    double rec_ms = 0.0;
    double flush_ms = 0.0;
    double main_ms = 0.0;
    double gnm_ms = 0.0;
    double sb_ms = 0.0;
    double gpu_busy_ms = 0.0;
    std::uint64_t pso_cnt = 0;
    std::uint64_t spv_cnt = 0;
    std::uint64_t gc_freed = 0;
    std::uint64_t tex_cnt = 0;
    double tex_mib = 0.0;
    std::uint64_t csm_fallbacks = 0;
    bool focused = true;
    bool loading = false;
};

inline HitchCause ClassifyPresentHitch(const PresentHitchMetrics& m) noexcept {
    if (!m.focused) {
        return HitchCause::Unfocused;
    }
    if (m.loading) {
        return HitchCause::Loading;
    }
    if (m.pso_cnt > 0) {
        return HitchCause::PsoSync;
    }
    if (m.spv_cnt > 0) {
        return HitchCause::SpvSync;
    }
    if (m.gc_freed >= 16) {
        return HitchCause::VramGc;
    }
    if (m.pres_ms >= 5.0 && m.pres_ms >= m.dt_ms * 0.25) {
        return HitchCause::PresentStall;
    }
    if (m.acq_ms >= 5.0 && m.acq_ms >= m.dt_ms * 0.25) {
        return HitchCause::WsiAcquire;
    }
    if (m.pace_over_ms >= 3.0 && m.pace_over_ms >= m.dt_ms * 0.20) {
        return HitchCause::OsPreempt;
    }
    if (m.w_ren_ms >= 5.0 && (m.w_ren_ms >= m.dt_ms * 0.30 || m.gpu_busy_ms >= m.dt_ms * 0.55)) {
        return HitchCause::GpuSpike;
    }
    if (m.tex_cnt >= 8 || m.tex_mib >= 4.0) {
        return HitchCause::TexStream;
    }
    if (m.csm_fallbacks > 0) {
        return HitchCause::CsmRebuild;
    }
    if (m.wait_q_ms >= m.dt_ms * 0.45 &&
        (m.main_ms >= m.dt_ms * 0.65 || m.gnm_ms >= m.dt_ms * 0.65 || m.sb_ms >= m.dt_ms * 0.65)) {
        return HitchCause::CpuGame;
    }
    if (m.rec_ms >= 5.0 || m.flush_ms >= 5.0) {
        return HitchCause::PresentStall;
    }
    if (m.wait_q_ms >= m.dt_ms * 0.45) {
        return HitchCause::OsPreempt;
    }
    return HitchCause::Unknown;
}

/// Compact 4-sample ring storing recent frame durations (ms) to expose whether a hitch was
/// isolated (`prev=[11.1,11.1,11.1,11.2]`) or part of a sustained stutter burst.
struct RecentDtRing {
    static constexpr std::size_t kCap = 4;
    std::array<float, kCap> vals{};
    std::size_t count = 0;
    std::size_t head = 0;

    void Reset() noexcept {
        vals.fill(0.0f);
        count = 0;
        head = 0;
    }

    void Push(float ms) noexcept {
        vals[head] = ms;
        head = (head + 1u) % kCap;
        if (count < kCap) {
            ++count;
        }
    }

    void Format(char* out, std::size_t cap) const noexcept {
        if (!out || cap == 0) {
            return;
        }
        if (count == 0) {
            out[0] = '\0';
            return;
        }
        int pos = std::snprintf(out, cap, " prev=[");
        const std::size_t start = (count == kCap) ? head : 0u;
        for (std::size_t i = 0; i < count && pos > 0 && std::size_t(pos) + 12 < cap; ++i) {
            const float v = vals[(start + i) % kCap];
            pos += std::snprintf(out + pos, cap - std::size_t(pos), "%s%.1f", i ? "," : "",
                                 static_cast<double>(v));
        }
        if (pos > 0 && std::size_t(pos) + 2 <= cap) {
            out[pos++] = ']';
            out[pos] = '\0';
        }
    }
};

inline void FormatLocalTimeMs(char (&out)[16]) noexcept {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto raw_ms = duration_cast<milliseconds>(now.time_since_epoch()).count();
    const unsigned ms = static_cast<unsigned>(((raw_ms % 1000) + 1000) % 1000);
    const std::time_t tt = system_clock::to_time_t(now);
    std::tm tm_local{};
#ifdef _WIN32
    localtime_s(&tm_local, &tt);
#else
    localtime_r(&tt, &tm_local);
#endif
    const unsigned h = static_cast<unsigned>(std::clamp(tm_local.tm_hour, 0, 23));
    const unsigned m = static_cast<unsigned>(std::clamp(tm_local.tm_min, 0, 59));
    const unsigned s = static_cast<unsigned>(std::clamp(tm_local.tm_sec, 0, 60));
    std::snprintf(out, sizeof(out), "%02u:%02u:%02u.%03u", h, m, s, ms);
}

inline void FormatLocalDateTime(char (&out)[32]) noexcept {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const std::time_t tt = system_clock::to_time_t(now);
    std::tm tm_local{};
#ifdef _WIN32
    localtime_s(&tm_local, &tt);
#else
    localtime_r(&tt, &tm_local);
#endif
    if (std::strftime(out, sizeof(out), "%Y-%m-%d %H:%M:%S", &tm_local) == 0) {
        std::snprintf(out, sizeof(out), "1970-01-01 00:00:00");
    }
}

namespace Detail {

class AsyncHitchWriter {
public:
    static constexpr std::size_t kRingSize = 256;
    static constexpr std::size_t kMaxLine = 1152;

    struct Slot {
        std::uint16_t len = 0;
        bool also_stdout = true;
        char text[kMaxLine];
    };

    static AsyncHitchWriter& Instance() {
        static AsyncHitchWriter inst;
        return inst;
    }

    void SetLogDirForTest(const std::string& dir, bool echo_stdout = false) {
        std::scoped_lock lk{mtx_};
        log_dir_ = dir;
        echo_stdout_ = echo_stdout;
    }

    void ConfigureSession(const std::string& header_details) {
        char dt_buf[32]{};
        FormatLocalDateTime(dt_buf);
        char line[kMaxLine];
        const int n = std::snprintf(line, sizeof(line), "=== BB-HITCH session start (%s) | %s ===\n",
                                    dt_buf, header_details.c_str());
        if (n <= 0) {
            return;
        }
        std::scoped_lock lk{mtx_};
        if (session_header_written_) {
            return;
        }
        session_header_written_ = true;
        EnsureStartedLocked();
        EnqueueRawLocked(line, std::min<std::size_t>(static_cast<std::size_t>(n), sizeof(line) - 1),
                         false, false);
        cv_.notify_one();
    }

    void RecordGameplayHitch(HitchCause cause, double ms, std::uint32_t frame, const char* loc) {
        const auto idx = static_cast<std::size_t>(cause);
        const std::uint64_t cur_us =
            ms > 0.0 ? static_cast<std::uint64_t>(ms * 1000.0 + 0.5) : 0ull;
        char ts[16]{};
        FormatLocalTimeMs(ts);
        std::scoped_lock lk{stats_mtx_};
        // Deduplicate paired [FRAME] + [PRESENT] records emitted for the same stutter frame so
        // the summary counts unique gameplay stutters while upgrading Unknown -> concrete cause.
        if (has_last_frame_ && frame == last_recorded_frame_) {
            if (last_recorded_cause_ == HitchCause::Unknown && cause != HitchCause::Unknown) {
                const auto prev_idx = static_cast<std::size_t>(last_recorded_cause_);
                if (prev_idx < static_cast<std::size_t>(HitchCause::kCount) &&
                    cause_counts_[prev_idx].load(std::memory_order_relaxed) > 0) {
                    cause_counts_[prev_idx].fetch_sub(1, std::memory_order_relaxed);
                }
                if (idx < static_cast<std::size_t>(HitchCause::kCount)) {
                    cause_counts_[idx].fetch_add(1, std::memory_order_relaxed);
                }
                last_recorded_cause_ = cause;
            }
        } else {
            has_last_frame_ = true;
            last_recorded_frame_ = frame;
            last_recorded_cause_ = cause;
            if (idx < static_cast<std::size_t>(HitchCause::kCount)) {
                cause_counts_[idx].fetch_add(1, std::memory_order_relaxed);
            }
            gameplay_hitches_.fetch_add(1, std::memory_order_relaxed);
        }
        if (cur_us > worst_us_.load(std::memory_order_relaxed)) {
            worst_us_.store(cur_us, std::memory_order_relaxed);
            worst_cause_ = cause;
            worst_frame_ = frame;
            worst_loc_ = (loc && *loc) ? loc : "Unknown";
            worst_ts_ = ts;
        } else if (cur_us == worst_us_.load(std::memory_order_relaxed) &&
                   worst_cause_ == HitchCause::Unknown && cause != HitchCause::Unknown) {
            worst_cause_ = cause;
        }
    }

    void RecordSubEvent(HitchCause cause) noexcept {
        if (cause == HitchCause::PsoSync) {
            sub_pso_sync_.fetch_add(1, std::memory_order_relaxed);
        } else if (cause == HitchCause::SpvSync) {
            sub_spv_sync_.fetch_add(1, std::memory_order_relaxed);
        } else if (cause == HitchCause::GxWait) {
            sub_gx_wait_.fetch_add(1, std::memory_order_relaxed);
        }
    }

    void RecordIgnoredNonGameplay() noexcept {
        ignored_non_gameplay_.fetch_add(1, std::memory_order_relaxed);
    }

    void LogFormatted(const char* text, std::size_t len) {
        if (!text || len == 0) {
            return;
        }
        // Detect sub-event tags automatically for the session summary.
        if (std::strstr(text, "[PSO-SYNC]") || std::strstr(text, "[PSO-WAIT]") ||
            std::strstr(text, "[CS-SYNC]")) {
            RecordSubEvent(HitchCause::PsoSync);
        } else if (std::strstr(text, "[SPV-SYNC]")) {
            RecordSubEvent(HitchCause::SpvSync);
        } else if (std::strstr(text, "[GX-WAIT]")) {
            RecordSubEvent(HitchCause::GxWait);
        }

        std::scoped_lock lk{mtx_};
        if (shutting_down_) {
            return;
        }
        EnsureStartedLocked();
        if (!session_header_written_) {
            session_header_written_ = true;
            char dt_buf[32]{};
            FormatLocalDateTime(dt_buf);
            char hdr[160];
            const int hn =
                std::snprintf(hdr, sizeof(hdr), "=== BB-HITCH session start (%s) ===\n", dt_buf);
            if (hn > 0) {
                EnqueueRawLocked(hdr, static_cast<std::size_t>(hn), false, false);
            }
        }
        EnqueueRawLocked(text, len, true, echo_stdout_);
        cv_.notify_one();
    }

    void FlushAndSummarize() {
        std::unique_lock lk{mtx_};
        if (!started_ || summary_written_) {
            return;
        }
        summary_written_ = true;

        const std::uint64_t total_gp = gameplay_hitches_.load(std::memory_order_relaxed);
        const std::uint64_t ignored = ignored_non_gameplay_.load(std::memory_order_relaxed);
        const std::uint64_t sub_pso = sub_pso_sync_.load(std::memory_order_relaxed);
        const std::uint64_t sub_spv = sub_spv_sync_.load(std::memory_order_relaxed);
        const std::uint64_t sub_gx = sub_gx_wait_.load(std::memory_order_relaxed);

        char breakdown[512];
        breakdown[0] = '\0';
        int bpos = 0;
        bool any_cause = false;
        for (std::size_t i = 0; i < static_cast<std::size_t>(HitchCause::kCount); ++i) {
            const std::uint64_t cnt = cause_counts_[i].load(std::memory_order_relaxed);
            if (cnt == 0) {
                continue;
            }
            bpos += std::snprintf(breakdown + bpos, sizeof(breakdown) - std::size_t(bpos),
                                  "%s%s=%llu", any_cause ? ", " : "",
                                  CauseName(static_cast<HitchCause>(i)),
                                  static_cast<unsigned long long>(cnt));
            any_cause = true;
            if (bpos >= int(sizeof(breakdown)) - 48) {
                break;
            }
        }

        char line1[kMaxLine];
        int n1 = 0;
        if (any_cause) {
            n1 = std::snprintf(line1, sizeof(line1),
                               "=== BB-HITCH session summary ===\n"
                               "Gameplay hitches: %llu (%s) | Ignored (loading/unfocused): %llu | "
                               "Sub-events: pso_sync=%llu spv_sync=%llu gx_wait=%llu\n",
                               static_cast<unsigned long long>(total_gp), breakdown,
                               static_cast<unsigned long long>(ignored),
                               static_cast<unsigned long long>(sub_pso),
                               static_cast<unsigned long long>(sub_spv),
                               static_cast<unsigned long long>(sub_gx));
        } else {
            n1 = std::snprintf(line1, sizeof(line1),
                               "=== BB-HITCH session summary ===\n"
                               "Gameplay hitches: %llu | Ignored (loading/unfocused): %llu | "
                               "Sub-events: pso_sync=%llu spv_sync=%llu gx_wait=%llu\n",
                               static_cast<unsigned long long>(total_gp),
                               static_cast<unsigned long long>(ignored),
                               static_cast<unsigned long long>(sub_pso),
                               static_cast<unsigned long long>(sub_spv),
                               static_cast<unsigned long long>(sub_gx));
        }
        if (n1 > 0) {
            EnqueueRawLocked(line1, std::min<std::size_t>(static_cast<std::size_t>(n1), sizeof(line1) - 1),
                             false, false);
        }

        double w_ms = 0.0;
        HitchCause w_cause = HitchCause::Unknown;
        std::uint32_t w_frame = 0;
        std::string w_loc, w_ts;
        {
            std::scoped_lock slk{stats_mtx_};
            w_ms = double(worst_us_.load(std::memory_order_relaxed)) / 1000.0;
            w_cause = worst_cause_;
            w_frame = worst_frame_;
            w_loc = worst_loc_;
            w_ts = worst_ts_;
        }
        if (w_ms > 0.0) {
            char line2[kMaxLine];
            const int n2 = std::snprintf(
                line2, sizeof(line2),
                "Worst gameplay hitch: %.2f ms [cause=%s] frame=%u loc=\"%s\" at %s\n", w_ms,
                CauseName(w_cause), w_frame, w_loc.c_str(), w_ts.c_str());
            if (n2 > 0) {
                EnqueueRawLocked(
                    line2, std::min<std::size_t>(static_cast<std::size_t>(n2), sizeof(line2) - 1),
                    false, false);
            }
        }

        shutting_down_ = true;
        cv_.notify_one();
        // Bound wait so shutdown never hangs even if the filesystem stalls.
        const bool finished =
            done_cv_.wait_for(lk, std::chrono::milliseconds(300), [this] { return worker_done_; });
        if (worker_.joinable()) {
            std::thread t = std::move(worker_);
            lk.unlock();
            if (t.joinable()) {
                if (finished) {
                    t.join();
                } else {
                    t.detach();
                }
            }
        }
    }

    void ResetForTest() {
        FlushAndSummarize();
        std::scoped_lock lk{mtx_};
        head_ = tail_ = count_ = 0;
        dropped_ = 0;
        started_ = false;
        shutting_down_ = false;
        worker_done_ = false;
        session_header_written_ = false;
        summary_written_ = false;
        for (auto& c : cause_counts_) {
            c.store(0, std::memory_order_relaxed);
        }
        gameplay_hitches_.store(0, std::memory_order_relaxed);
        ignored_non_gameplay_.store(0, std::memory_order_relaxed);
        sub_pso_sync_.store(0, std::memory_order_relaxed);
        sub_spv_sync_.store(0, std::memory_order_relaxed);
        sub_gx_wait_.store(0, std::memory_order_relaxed);
        {
            std::scoped_lock slk{stats_mtx_};
            worst_us_.store(0, std::memory_order_relaxed);
            worst_cause_ = HitchCause::Unknown;
            worst_frame_ = 0;
            worst_loc_.clear();
            worst_ts_.clear();
            has_last_frame_ = false;
            last_recorded_frame_ = 0;
            last_recorded_cause_ = HitchCause::Unknown;
        }
    }

private:
    AsyncHitchWriter() = default;
    ~AsyncHitchWriter() {
        FlushAndSummarize();
    }

    void EnsureStartedLocked() {
        if (started_) {
            return;
        }
        if (!ring_) {
            ring_ = std::make_unique<Slot[]>(kRingSize);
        }
        started_ = true;
        worker_done_ = false;
        worker_ = std::thread([this] { WorkerLoop(); });
    }

    void EnqueueRawLocked(const char* text, std::size_t len, bool prepend_ts, bool also_stdout) {
        if (count_ >= kRingSize) {
            ++dropped_;
            return;
        }
        Slot& s = ring_[tail_];
        s.also_stdout = also_stdout;
        std::size_t dst = 0;
        if (prepend_ts) {
            char ts[16]{};
            FormatLocalTimeMs(ts);
            const int tn = std::snprintf(s.text, kMaxLine, "[%s] ", ts);
            if (tn > 0) {
                dst = static_cast<std::size_t>(tn);
            }
        }
        const std::size_t copy_n = std::min<std::size_t>(len, kMaxLine - 1u - dst);
        std::memcpy(s.text + dst, text, copy_n);
        dst += copy_n;
        s.text[dst] = '\0';
        s.len = static_cast<std::uint16_t>(dst);
        tail_ = (tail_ + 1u) % kRingSize;
        ++count_;
    }

    std::FILE* OpenRotatedFile(const std::string& dir) noexcept {
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        const std::time_t now_t = std::time(nullptr);
        std::tm tm_now{};
#ifdef _WIN32
        localtime_s(&tm_now, &now_t);
#else
        localtime_r(&now_t, &tm_now);
#endif
        char stamp[32];
        std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tm_now);
        std::filesystem::path cur = std::filesystem::path(dir) / (std::string{"bb_hitch_"} + stamp + ".log");
        for (int suffix = 2; std::filesystem::exists(cur, ec) && suffix < 1000; ++suffix) {
            cur = std::filesystem::path(dir) /
                  (std::string{"bb_hitch_"} + stamp + "_" + std::to_string(suffix) + ".log");
        }
        const std::string path_str = cur.string();
        return std::fopen(path_str.c_str(), "wb");
    }

    void WorkerLoop() {
#ifdef __linux__
        pthread_setname_np(pthread_self(), "bb:HitchLog");
#endif
        std::FILE* fp = nullptr;
        bool open_tried = false;
        std::array<Slot, 32> batch{};

        for (;;) {
            std::size_t n_batch = 0;
            std::uint64_t dropped_snap = 0;
            std::string dir_copy;
            bool exit_after = false;

            {
                std::unique_lock lk{mtx_};
                cv_.wait_for(lk, std::chrono::milliseconds(250),
                             [this] { return count_ > 0 || shutting_down_; });
                while (count_ > 0 && n_batch < batch.size()) {
                    batch[n_batch++] = ring_[head_];
                    head_ = (head_ + 1u) % kRingSize;
                    --count_;
                }
                dropped_snap = dropped_;
                dropped_ = 0;
                dir_copy = log_dir_;
                exit_after = shutting_down_ && count_ == 0;
            }

            if (n_batch > 0 || dropped_snap > 0) {
                if (!open_tried) {
                    open_tried = true;
                    fp = OpenRotatedFile(dir_copy);
                }
                bool wrote_stdout = false;
                for (std::size_t i = 0; i < n_batch; ++i) {
                    if (batch[i].also_stdout) {
                        std::fwrite(batch[i].text, 1, batch[i].len, stdout);
                        wrote_stdout = true;
                    }
                    if (fp) {
                        std::fwrite(batch[i].text, 1, batch[i].len, fp);
                    }
                }
                if (dropped_snap > 0 && fp) {
                    std::fprintf(fp, "[BB-HITCH] (dropped %llu lines during burst)\n",
                                 static_cast<unsigned long long>(dropped_snap));
                }
                if (wrote_stdout) {
                    std::fflush(stdout);
                }
                if (fp) {
                    std::fflush(fp);
                }
            }

            if (exit_after) {
                break;
            }
        }

        if (fp) {
            std::fflush(fp);
            std::fclose(fp);
        }
        {
            std::scoped_lock lk{mtx_};
            worker_done_ = true;
        }
        done_cv_.notify_all();
    }

    std::mutex mtx_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    std::unique_ptr<Slot[]> ring_;
    std::size_t head_ = 0;
    std::size_t tail_ = 0;
    std::size_t count_ = 0;
    std::uint64_t dropped_ = 0;
    std::string log_dir_{"logs"};
    bool echo_stdout_ = true;
    bool started_ = false;
    bool shutting_down_ = false;
    bool worker_done_ = false;
    bool session_header_written_ = false;
    bool summary_written_ = false;
    std::thread worker_;

    std::array<std::atomic<std::uint64_t>, static_cast<std::size_t>(HitchCause::kCount)>
        cause_counts_{};
    std::atomic<std::uint64_t> gameplay_hitches_{0};
    std::atomic<std::uint64_t> ignored_non_gameplay_{0};
    std::atomic<std::uint64_t> sub_pso_sync_{0};
    std::atomic<std::uint64_t> sub_spv_sync_{0};
    std::atomic<std::uint64_t> sub_gx_wait_{0};

    std::mutex stats_mtx_;
    std::atomic<std::uint64_t> worst_us_{0};
    HitchCause worst_cause_ = HitchCause::Unknown;
    std::uint32_t worst_frame_ = 0;
    std::string worst_loc_;
    std::string worst_ts_;
    bool has_last_frame_ = false;
    std::uint32_t last_recorded_frame_ = 0;
    HitchCause last_recorded_cause_ = HitchCause::Unknown;
};

} // namespace Detail

inline void ConfigureSession(const std::string& header_details) {
    Detail::AsyncHitchWriter::Instance().ConfigureSession(header_details);
}

inline void LogLine(const char* text, std::size_t len) {
    Detail::AsyncHitchWriter::Instance().LogFormatted(text, len);
}

inline void RecordGameplayHitch(HitchCause cause, double ms, std::uint32_t frame, const char* loc) {
    Detail::AsyncHitchWriter::Instance().RecordGameplayHitch(cause, ms, frame, loc);
}

inline void RecordIgnoredNonGameplay() noexcept {
    Detail::AsyncHitchWriter::Instance().RecordIgnoredNonGameplay();
}

inline void FlushAndSummarize() {
    Detail::AsyncHitchWriter::Instance().FlushAndSummarize();
}

inline void SetLogDirForTest(const std::string& dir, bool echo_stdout = false) {
    Detail::AsyncHitchWriter::Instance().SetLogDirForTest(dir, echo_stdout);
}

inline void ResetForTest() {
    Detail::AsyncHitchWriter::Instance().ResetForTest();
}

} // namespace BbHitchLog

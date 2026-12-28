// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: BB_GPU_PROFILE=1 — GPU time per render pass, dispatch and upscaler run. A timestamp is
// written where each of them starts (and at the frame end); the time to the next timestamp is
// charged to its label, barriers and copies recorded in between included. Results are read four
// frames later and printed every 5 s: GPU ms per frame by label.

#pragma once

#include <array>
#include <chrono>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;

/// Builds a collision-free 64-bit `GpuProfiler::Mark` key incorporating active `(width, height,
/// extra)` so live resolution or quality switches (e.g. DLSS proxy <-> Native, Standard <-> Ultra)
/// never freeze stale resolution labels from earlier frames.
[[nodiscard]] constexpr u64 MakeGpuProfilerResKey(u64 base_tag, u32 width, u32 height,
                                                  u32 extra = 0u) noexcept {
    // Mix `base_tag` before folding `(width, height, extra)` so adjacent base tags
    // (e.g. 0x9A71FE10..0x9A71FE14 in NativePostFX) never collide under XOR with small `extra`.
    u64 h = base_tag * 0x9E3779B97F4A7C15ULL;
    h ^= (static_cast<u64>(width & 0xFFFFu) << 32) |
         (static_cast<u64>(height & 0xFFFFu) << 16) |
         static_cast<u64>(extra & 0xFFFFu);
    h ^= h >> 30;
    h *= 0xBF58476D1CE4E5B9ULL;
    h ^= h >> 27;
    h *= 0x94D049BB133111EBULL;
    h ^= h >> 31;
    return h;
}
static_assert(MakeGpuProfilerResKey(0x9A71FE13ULL, 2560, 1440, 2) !=
                  MakeGpuProfilerResKey(0x9A71FE11ULL, 2560, 1440, 0),
              "MakeGpuProfilerResKey collision between Tonemap(fused) and DoF");
static_assert(MakeGpuProfilerResKey(0x9A71FE13ULL, 2560, 1440, 3) !=
                  MakeGpuProfilerResKey(0x9A71FE10ULL, 2560, 1440, 0),
              "MakeGpuProfilerResKey collision between Tonemap(bloom+fused) and MotionBlur");
static_assert(MakeGpuProfilerResKey(0x9A71FE13ULL, 2560, 1440, 1) !=
                  MakeGpuProfilerResKey(0x9A71FE12ULL, 2560, 1440, 0),
              "MakeGpuProfilerResKey collision between Tonemap(bloom) and Bloom+AutoExp");

class GpuProfiler {
public:
    /// The profiler when BB_GPU_PROFILE=1, else null.
    static GpuProfiler* Get() noexcept {
        return instance_ptr;
    }
    static void Init(const Instance& instance, Scheduler& scheduler);

    /// Starts a segment labelled `key`; `describe` names it the first time the key is seen.
    template <typename Describe>
    void Mark(u64 key, Describe&& describe) {
        if (!described.contains(key)) {
            described.emplace(key, describe());
        }
        WriteTimestamp(key);
    }

    /// Inline per-draw timestamp inside an active Dynamic Rendering pass (never breaks the pass).
    template <typename Describe>
    void MarkInline(u64 key, Describe&& describe) {
        if (key == current) {
            return;
        }
        if (!described.contains(key)) {
            described.emplace(key, describe());
        }
        WriteTimestampInline(key);
    }

    [[nodiscard]] bool PerDrawMode() const noexcept {
        return per_draw_mode;
    }

    /// One-click manual capture (thread-safe trigger from UI overlay -> logs/gpu_profile_dump_YYYYMMDD_HHMMSS.txt).
    static void RequestManualCapture(bool per_draw = true) noexcept;
    [[nodiscard]] static bool IsManualCaptureActive() noexcept;
    [[nodiscard]] static u32 GetLastManualLabelCount() noexcept;
    [[nodiscard]] static u32 GetLastManualDrawCount() noexcept;
    [[nodiscard]] static std::string GetLastManualDumpPath();

    /// The label of the open segment, for Resume after a nested segment (transfers).
    [[nodiscard]] u64 Current() const noexcept {
        return current;
    }
    /// Continues the segment of `key` (a label seen before) where a nested one ends.
    void Resume(u64 key) {
        WriteTimestamp(key);
    }

    /// Whether `other` is the scheduler it records into (the presenter has its own).
    [[nodiscard]] bool Records(const Scheduler* other) const noexcept {
        return other == &scheduler;
    }

    /// Block 5, Step 5.4: Zero-pass-break per-(VS, PS, WxH, MRTs) draw & vertex/index counter
    /// recorded only while GpuProfiler capture is active (exposes top shaders inside merged passes).
    void NoteDraw(u64 vs_hash, u64 ps_hash, u32 width, u32 height, u32 num_mrts, u64 vtx_instances);

    /// At the display pass: closes the frame's last segment, reads an old frame's results.
    void BeginFrame();
    static void OnFrame();

    /// Fast 1-cycle check: true only while F9 GPU HUD or BB_GPU_PROFILE / manual capture is active.
    [[nodiscard]] static bool IsHudOrProfilerActive() noexcept {
        return instance_ptr != nullptr || (stored_ptr != nullptr && stored_ptr->hud_enabled);
    }

    /// V7.3: Zero-RenderPass-break submission-boundary & per-pass GPU meter for the HUD.
    static void HudBeginSubmission(const Scheduler* sched);
    static void HudSetNextPassCat(const Scheduler* sched, u8 subcat);
    static void HudOnBeginRendering(const Scheduler* sched);
    static void HudOnSubPassChange(const Scheduler* sched, u8 subcat);
    static void HudMarkPass(const Scheduler* sched, u8 subcat);
    static void HudEndSubmission(const Scheduler* sched, u64 tick, bool is_frame_end);

private:
    GpuProfiler(const Instance& instance, Scheduler& scheduler);
    void StartCapture(bool per_draw = false);
    void StopCapture();
    void WriteTimestamp(u64 key);
    void WriteTimestampInline(u64 key);
    void Collect(u32 slice);
    void Print(bool to_file = false);
    [[nodiscard]] bool TryCollectHudSlice(u32 s);

    static constexpr u32 NumSlices = 4;
    static constexpr u32 SliceQueries = 4096;
    static constexpr u32 HudSlices = 8;
    static constexpr u32 HudSliceQueries = 2048;
    static inline GpuProfiler* instance_ptr = nullptr;
    static inline GpuProfiler* stored_ptr = nullptr;
    bool permanent = false;
    bool per_draw_mode = false;
    bool manual_dump_mode = false;
    bool hud_enabled = false;
    u64 seen_frames = 0;

    vk::Device device;
    Scheduler& scheduler;
    vk::UniqueQueryPool pool;
    vk::UniqueQueryPool hud_pool;
    double period_ns = 1.0;
    u32 slice = 0;
    std::array<std::vector<u64>, NumSlices> keys; ///< label of each timestamp but the last
    std::array<u32, NumSlices> used{};
    std::array<bool, NumSlices> pending{};
    u32 hud_slice = 0;
    bool hud_subm_open = false;
    bool hud_slice_blocked = false;
    bool hud_has_prev_end = false;
    u8 hud_cur_cat = 13; ///< BbStats::GpuSub_Comp_CopiesAndHle
    u8 hud_last_marked_cat = 0xFF;
    u64 hud_prev_end_stamp = 0;
    std::array<u32, HudSlices> hud_used{};
    std::array<std::array<u8, HudSliceQueries>, HudSlices> hud_cats{};
    std::array<u64, HudSlices> hud_last_tick{};
    std::array<bool, HudSlices> hud_pending{};
    std::unordered_map<u64, std::string> described;
    struct Total {
        double ms = 0;
        u64 segments = 0;
    };
    std::unordered_map<u64, Total> totals;
    struct DrawShaderStat {
        u64 vs_hash = 0;
        u64 ps_hash = 0;
        u32 width = 0;
        u32 height = 0;
        u32 num_mrts = 0;
        u64 draws = 0;
        u64 vtx_instances = 0;
    };
    std::unordered_map<u64, DrawShaderStat> draw_stats;
    u64 draw_frames = 0;
    static constexpr u64 SubmissionGapKey = 0x5B317ull; ///< Scheduler's "between submissions"
    std::vector<double> gaps;
    u64 frames = 0;
    u64 current = 0;
    std::chrono::steady_clock::time_point window = std::chrono::steady_clock::now();
};

} // namespace Vulkan

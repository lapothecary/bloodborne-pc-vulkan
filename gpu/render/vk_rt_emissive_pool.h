// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-2B (v1.3.9-beta): Unified Emissive Light Pool Manager (`VkRtEmissivePool`).
//
// Extracts glowing emissive triangles from `VkRtAccelManager`'s live 360-degree TLAS on GPU
// (`rt_emissive_mesh_extract.comp`), merges live 3D fire/torch sphere emitters from
// `FireHeatHazeTracker`, and builds a normalized GPU flux-weighted CDF
// (`rt_emissive_build_cdf.comp`) for immediate consumption by PT-2B `Emissive Lights` Debug View
// and PT-2C `ReSTIR DI`.
//
// Invariants:
//   - Strictly `0.00 ms` and `0 B` VRAM when inactive (lazy init; full `gpu_timeline` release).
//   - Zero `OpImageFetch` across all shaders (100% proxy-res DLSS/FSR/XeSS & HDR10 safe).
//   - Strictly preserves Descriptor Set Contract `0 -> 1 -> 2`.
//   - Zero CPU readback stalls (non-blocking 64 B header copy polled only after `IsFree(tick)`).
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "common/types.h"
#include "render/rt_accel_types.h"
#include "render/rt_emissive_types.h"
#include "render/vk_fire_heat_haze.h"
#include "upscale/vk_camera_motion.h"
#include "vulkan/vk_common.h"
#include <vk_mem_alloc.h>

namespace Vulkan {

class BindlessRegistry;
class Instance;
class PipelineCache;
class Scheduler;
class VkRtAccelManager;

class VkRtEmissivePool {
public:
    VkRtEmissivePool(const Instance& instance, Scheduler& scheduler, VkRtAccelManager& rt_accel,
                     BindlessRegistry* bindless = nullptr,
                     PipelineCache* pipeline_cache = nullptr);
    ~VkRtEmissivePool();

    VkRtEmissivePool(const VkRtEmissivePool&) = delete;
    VkRtEmissivePool& operator=(const VkRtEmissivePool&) = delete;

    /// True when the underlying RT acceleration manager supports HW RT.
    [[nodiscard]] bool IsHardwareSupported() const noexcept;

    /// True when any consumer (PT-2B Emissive Debug View, PT-2C ReSTIR DI, or `BB_RT_EMISSIVE=1`)
    /// requires the unified emissive light pool this frame.
    [[nodiscard]] bool IsActiveThisFrame() const noexcept;

    /// Per-frame maintenance: updates `FireHeatHazeTracker::SetRtEmissiveActive`, polls completed
    /// non-blocking stats/timestamps, and frees 100% of VRAM when inactive.
    void ProcessFrameMaintenance();

    /// Resets per-frame latch so multiple consumers in the same frame share 1 GPU extraction + CDF.
    void OnFrameStart() noexcept {
        built_this_frame_ = false;
    }

    /// Releases all GPU buffers cleanly via `gpu_timeline` (`0 B` VRAM when Off).
    void ReleaseDisabledTargets(bool wait_idle = false);

    /// Runs GPU emissive mesh extraction + fire/torch merge + GPU flux CDF build strictly outside
    /// RenderPass, immediately after `rt_accel_.BuildFrame(cam)`.
    [[nodiscard]] bool BuildFrame(const CameraMotion::SsrCameraSnapshot& cam);

    /// Active current-frame GPU buffers for PT-2B Debug View and PT-2C `ReSTIR DI`.
    [[nodiscard]] vk::Buffer ActiveHeaderBuffer() const noexcept { return active_header_buf_; }
    [[nodiscard]] vk::Buffer ActiveLightsBuffer() const noexcept { return active_lights_buf_; }
    [[nodiscard]] vk::Buffer ActiveCdfBuffer() const noexcept { return active_cdf_buf_; }
    [[nodiscard]] bool BuiltThisFrame() const noexcept { return built_this_frame_; }

    /// Advances the active ring slot's retirement tick when a downstream shader reads our SSBOs.
    void NoteConsumerSubmitTick(u64 exec_tick) noexcept;

    /// Exact live VRAM footprint across all ring buffers (`0 B` when Off / drained).
    [[nodiscard]] u64 TotalAllocatedVramBytes() const noexcept;

    /// Thread-safe global snapshot for Developer Debug, F9 HUD, and `ab_snapshots`.
    [[nodiscard]] static RtEmissiveStatsSnapshot SnapshotStatsGlobal() noexcept;

    /// Standalone Vulkan GPU end-to-end validation helper for `tests/test_rt_emissive_pool.cpp`.
    struct SelfTestReport {
        bool skipped_no_hw_rt{false};
        bool passed{false};
        u32 total_lights{0u};
        u32 mesh_tris{0u};
        u32 fire_emitters{0u};
        float total_flux{0.0f};
        float cdf_last{0.0f};
        bool cdf_monotonic{false};
        bool normal_ok{false};
        u64 vram_after_release_bytes{0u};
        std::string failure_reason;
    };
    [[nodiscard]] SelfTestReport RunGpuSelfTest();

private:
    struct OwnedBuffer {
        VkBuffer handle{VK_NULL_HANDLE};
        VmaAllocation alloc{VK_NULL_HANDLE};
        u64 size_bytes{0u};
        void* mapped{nullptr};
        bool is_coherent{false};
    };

    struct FrameRingSlot {
        OwnedBuffer header_buf{};   // DeviceLocal: 64 B GpuEmissiveHeader
        OwnedBuffer lights_buf{};   // DeviceLocal: kMaxRtEmissiveLights * 64 B (512 KiB)
        OwnedBuffer cdf_buf{};      // DeviceLocal: kMaxRtEmissiveLights * 4 B (32 KiB)
        OwnedBuffer jobs_buf{};     // HostVisible: kMaxRtEmissiveMeshJobs * 16 B (8 KiB)
        OwnedBuffer fire_buf{};     // HostVisible: kMaxRtEmissiveFireLights * 64 B (8 KiB)
        OwnedBuffer readback_buf{}; // HostVisible: 64 B non-blocking stats copy
        vk::DescriptorSet extract_set0{VK_NULL_HANDLE};
        vk::DescriptorSet cdf_set0{VK_NULL_HANDLE};
        vk::UniqueQueryPool ts_pool;
        u64 submit_tick{0u};
        u32 fire_count_cpu{0u};
        u32 torch_count_cpu{0u};
        u32 vfx_count_cpu{0u};
        u32 btl_count_cpu{0u};
        bool pending_readback{false};
        bool has_extract_ts{false};
    };

    bool EnsurePipelines();
    bool EnsureBuffers();
    bool EnsureInitialized();
    bool EnsureFallbackSet2();
    [[nodiscard]] OwnedBuffer CreateOwnedBuffer(u64 size_bytes, vk::BufferUsageFlags usage,
                                                bool host_visible, const char* debug_name);
    void DestroyOwnedBufferNow(OwnedBuffer& b) noexcept;
    void RetireOwnedBuffer(OwnedBuffer& b, u64 retire_tick, bool wait_idle);
    void DrainDeferredDeletions(bool force_all);
    void PollCompletedReadbacks();
    void PublishStats() const noexcept;

    const Instance& instance_;
    Scheduler& scheduler_;
    VkRtAccelManager& rt_accel_;
    BindlessRegistry* bindless_{nullptr};
    PipelineCache* pipeline_cache_{nullptr};

    bool pipelines_ready_{false};
    bool buffers_ready_{false};
    bool init_failed_{false};
    bool was_active_{false};
    bool built_this_frame_{false};
    bool force_env_enabled_{false};

    vk::UniqueDescriptorSetLayout extract_set0_dsl_;
    vk::UniqueDescriptorSetLayout empty_set1_dsl_;
    vk::UniqueDescriptorSetLayout cdf_set0_dsl_;
    vk::UniqueDescriptorPool desc_pool_;
    vk::DescriptorSet empty_set1_{VK_NULL_HANDLE};
    vk::UniquePipelineLayout extract_pipe_layout_;
    vk::UniquePipeline extract_pipeline_;
    vk::UniquePipelineLayout cdf_pipe_layout_;
    vk::UniquePipeline cdf_pipeline_;

    // Fallback dummy Set 2 (only used when BindlessRegistry is unavailable, e.g. standalone test)
    vk::UniqueDescriptorSetLayout fallback_set2_dsl_;
    vk::UniqueDescriptorPool fallback_set2_pool_;
    vk::DescriptorSet fallback_set2_{VK_NULL_HANDLE};
    OwnedBuffer fallback_mat_buf_{};
    OwnedBuffer dummy_meta_inst_buf_{};

    std::array<FrameRingSlot, kRtFramesInFlight> ring_{};
    u32 ring_cursor_{0u};
    u32 active_slot_{0u};
    vk::Buffer active_header_buf_{VK_NULL_HANDLE};
    vk::Buffer active_lights_buf_{VK_NULL_HANDLE};
    vk::Buffer active_cdf_buf_{VK_NULL_HANDLE};
    u64 frame_idx_{0u};
    u64 last_submit_tick_{0u};
    double timestamp_period_ns_{1.0};

    RtDeferredDeletionQueue<OwnedBuffer> deferred_bufs_;
    std::vector<EmissiveFireEmitter> scratch_fire_emitters_;
    std::vector<ScenePointLight> scratch_btl_lights_;
    std::vector<GpuEmissiveLight> scratch_fire_gpu_;

    RtEmissiveStatsSnapshot stats_{};
};

} // namespace Vulkan

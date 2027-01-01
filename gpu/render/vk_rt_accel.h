// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 2 (v1.3.9-beta): Vulkan Hardware Ray Tracing Acceleration Structure Manager
// (`VK_KHR_acceleration_structure` + `VK_KHR_ray_query`).
//
// Owns:
//   - Persistent Static World BLAS Cache over `StaticMeshRegistry` with per-frame build budgets
//     and zero-stall asynchronous Compaction (`VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR`).
//   - Dynamic Skinned BLAS Pool over `VkGpuSkinningPass::CurrSkinnedVb()` with `ALLOW_UPDATE`
//     in-place `Refit` (`eUpdate`) on unchanged topology and 30-frame grace retirement.
//   - Per-Frame 360-degree `TLAS` + `RtInstanceMeta[]` ring (`kRtFramesInFlight = 4`, ZERO
//     frustum/Hi-Z culling, strict single-LOD exclusivity, 0-frame broken-object deactivation).
//   - Strict `gpu_timeline` deferred destruction (`RtDeferredDeletionQueue`, zero UAF, zero
//     `vkDeviceWaitIdle` during live gameplay or warps).
//   - `RT BVH Debug View` compute ray-query pass (`rt_bvh_debug.comp`, 0 `OpImageFetch`) +
//     proxy-res/HDR10-safe composite blit (`rt_bvh_debug_blit.frag`).
//   - Strictly `0.00 ms` and `0 B` VRAM when disabled (lazy init on first active RT consumer;
//     `ReleaseDisabledTargets()` reclaims 100% of VRAM via `gpu_timeline`).
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common/types.h"
#include "render/rt_accel_types.h"
#include "render/rt_emissive_types.h"
#include "render/vk_static_mesh_registry.h"
#include "textures/image.h"
#include "upscale/vk_camera_motion.h"
#include "vulkan/vk_common.h"
#include <vk_mem_alloc.h>

namespace VideoCore::DirectBuffers {
class Manager;
}

namespace Vulkan {

class BindlessRegistry;
class Instance;
class PipelineCache;
class Runtime;
class Scheduler;
class VkGpuSkinningPass;

class VkRtAccelManager {
public:
    VkRtAccelManager(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                     StaticMeshRegistry* static_registry = nullptr,
                     VkGpuSkinningPass* gpu_skinning = nullptr,
                     BindlessRegistry* bindless = nullptr,
                     PipelineCache* pipeline_cache = nullptr,
                     VideoCore::DirectBuffers::Manager* direct_buffers = nullptr);
    ~VkRtAccelManager();

    VkRtAccelManager(const VkRtAccelManager&) = delete;
    VkRtAccelManager& operator=(const VkRtAccelManager&) = delete;

    /// True when the logical device supports `VK_KHR_acceleration_structure` + `VK_KHR_ray_query`
    /// (false on non-RT GPUs or when `BB_HW_RT=0`).
    [[nodiscard]] bool IsHardwareSupported() const noexcept;

    /// True when any RT consumer or `RT BVH Debug View` currently wants BLAS/TLAS updates.
    [[nodiscard]] bool IsActiveThisFrame() const noexcept;

    /// Per-frame maintenance (drains completed `gpu_timeline` deferred deletions and releases all
    /// RT VRAM back to 0 B when disabled). Strictly 0.00 ms when Off & nothing pending.
    void ProcessFrameMaintenance();

    /// Resets per-frame `BuildFrame` latch so Moon RT, Local RT, and Debug View share 1 TLAS build.
    void OnFrameStart() noexcept {
        built_this_frame_ = false;
        built_db_erase_gen_ = 0u;
    }

    /// Releases all RT BLAS/TLAS/Scratch/Meta/Debug targets cleanly via `gpu_timeline`.
    /// Pass `wait_idle = true` strictly on shutdown or standalone unit tests that verify `0 B`
    /// immediately; normal gameplay calls use `wait_idle = false` (zero `vkDeviceWaitIdle` stalls).
    void ReleaseDisabledTargets(bool wait_idle = false);

    /// Builds/compacts Static BLAS budget, builds/refits Dynamic Skinned BLAS, and builds the
    /// current frame's 360-degree `TLAS` + `RtInstanceMeta[]` SSBO strictly outside RenderPass.
    /// Returns true if a valid TLAS is ready for RT shaders this frame.
    [[nodiscard]] bool BuildFrame(const CameraMotion::SsrCameraSnapshot& cam);

    /// Executes `rt_bvh_debug.comp` against the current frame's TLAS and composites onto
    /// `hdr_rt_view` (proxy-res & 16-bit HDR10 safe, 0 `OpImageFetch`).
    /// Must be called strictly outside RenderPass after `BuildFrame()`.
    [[nodiscard]] bool ExecuteDebugView(u32 debug_mode, const CameraMotion::SsrCameraSnapshot& cam,
                                        vk::Format hdr_format, vk::ImageView hdr_rt_view,
                                        vk::Image proxy_img, vk::ImageLayout proxy_restore_layout,
                                        u32 width, u32 height,
                                        vk::Buffer emissive_hdr_buf = VK_NULL_HANDLE,
                                        vk::Buffer emissive_lights_buf = VK_NULL_HANDLE,
                                        vk::Buffer hg_keys_buf = VK_NULL_HANDLE,
                                        vk::Buffer hg_resolved_buf = VK_NULL_HANDLE);

    /// Blits an external RT debug visualization view (e.g., Moon/Local RT shadow visibility)
    /// onto `hdr_rt_view` using the proxy-res & HDR10 safe `rt_bvh_debug_blit.frag` pipeline
    /// (`channel_mode`: 0=RGBA, 1=Moon Vis `.r`, 2=Local Vis `.a`).
    [[nodiscard]] bool ExecuteExternalDebugBlit(vk::ImageView src_view, u32 channel_mode,
                                                vk::Format hdr_format, vk::ImageView hdr_rt_view,
                                                vk::Image proxy_img,
                                                vk::ImageLayout proxy_restore_layout, u32 width,
                                                u32 height);

    /// Current frame's live TLAS, `RtInstanceMeta[]`, and `VkAccelerationStructureInstanceKHR[]`
    /// descriptors for Stage 3A-3D consumers (including Wavefront RT Reflections & RT-GI).
    [[nodiscard]] vk::AccelerationStructureKHR ActiveTlas() const noexcept { return active_tlas_; }
    [[nodiscard]] vk::Buffer ActiveMetaBuffer() const noexcept { return active_meta_buf_; }
    [[nodiscard]] vk::Buffer ActiveInstancesBuffer() const noexcept { return active_instances_buf_; }
    [[nodiscard]] u32 ActiveInstanceCount() const noexcept { return active_instance_count_; }
    [[nodiscard]] const std::vector<GpuEmissiveMeshJob>& ActiveEmissiveMeshJobs() const noexcept {
        return active_emissive_mesh_jobs_;
    }

    /// Advances the active TLAS ring slot's and global RT submission ticks whenever a downstream RT
    /// consumer (Shadows, Reflections, RTAO, RT-GI) records `rayQueryEXT` work using `ActiveTlas()`
    /// / `ActiveMetaBuffer()`. Prevents mid-frame flushes between `BuildFrame()` and RT consumers
    /// from overwriting the ring slot or freeing retired BLASes while RT shaders are still in flight.
    void NoteConsumerSubmitTick(u64 exec_tick) noexcept;

    /// Exact live VRAM footprint across all RT pools (0 when disabled & drained).
    [[nodiscard]] u64 TotalAllocatedVramBytes() const noexcept;

    /// Thread-safe global snapshot for F9 Telemetry HUD and Insert -> Developer Debug.
    [[nodiscard]] static RtStatsSnapshot SnapshotStatsGlobal() noexcept;

    /// Standalone Vulkan GPU end-to-end validation helper for `tests/test_rt_accel.cpp`:
    /// builds a real Static BLAS + runs Compaction + builds a Dynamic BLAS + runs Refit +
    /// builds TLAS + dispatches `rayQueryEXT` compute checks (hit, distance, normal, customIndex,
    /// alpha-cutout pass-through, and post-Refit moved hit) + verifies `0 B` after release.
    struct SelfTestReport {
        bool skipped_no_hw_rt{false};
        bool passed{false};
        u64 uncompacted_blas_bytes{0u};
        u64 compacted_blas_bytes{0u};
        bool hit_opaque{false};
        bool cutout_transparent_passed_through{false};
        bool cutout_opaque_stopped{false};
        bool refit_distance_updated{false};
        bool omm_tested{false};
        bool omm_passed{false};
        u32 omm_anyhit_invocations_on_known{0u};
        u64 omm_bytes{0u};
        u64 vram_after_release_bytes{0u};
        std::string failure_reason;
    };
    [[nodiscard]] SelfTestReport RunGpuSelfTest();

private:
    struct OwnedBuffer {
        VkBuffer handle{VK_NULL_HANDLE};
        VmaAllocation alloc{VK_NULL_HANDLE};
        u64 size_bytes{0u};
        u64 bda_addr{0u};
        void* mapped{nullptr};
        bool is_coherent{false};
        bool is_device_local{false};
    };

    struct DeferredResource {
        vk::AccelerationStructureKHR as{VK_NULL_HANDLE};
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
        vk::MicromapEXT omm{VK_NULL_HANDLE};
#endif
        OwnedBuffer buf{};
        u8 pool_tag{0u}; // 0=none, 1=static, 2=dynamic, 3=tlas, 4=scratch, 5=meta_inst, 6=omm
    };

    struct StaticBlasEntry {
        u32 mesh_id{kInvalidMeshId};
        u32 chunk_gen{0u};
        vk::AccelerationStructureKHR as{VK_NULL_HANDLE};
        OwnedBuffer buf{};
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
        vk::MicromapEXT omm{VK_NULL_HANDLE};
        OwnedBuffer omm_buf{};
#endif
        u64 bda_addr{0u};
        u64 orig_size{0u};
        bool compacted{false};
        bool compact_query_pending{false};
        bool is_cutout{false};
        bool has_omm{false};
        u64 last_seen_frame{0u};
    };

    struct DynamicBlasEntry {
        u64 key{0u};
        vk::AccelerationStructureKHR as{VK_NULL_HANDLE};
        OwnedBuffer buf{};
        u64 bda_addr{0u};
        u64 update_scratch_size{0u};
        u64 ib_bda{0u};
        u32 first_index{0u};
        u32 index_count{0u};
        u32 vertex_count{0u};
        u16 vb_stride{0u};
        u8 domain{0u}; // 0=skinned, 1=cloth_xpbd
        u8 is_u32{0u};
        u8 is_cutout{0u};
        u64 last_seen_frame{0u};
    };

    struct RigidObjBlasEntry {
        u64 key{0u};
        vk::AccelerationStructureKHR as{VK_NULL_HANDLE};
        OwnedBuffer buf{};
        u64 bda_addr{0u};
        u64 vb_pos_bda{0u};
        u64 ib_addr{0u};
        u32 index_count{0u};
        u32 vertex_count{0u};
        u16 vb_stride{0u};
        u8 is_u32{0u};
        u8 is_cutout{0u};
        u64 last_seen_frame{0u};
    };

    struct CompactQuerySlot {
        vk::UniqueQueryPool pool;
        u64 submit_tick{0u};
        std::vector<u64> mesh_keys; // `(u64(mesh_id) << 32) | chunk_gen`
        bool pending{false};
    };

    struct FrameRingSlot {
        OwnedBuffer instance_buf{};  // HostUncached: VkAccelerationStructureInstanceKHR[]
        OwnedBuffer meta_buf{};      // HostUncached: RtInstanceMeta[]
        OwnedBuffer debug_ubo_buf{}; // HostUncached: RtDebugUbo
        OwnedBuffer cloth_vb_buf{};  // HostUncached: live ClothXPBD CPU vertex snapshot (lazy)
        OwnedBuffer tlas_buf{};      // DeviceLocal: TLAS storage
        vk::AccelerationStructureKHR tlas{VK_NULL_HANDLE};
        u64 tlas_bda{0u};
        u32 instance_cap{0u};
        vk::DescriptorSet debug_set0{VK_NULL_HANDLE};
        u64 last_used_tick{0u};
    };

    struct TimingQuerySlot {
        vk::UniqueQueryPool pool;
        u64 submit_tick{0u};
        bool pending{false};
        bool has_static{false};
        bool has_dynamic{false};
        bool has_tlas{false};
        bool has_debug{false};
    };

    bool EnsureInitialized();
    bool EnsureDebugPipelines();
    bool EnsureOmmPipeline(vk::DescriptorSetLayout set2_dsl);
    bool EnsureOmmInputCapacity(u64 needed_bytes);
    bool EnsureDebugTarget(u32 width, u32 height);
    bool EnsureScratchCapacity(u64 needed_bytes);
    bool EnsureFrameSlotCapacity(FrameRingSlot& slot, u32 needed_instances);
    bool EnsureFallbackSet2();

    [[nodiscard]] OwnedBuffer CreateOwnedBuffer(u64 size_bytes, vk::BufferUsageFlags usage,
                                                bool host_visible, const char* debug_name);
    void DestroyOwnedBufferNow(OwnedBuffer& b) noexcept;
    void DestroyDeferredResourceNow(DeferredResource& r) noexcept;
    void EnqueueDeferred(u64 retire_tick, vk::AccelerationStructureKHR as, OwnedBuffer& buf,
                         u8 pool_tag);
#ifdef VK_EXT_OPACITY_MICROMAP_EXTENSION_NAME
    void EnqueueDeferredOmm(u64 retire_tick, vk::MicromapEXT omm, OwnedBuffer& buf);
#endif
    struct PreparedCompactCopy {
        u64 mesh_key{0u};
        vk::AccelerationStructureKHR old_as{VK_NULL_HANDLE};
        OwnedBuffer old_buf{};
        u64 old_bda{0u};
        u64 old_orig_size{0u};
        vk::AccelerationStructureKHR new_as{VK_NULL_HANDLE};
        OwnedBuffer new_buf{};
        u64 new_bda{0u};
        u64 new_size{0u};
    };

    void DrainDeferredDeletions(bool force_all);
    void PollCompletedTimings();
    void PrepareCompletedCompactions(std::vector<PreparedCompactCopy>& out_compacts);
    void RollbackPreparedCompactions(std::vector<PreparedCompactCopy>& compacts);
    void RetireStaleStaticAndDynamicBlases(u64 cur_tick);
    void PublishStats() const noexcept;
    vk::Pipeline GetOrCreateBlitPipeline(vk::Format color_format);

    static u64 MakeStaticKey(u32 mesh_id, u32 chunk_gen) noexcept {
        return (static_cast<u64>(mesh_id) << 32u) | static_cast<u64>(chunk_gen);
    }

    const Instance& instance_;
    Scheduler& scheduler_;
    Runtime& runtime_;
    StaticMeshRegistry* static_registry_{nullptr};
    VkGpuSkinningPass* gpu_skinning_{nullptr};
    BindlessRegistry* bindless_{nullptr};
    PipelineCache* pipeline_cache_{nullptr};
    VideoCore::DirectBuffers::Manager* direct_buffers_{nullptr};
    u64 last_db_erase_gen_{0u};
    u64 built_db_erase_gen_{0u};

    bool hw_supported_{false};
    bool omm_supported_{false};
    bool initialized_{false};
    bool init_failed_{false};
    bool debug_pipes_ready_{false};
    bool debug_pipes_failed_{false};
    bool omm_pipe_failed_{false};
    bool was_active_{false};
    bool built_this_frame_{false};

    // Static BLAS cache, Dynamic Skinned/Cloth BLAS pool & Rigid `<Obj>` BLAS cache
    std::unordered_map<u64, StaticBlasEntry> static_blases_;
    std::unordered_map<u64, DynamicBlasEntry> dynamic_blases_;
    std::unordered_map<u64, RigidObjBlasEntry> rigid_obj_blases_;
    std::array<CompactQuerySlot, kRtFramesInFlight> compact_slots_{};
    u32 compact_cursor_{0u};

    // Shared aligned DeviceLocal scratch buffer + per-frame TLAS / Meta / Instance ring
    OwnedBuffer scratch_buf_{};
    OwnedBuffer omm_input_buf_{}; // Reusable DeviceLocal OMM bake output (raw 2-bit + VkMicromapTriangleEXT)
    std::array<FrameRingSlot, kRtFramesInFlight> frame_ring_{};
    u32 frame_cursor_{0u};
    u32 active_ring_slot_{0u};
    vk::AccelerationStructureKHR active_tlas_{VK_NULL_HANDLE};
    vk::Buffer active_meta_buf_{VK_NULL_HANDLE};
    vk::Buffer active_instances_buf_{VK_NULL_HANDLE};
    u32 active_instance_count_{0u};
    u64 rt_frame_idx_{0u};
    u64 last_rt_submit_tick_{0u};

    // Non-blocking GPU timestamp ring (8 queries/slot: [0..1] static, [2..3] dyn, [4..5] tlas, [6..7] dbg)
    std::array<TimingQuerySlot, kRtFramesInFlight> timing_slots_{};
    u32 timing_cursor_{0u};
    double timestamp_period_ns_{1.0};

    // Strictly `gpu_timeline`-gated deferred deletion queue (0 UAF, 0 vkDeviceWaitIdle)
    RtDeferredDeletionQueue<DeferredResource> deferred_deletions_;

    // RT BVH Debug View compute + blit resources (allocated lazily ONLY when debug mode != 0)
    vk::UniqueDescriptorSetLayout debug_set0_dsl_;
    vk::UniqueDescriptorSetLayout empty_set1_dsl_;
    vk::UniqueDescriptorPool debug_desc_pool_;
    vk::DescriptorSet empty_set1_{VK_NULL_HANDLE};
    vk::UniquePipelineLayout debug_pipe_layout_;
    vk::UniquePipeline debug_pipeline_;

    // GPU OMM baker pipeline (`rt_omm_bake.comp`, allocated lazily only when OMM builds occur)
    vk::UniqueDescriptorSetLayout omm_empty_dsl_;
    vk::UniqueDescriptorPool omm_empty_pool_;
    vk::DescriptorSet omm_empty_set_{VK_NULL_HANDLE};
    vk::DescriptorSetLayout omm_cached_set2_dsl_{VK_NULL_HANDLE};
    vk::UniquePipelineLayout omm_pipe_layout_;
    vk::UniquePipeline omm_pipeline_;

    // Fallback dummy Set 2 (used only when BindlessRegistry is unavailable, e.g., standalone tests)
    vk::UniqueDescriptorSetLayout fallback_set2_dsl_;
    vk::UniqueDescriptorPool fallback_set2_pool_;
    vk::DescriptorSet fallback_set2_{VK_NULL_HANDLE};
    VideoCore::HostImage fallback_tex_img_{};
    vk::UniqueImageView fallback_tex_view_;
    vk::UniqueSampler fallback_sampler_;
    OwnedBuffer fallback_mat_buf_{};
    OwnedBuffer debug_dummy_emissive_buf_{};

    // Reusable per-frame CPU emissive mesh jobs (only TLAS instances with `kRtMetaFlagEmissive`)
    std::vector<GpuEmissiveMeshJob> active_emissive_mesh_jobs_;

    // Debug compute output image (`rgba16f`) + fullscreen normalized blit (`0 OpImageFetch`)
    VideoCore::HostImage debug_out_img_{};
    vk::UniqueImageView debug_out_view_;
    u32 debug_out_w_{0u};
    u32 debug_out_h_{0u};
    vk::UniqueSampler blit_sampler_;
    vk::UniqueDescriptorSetLayout blit_dsl_;
    vk::UniquePipelineLayout blit_pipe_layout_;
    vk::UniqueShaderModule blit_vs_mod_;
    vk::UniqueShaderModule blit_fs_mod_;
    std::unordered_map<vk::Format, vk::UniquePipeline> blit_pipelines_;

    // Reusable per-frame CPU scratch vectors (zero steady-state heap allocs)
    std::vector<StaticMeshRegistry::RtStaticInstanceInfo> scratch_static_insts_;
    std::vector<VkAccelerationStructureInstanceKHR> scratch_tlas_insts_;
    std::vector<RtInstanceMeta> scratch_tlas_metas_;

    // Exact live VRAM counters & stats
    RtStatsSnapshot stats_{};
};

} // namespace Vulkan

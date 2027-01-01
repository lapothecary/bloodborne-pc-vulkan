// SPDX-License-Identifier: GPL-2.0-or-later
// Stage PT-2C (v1.3.9-beta): Spatiotemporal ReSTIR Direct Illumination (`VkRtRestirDiPass`).
//
// Evaluates physically shadowed colored direct illumination across ALL lights simultaneously in
// ~1-2 rays/pixel:
//   - Mode 1 (`Emissive Lights`): `VkRtEmissivePool` (stained glass, Yharnam windows, urn candles,
//     wall candelabras, glowing headstones, Bath Messengers, bonfires, torches).
//   - Mode 2 (`Full Direct + Emissive`): Unified mixture over `VkClusteredLightPass` BTL Point &
//     Spot lights (both unshadowed & shadowed!) + `VkRtEmissivePool` (replaces raster local lights).
//
// Pipeline (4 passes):
//   1. `rt_restir_di_initial.comp`: Half-res Initial Candidate RIS (`M=16`) + 1 visibility ray +
//      fused CameraMotion temporal reservoir reuse (32 B self-contained world-space reservoirs).
//   2. `rt_restir_di_spatial.comp`: Unbiased Bitterli (2020) `Z` 4-tap bilateral spatial reuse +
//      1 confirmation visibility ray when a spatial neighbor wins + demodulated PBR diffuse/spec.
//   3. `rt_restir_di_atrous.comp`: 2-pass joint-bilateral edge-stopping A-Trous (`step = 1, 2`).
//   4. `rt_restir_di_composite.frag`: Full-res joint-bilateral upsample & pure additive PBR
//      composite onto linear HDR (plus standalone Irradiance-Only X-Ray debug blit).
//
// Invariants:
//   - Strictly `0.00 ms` GPU and `0 B` VRAM when `Test ReSTIR DI == Off`.
//   - Strictly `0 OpImageFetch` across all shaders (100% proxy-res DLSS/FSR/XeSS & HDR10 safe).
//   - Specialized on `constant_id = 7` (`kRtOmmActive`) for Ada hardware OMM traversal.
//   - Strictly preserves Descriptor Set Contract `0 -> 1 -> 2`.
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>

#include "common/types.h"
#include "render/rt_restir_di_types.h"
#include "textures/image.h"
#include "upscale/vk_camera_motion.h"
#include "vulkan/vk_common.h"
#include <vk_mem_alloc.h>

namespace Vulkan {

class BindlessRegistry;
class Instance;
class PipelineCache;
class Runtime;
class Scheduler;
class VkClusteredLightPass;
class VkRtAccelManager;
class VkRtEmissivePool;

struct RtRestirDiFrameInputs {
    vk::ImageView depth_view{};
    vk::ImageLayout depth_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView normal_view{};
    vk::ImageLayout normal_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView mat_view{};
    vk::ImageLayout mat_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView g0_view{};
    vk::ImageLayout g0_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView g2_view{};
    vk::ImageLayout g2_layout{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::ImageView obj_motion_view{};
    vk::ImageLayout obj_motion_layout{vk::ImageLayout::eGeneral};
    const VkClusteredLightPass* clustered_lights{nullptr};
    CameraMotion::SsrCameraSnapshot cam{};
    float intensity{1.0f};
    int debug_mode{0}; // 0=Final, 1=Split, 2=IrradianceOnly
};

class VkRtRestirDiPass {
public:
    VkRtRestirDiPass(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                     VkRtAccelManager& rt_accel, VkRtEmissivePool& rt_emissive_pool,
                     BindlessRegistry* bindless = nullptr,
                     PipelineCache* pipeline_cache = nullptr);
    ~VkRtRestirDiPass();

    VkRtRestirDiPass(const VkRtRestirDiPass&) = delete;
    VkRtRestirDiPass& operator=(const VkRtRestirDiPass&) = delete;

    /// True when the underlying RT acceleration manager supports HW RT.
    [[nodiscard]] bool IsHardwareSupported() const noexcept;

    /// Commits previous frame camera and resets per-frame execution latches.
    void OnFrameStart() noexcept;

    /// Drains deferred deletions, polls completed GPU timings, and reclaims 100% of VRAM when Off.
    void ProcessFrameMaintenance();

    /// Releases all target images, reservoir SSBOs, UBOs, and pools cleanly via `gpu_timeline`.
    void ReleaseDisabledTargets(bool wait_idle = false);

    /// Executes 4-pass Spatiotemporal ReSTIR DI and composites additively onto `hdr_image` /
    /// `proxy_img` right after `ps_32e47788` (`GXLightComposite`, before `RT-GI` & `Bloom`).
    [[nodiscard]] bool Execute(VideoCore::Image& hdr_image, vk::ImageView hdr_view,
                               const RtRestirDiFrameInputs& in, int mode,
                               vk::Image proxy_img = VK_NULL_HANDLE, u32 proxy_w = 0u,
                               u32 proxy_h = 0u);

    /// Renders `ReSTIR DI Debug View == IrradianceOnly` onto `hdr_rt_view` inside `NativePostFX`.
    [[nodiscard]] bool ExecuteDebugBlit(
        float intensity, vk::Format hdr_format, vk::ImageView hdr_rt_view, vk::Image proxy_img,
        vk::ImageLayout proxy_restore_layout, u32 width, u32 height,
        vk::ImageView fallback_depth_view = VK_NULL_HANDLE,
        vk::ImageLayout fallback_depth_layout = vk::ImageLayout::eShaderReadOnlyOptimal);

    [[nodiscard]] bool ExecutedThisFrame() const noexcept { return ran_this_frame_; }
    [[nodiscard]] u64 TotalAllocatedVramBytes() const noexcept { return total_vram_bytes_; }

    /// Thread-safe telemetry snapshot for F9 HUD, Insert -> Developer Debug, and `ab_snapshots`.
    [[nodiscard]] static RtRestirDiStatsSnapshot SnapshotStatsGlobal() noexcept;

    /// Standalone Vulkan GPU end-to-end validation helper for `tests/test_rt_restir_di.cpp`.
    struct SelfTestReport {
        bool skipped_no_hw_rt{false};
        bool passed{false};
        u32 traced_rays{0u};
        u32 visible_rays{0u};
        u32 emissive_wins{0u};
        float lit_luma{0.0f};
        float shadowed_luma{0.0f};
        float frame2_lit_luma{0.0f};
        u64 vram_while_active_bytes{0u};
        u64 vram_after_release_bytes{0u};
        std::string failure_reason;
    };
    [[nodiscard]] SelfTestReport RunGpuSelfTest();

private:
    static constexpr u32 kFramesInFlight = 4u;
    // Queries: 0..1 Initial, 2..3 Spatial, 4..5 Temporal, 6..7 ATrous, 8..9 Composite
    static constexpr u32 kQueriesPerFrame = 10u;

    struct OwnedBuffer {
        VkBuffer handle{VK_NULL_HANDLE};
        VmaAllocation alloc{VK_NULL_HANDLE};
        u64 size_bytes{0u};
        void* mapped{nullptr};
        bool is_coherent{false};
    };

    struct OwnedImage {
        VideoCore::HostImage img{};
        vk::UniqueImageView view{};
        vk::ImageLayout layout{vk::ImageLayout::eUndefined};
        vk::Format format{vk::Format::eUndefined};
        u32 width{0u};
        u32 height{0u};
        u64 size_bytes{0u};
    };

    struct DeferredItem {
        u64 retire_tick{0u};
        OwnedImage image{};
        OwnedBuffer buffer{};
    };

    struct FrameRingSlot {
        OwnedBuffer ubo{};
        OwnedBuffer stats_buf{};
        vk::DescriptorSet initial_set0{VK_NULL_HANDLE};
        vk::DescriptorSet spatial_set0{VK_NULL_HANDLE};
        vk::DescriptorSet temporal_set0{VK_NULL_HANDLE};
        std::array<vk::DescriptorSet, 3> atrous_set0{};
        vk::DescriptorSet comp_set0{VK_NULL_HANDLE};
        vk::DescriptorSet debug_set0{VK_NULL_HANDLE};
        vk::UniqueQueryPool timing_pool{};
        u64 last_used_tick{0u};
        bool timing_pending{false};
    };

    struct CompPipeKey {
        vk::Format fmt{vk::Format::eUndefined};
        bool opaque_debug{false};
        bool operator==(const CompPipeKey& o) const noexcept {
            return fmt == o.fmt && opaque_debug == o.opaque_debug;
        }
    };
    struct CompPipeKeyHash {
        size_t operator()(const CompPipeKey& k) const noexcept {
            return (static_cast<size_t>(k.fmt) << 1u) ^ (k.opaque_debug ? 1u : 0u);
        }
    };

    bool EnsureInitialized();
    bool EnsurePipelines();
    bool EnsureTargets(u32 full_w, u32 full_h);
    bool EnsureFallbackResources();
    [[nodiscard]] vk::Pipeline GetOrCreateCompositePipeline(vk::Format color_format,
                                                            bool opaque_debug);

    [[nodiscard]] OwnedBuffer CreateOwnedBuffer(u64 size_bytes, vk::BufferUsageFlags usage,
                                                const char* debug_name, bool host_visible = true);
    [[nodiscard]] OwnedImage CreateOwnedImage(u32 width, u32 height, vk::Format fmt,
                                              const char* debug_name);
    void DestroyOwnedBufferNow(OwnedBuffer& b) noexcept;
    void DestroyOwnedImageNow(OwnedImage& im) noexcept;
    void RetireImageDeferred(u64 retire_tick, OwnedImage& im);
    void RetireBufferDeferred(u64 retire_tick, OwnedBuffer& b);
    void DrainDeferredDeletions(bool force_all);
    void PollCompletedTimings();
    void PublishStats() const noexcept;

    const Instance& instance_;
    Scheduler& scheduler_;
    Runtime& runtime_;
    VkRtAccelManager& rt_accel_;
    VkRtEmissivePool& rt_emissive_pool_;
    BindlessRegistry* bindless_{nullptr};
    PipelineCache* pipeline_cache_{nullptr};

    bool hw_supported_{false};
    bool initialized_{false};
    bool pipes_ready_{false};
    bool init_failed_{false};
    bool was_active_{false};
    bool ran_this_frame_{false};
    bool targets_primed_{false};
    double timestamp_period_ns_{1.0};

    vk::UniqueSampler samp_point_;
    vk::UniqueSampler samp_linear_;

    vk::UniqueDescriptorSetLayout initial_set0_dsl_;
    vk::UniqueDescriptorSetLayout spatial_set0_dsl_;
    vk::UniqueDescriptorSetLayout temporal_set0_dsl_;
    vk::UniqueDescriptorSetLayout atrous_set0_dsl_;
    vk::UniqueDescriptorSetLayout comp_set0_dsl_;
    vk::UniqueDescriptorSetLayout empty_set1_dsl_;
    vk::UniqueDescriptorPool desc_pool_;
    vk::DescriptorSet empty_set1_{VK_NULL_HANDLE};

    vk::UniquePipelineLayout initial_pipe_layout_;
    vk::UniquePipelineLayout spatial_pipe_layout_;
    vk::UniquePipelineLayout temporal_pipe_layout_;
    vk::UniquePipelineLayout atrous_pipe_layout_;
    vk::UniquePipelineLayout comp_pipe_layout_;
    vk::UniquePipeline initial_pipe_;
    vk::UniquePipeline spatial_pipe_;
    vk::UniquePipeline temporal_pipe_;
    vk::UniquePipeline atrous_pipe_;
    vk::UniqueShaderModule comp_vs_;
    vk::UniqueShaderModule comp_fs_;
    std::unordered_map<CompPipeKey, vk::UniquePipeline, CompPipeKeyHash> comp_pipes_;

    // Fallback dummy resources (for standalone GPU self-test or missing optional bindings)
    vk::UniqueDescriptorSetLayout fallback_set2_dsl_;
    vk::UniqueDescriptorPool fallback_set2_pool_;
    vk::DescriptorSet fallback_set2_{VK_NULL_HANDLE};
    OwnedBuffer fallback_mat_buf_{};
    OwnedBuffer dummy_ssbo_{};
    OwnedImage dummy_rgba_img_{};

    std::array<FrameRingSlot, kFramesInFlight> ring_{};
    u32 ring_cursor_{0u};
    u32 active_ring_slot_{0u};

    // Half-res ReSTIR DI targets (lazily allocated, 0 B when Off)
    u32 full_w_{0u};
    u32 full_h_{0u};
    u32 half_w_{0u};
    u32 half_h_{0u};
    u32 hist_idx_{0u};
    u32 frame_idx_{0u};
    u64 last_submit_tick_{0u};
    u64 total_vram_bytes_{0u};

    std::array<OwnedBuffer, 2> reservoir_buf_{}; // Ping-pong 32 B/px DeviceLocal reservoirs
    std::array<OwnedImage, 2> gbuf_hist_{};      // Ping-pong R32Uint packed (z16|ox8|oy8)
    std::array<OwnedImage, 2> diff_hist_{};      // Ping-pong RGBA16F post-shading temporal diffuse
    std::array<OwnedImage, 2> spec_hist_{};      // Ping-pong RGBA16F post-shading temporal specular
    OwnedImage diff_raw_{};                      // B10G11R11F (Spatial out + ATrous pass 1 out)
    OwnedImage spec_raw_{};                      // B10G11R11F (Spatial out + ATrous pass 1 out)
    OwnedImage diff_ping_{};                     // B10G11R11F (ATrous pass 0 & pass 2 final out)
    OwnedImage spec_ping_{};                     // B10G11R11F (ATrous pass 0 & pass 2 final out)

    CameraMotion::SsrCameraSnapshot prev_cam_{};
    bool has_prev_cam_{false};
    int prev_mode_{0};

    std::deque<DeferredItem> deferred_;
    RtRestirDiStatsSnapshot stats_{};
};

} // namespace Vulkan

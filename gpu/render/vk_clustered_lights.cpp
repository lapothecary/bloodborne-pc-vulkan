// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 2 (v1.3.8): GPU Clustered Light Culling (Forward+ 3D Light Grid) & Single-Pass Deferred
// Point/Spot Lighting (Phase A + Phase B).

#include "render/vk_clustered_lights.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "bbgpu/shaders/cluster_light_cull_comp.h"
#include "bbgpu/shaders/clustered_lights_shade_frag.h"
#include "bbgpu/shaders/clustered_lights_shade_vert.h"
#include "render/pipeline_cache.h"
#include "render/scheduler.h"
#include "render/vk_gpu_profiler.h"
#include "shim/bbport_settings.h"
#include "shim/bbport_toggles.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

std::atomic<bool> g_clustered_lights_enabled{false};
std::atomic<bool> g_clustered_lights_cpu1_compact_allowed{false};
std::atomic<u32> g_clustered_lights_max_lights{1024u};
std::atomic<u8> g_clustered_lights_mode{static_cast<u8>(ClusteredLightsMode::Off)};

std::mutex g_clustered_snap_mutex;
ClusteredLightSeqRing<ClusteredLightCpuSnapshot, 16u> g_clustered_snap_ring;

std::mutex g_clustered_telem_mutex;
ClusteredLightsGlobalTelemetry g_clustered_telem{};

[[nodiscard]] u64 SteadyNowNs() noexcept {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

[[nodiscard]] const char* ModeName(ClusteredLightsMode mode) noexcept {
    switch (mode) {
    case ClusteredLightsMode::Off:
        return "Off";
    case ClusteredLightsMode::Active:
        return "Active(PhaseB)";
    case ClusteredLightsMode::Audit:
        return "Audit";
    }
    return "Unknown";
}

[[nodiscard]] const char* LightTypeName(u32 type_bits) noexcept {
    switch (static_cast<ClusteredLightType>(type_bits & kClusterLightTypeMask)) {
    case ClusteredLightType::PointPhysical:
        return "PtPhys";
    case ClusteredLightType::PointLegacy:
        return "PtLeg";
    case ClusteredLightType::SpotPhysical:
        return "SpPhys";
    case ClusteredLightType::SpotLegacy:
        return "SpLeg";
    case ClusteredLightType::Line:
        return "Line";
    }
    return "Other";
}

[[nodiscard]] ClusteredLightSeqRing<ClusteredLightCpuSnapshot, 16u>::FetchResult
FetchClusteredLightSnapshot(u64 target_seq, ClusteredLightCpuSnapshot& out, u64& out_overwrites) {
    std::scoped_lock lk{g_clustered_snap_mutex};
    const auto res = g_clustered_snap_ring.FetchBySeq(target_seq, out);
    out_overwrites = g_clustered_snap_ring.Overwrites();
    return res;
}

void ClearSnapshotQueue() {
    std::scoped_lock lk{g_clustered_snap_mutex};
    g_clustered_snap_ring.Clear();
}

} // namespace

bool ClusteredLightsEnabledGlobal() noexcept {
    return g_clustered_lights_enabled.load(std::memory_order_relaxed);
}

bool ClusteredLightsCpu1CompactAllowedGlobal() noexcept {
    if (BbUnifiedBisect::IsAllEverythingActive(BbSettings::Get())) [[unlikely]] {
        return false;
    }
    return g_clustered_lights_cpu1_compact_allowed.load(std::memory_order_acquire);
}

u32 ClusteredLightsMaxLightsGlobal() noexcept {
    return g_clustered_lights_max_lights.load(std::memory_order_relaxed);
}

ClusteredLightsMode GetClusteredLightsMode() noexcept {
    return static_cast<ClusteredLightsMode>(
        g_clustered_lights_mode.load(std::memory_order_relaxed));
}

u64 PublishClusteredLightSnapshotGlobal(ClusteredLightCpuSnapshot&& snapshot) {
    if (!g_clustered_lights_enabled.load(std::memory_order_relaxed)) {
        return 0u;
    }
    std::scoped_lock lk{g_clustered_snap_mutex};
    return g_clustered_snap_ring.Publish(std::move(snapshot));
}

ClusteredLightsGlobalTelemetry VkClusteredLightPass::SnapshotTelemetryGlobal() noexcept {
    std::scoped_lock lk{g_clustered_telem_mutex};
    return g_clustered_telem;
}

LegacyLightAccCategory ClassifyLegacyLightAccPsHash(u64 ps_hash) noexcept {
    switch (ps_hash) {
    // Fullscreen Directional + IBL passes (kept as fullscreen passes)
    case 0x00000000d92266b9ULL: // Directional PBR
    case 0x000000003fe9e964ULL: // Environment IBL
        return LegacyLightAccCategory::DirOrIbl;

    // Shadowed Point Lights (Physical + Legacy, native + SPV-patched)
    case 0x00000000e96447c3ULL: // LegacyDPointLightShadowed1
    case 0x00000000a22c7f71ULL: // LegacyDPointLightShadowed2
    case 0x000000006b42fc89ULL: // LegacyDPointLightShadowed3
    case 0x000000000ef50047ULL: // LegacyDPointLightShadowed4
    case 0x00000000f40da260ULL: // DPointLightShadowed1
    case 0x00000000b5b52d63ULL: // DPointLightShadowed2
    case 0x00000000bb2ac1cbULL: // DPointLightShadowed3
    case 0x00000000205c82b3ULL: // DPointLightShadowed4
    case 0x0000000098506debULL: // PointLightShadowed1
    case 0x0000000007aa7c3eULL: // PointLightShadowed2
    case 0x00000000ea36a1b0ULL: // PointLightShadowed3
    case 0x0000000040727870ULL: // PointLightShadowed4
    case 0x000000008aa6908eULL: // LegacyPointLightShadowed1
    case 0x000000000a8a518bULL: // LegacyPointLightShadowed2
    case 0x000000005e210809ULL: // LegacyPointLightShadowed3
    case 0x000000002994a496ULL: // LegacyPointLightShadowed4
        return LegacyLightAccCategory::ShadowedPoint;

    // Unshadowed Point Lights (Physical + Legacy 1..12, native + SPV-patched)
    case 0x000000007cc2c044ULL:
    case 0x00000000600f86b0ULL:
    case 0x00000000d22cbfd1ULL:
    case 0x00000000149432ffULL:
    case 0x000000005de04266ULL:
    case 0x0000000007d07cf3ULL:
    case 0x000000008d5387d9ULL:
    case 0x00000000c6edb19aULL:
    case 0x000000000b2ace4cULL:
    case 0x00000000201cb43dULL:
    case 0x0000000022b357f3ULL:
    case 0x000000009f9ef267ULL:
    case 0x00000000370174f7ULL:
    case 0x00000000186d69d5ULL:
    case 0x0000000089f9ee3eULL:
    case 0x000000003105494cULL:
    case 0x00000000d75fe2ffULL:
    case 0x000000005d7150daULL:
    case 0x00000000f2531727ULL:
    case 0x00000000f81596cdULL:
    case 0x00000000b59b4c4eULL:
    case 0x00000000505ebdbeULL:
    case 0x000000005f76eb3dULL:
    case 0x00000000799bfa32ULL:
    case 0x0000000057a66dedULL:
    case 0x00000000dea6db05ULL:
    case 0x00000000c3eb1d3aULL:
    case 0x0000000042bd4804ULL:
    case 0x00000000ba81fc0aULL:
    case 0x000000003cd2ac34ULL:
    case 0x000000002aaa5cb1ULL:
    case 0x00000000e1610d5bULL:
    case 0x000000003aafbe57ULL:
    case 0x00000000db92e75cULL:
    case 0x00000000093a99d8ULL:
    case 0x0000000065ff4c81ULL:
    case 0x000000006ab6cecbULL:
    case 0x00000000ecda90f6ULL:
    case 0x00000000d776fb27ULL:
    case 0x00000000c023d70fULL:
    case 0x00000000b47e0972ULL:
    case 0x00000000b3c63c01ULL:
    case 0x0000000043d26ee3ULL:
    case 0x00000000b464a1f2ULL:
    case 0x00000000a422d554ULL:
    case 0x00000000428a80bfULL:
    case 0x00000000d3a7b5a0ULL:
    case 0x00000000e4daeaaeULL:
        return LegacyLightAccCategory::UnshadowedPoint;

    // Unshadowed Spot Lights (DSpotLight1..4 / SpotLight1..4)
    case 0x00000000bae5454eULL:
    case 0x0000000002cd8f9bULL:
    case 0x00000000896e7242ULL:
    case 0x000000008ea5be99ULL:
    case 0x00000000bcf67c52ULL:
    case 0x00000000c12ac9e5ULL:
    case 0x0000000046323550ULL:
    case 0x000000001ac8be70ULL:
        return LegacyLightAccCategory::UnshadowedSpot;

    // Shadowed Spot Lights (DSpotLightShadowed1..4 / SpotLightShadowed1..4)
    case 0x0000000082951fa5ULL:
    case 0x00000000294503baULL:
    case 0x00000000761d2013ULL:
    case 0x00000000376e0a37ULL:
    case 0x000000008e4d8f54ULL:
    case 0x00000000e72d12aeULL:
    case 0x00000000c44db5d0ULL:
    case 0x000000007b33e949ULL:
        return LegacyLightAccCategory::ShadowedSpot;

    // Line / Capsule Lights (DLineLight1..4)
    case 0x0000000002aee188ULL:
    case 0x00000000c37e6323ULL:
    case 0x000000003b397883ULL:
    case 0x00000000d3143e39ULL:
        return LegacyLightAccCategory::Line;

    default:
        return LegacyLightAccCategory::Other;
    }
}

VkClusteredLightPass::VkClusteredLightPass(const Instance& instance_, Scheduler& scheduler_,
                                           PipelineCache* pipeline_cache)
    : instance{instance_}, scheduler{scheduler_}, pipeline_cache_{pipeline_cache} {
    mode_ = ParseClusteredLightsModeEnv(std::getenv("BB_GPU_CLUSTERED_LIGHTS"));
    pool_ = ComputeClusteredLightPoolProfile(instance.IsTightVramDevice());

    g_clustered_lights_mode.store(static_cast<u8>(mode_), std::memory_order_relaxed);
    g_clustered_lights_max_lights.store(pool_.max_lights, std::memory_order_relaxed);
    g_clustered_lights_cpu1_compact_allowed.store(false, std::memory_order_release);

    ClearSnapshotQueue();
    if (mode_ == ClusteredLightsMode::Off) {
        g_clustered_lights_enabled.store(false, std::memory_order_release);
        PublishTelemetrySnapshot();
        return;
    }

    g_clustered_lights_enabled.store(true, std::memory_order_release);
    const u64 now = SteadyNowNs();
    last_periodic_log_ns_ = now;
    last_rb_copy_ns_ = 0u;
    PublishTelemetrySnapshot();
    std::fprintf(stderr,
                 "[VkClusteredLightPass] init mode=%s grid=%ux%ux%u(%u) pool=%s"
                 "(maxLights=%u maxSpots=%u maxPerCluster=%u maxIdx=%u ring=%u %.2f MiB)\n",
                 ModeName(mode_), kClusterTilesX, kClusterTilesY, kClusterSlicesZ, kTotalClusters,
                 pool_.tight_vram ? "compact(<=6.5GiB)" : "full", pool_.max_lights,
                 pool_.max_spots, pool_.max_lights_per_cluster, pool_.max_cluster_indices,
                 pool_.ring_slots,
                 static_cast<double>(pool_.total_ring_bytes) / (1024.0 * 1024.0));
}

VkClusteredLightPass::~VkClusteredLightPass() {
    g_clustered_lights_cpu1_compact_allowed.store(false, std::memory_order_release);
    g_clustered_lights_enabled.store(false, std::memory_order_release);
    g_clustered_lights_mode.store(static_cast<u8>(ClusteredLightsMode::Off),
                                  std::memory_order_relaxed);
    if (gpu_ready_) {
        scheduler.Finish();
        DrainCompletedReadbacks(true);
    }
    if (stats_.frames_culled > 0u || stats_.snap_misses > 0u) {
        LogSummary("shutdown");
    }
    for (auto& slot : ring_) {
        slot.stats_rb_buf.reset();
        slot.stats_dev_buf.reset();
        slot.indices_buf.reset();
        slot.grid_buf.reset();
        slot.spot_proj_buf.reset();
        slot.lights_buf.reset();
    }
    shade_pipelines_.clear();
    white_1x1_view_.reset();
    white_1x1_img_ = {};
    white_1x1_cleared_ = false;
    linear_sampler_.reset();
    point_sampler_.reset();
    shade_fs_mod_.reset();
    shade_vs_mod_.reset();
    shade_pipe_layout_.reset();
    shade_dsl_.reset();
    cull_pipeline_.reset();
    cull_pipe_layout_.reset();
    cull_dsl_.reset();
    ClearSnapshotQueue();
}

void VkClusteredLightPass::UpdateCpu1CompactGate() noexcept {
    const auto& s = BbSettings::Get();
    const bool force_legacy = s.dbg_clustered_lights_force_legacy.load(std::memory_order_relaxed) ||
                              BbUnifiedBisect::IsAllEverythingActive(s);
    const bool allow = (mode_ == ClusteredLightsMode::Active) && !force_legacy && gpu_ready_ &&
                       shade_res_ready_ && !shade_init_failed_ && !recent_overflow_;
    g_clustered_lights_cpu1_compact_allowed.store(allow, std::memory_order_release);
}

void VkClusteredLightPass::PublishTelemetrySnapshot() noexcept {
    std::scoped_lock lk{g_clustered_telem_mutex};
    g_clustered_telem.mode = mode_;
    g_clustered_telem.gpu_ready = gpu_ready_;
    g_clustered_telem.shade_ready = shade_res_ready_ && !shade_init_failed_;
    g_clustered_telem.recent_overflow = recent_overflow_;
    g_clustered_telem.stats = stats_;
}

void VkClusteredLightPass::OnFrameStart() noexcept {
    if (mode_ == ClusteredLightsMode::Off) {
        return;
    }
    if (cur_frame_saw_legacy_) {
        periodic_.legacy_dir_ibl += cur_frame_legacy_.dir_ibl;
        periodic_.legacy_unsh_pt += cur_frame_legacy_.unsh_pt;
        periodic_.legacy_sh_pt += cur_frame_legacy_.sh_pt;
        periodic_.legacy_spot += cur_frame_legacy_.unsh_spot + cur_frame_legacy_.sh_spot;
        periodic_.legacy_line += cur_frame_legacy_.line;
        periodic_.legacy_other += cur_frame_legacy_.other;
        periodic_.legacy_skipped += cur_frame_legacy_.skipped_unsh;
        ++periodic_.legacy_frames;
    }
    cur_frame_legacy_ = {};
    cur_frame_saw_legacy_ = false;
    dispatched_this_frame_ = false;
    shaded_unshadowed_this_frame_ = false;
    active_snap_valid_ = false;
    active_cpu1_compacted_ = false;
    pending_snap_seq_ = 0u;
    UpdateCpu1CompactGate();
}

void VkClusteredLightPass::NoteLegacyLightAccDraw(u64 ps_hash) noexcept {
    if (mode_ == ClusteredLightsMode::Off) {
        return;
    }
    cur_frame_saw_legacy_ = true;
    switch (ClassifyLegacyLightAccPsHash(ps_hash)) {
    case LegacyLightAccCategory::DirOrIbl:
        ++cur_frame_legacy_.dir_ibl;
        break;
    case LegacyLightAccCategory::UnshadowedPoint:
        ++cur_frame_legacy_.unsh_pt;
        break;
    case LegacyLightAccCategory::ShadowedPoint:
        ++cur_frame_legacy_.sh_pt;
        break;
    case LegacyLightAccCategory::UnshadowedSpot:
        ++cur_frame_legacy_.unsh_spot;
        break;
    case LegacyLightAccCategory::ShadowedSpot:
        ++cur_frame_legacy_.sh_spot;
        break;
    case LegacyLightAccCategory::Line:
        ++cur_frame_legacy_.line;
        break;
    case LegacyLightAccCategory::Other:
        ++cur_frame_legacy_.other;
        break;
    }
}

void VkClusteredLightPass::NoteSkippedLegacyLightAccDraw(u64 /*ps_hash*/) noexcept {
    if (mode_ == ClusteredLightsMode::Off) {
        return;
    }
    cur_frame_saw_legacy_ = true;
    ++cur_frame_legacy_.skipped_unsh;
    ++stats_.skipped_legacy_draws;
}

void VkClusteredLightPass::NoteLegacyLocalLightAoViewForAudit(vk::ImageView ao_view, u32 img_index,
                                                              vk::Format img_format, u32 img_w,
                                                              u32 img_h, u64 ps_hash,
                                                              u32 shader_img_idx) noexcept {
    if (one_shot_ao_match_logged_ || !last_shade_ao_view_ || !ao_view) {
        return;
    }
    one_shot_ao_match_logged_ = true;
    const u32 same_view = (last_shade_ao_view_ == ao_view) ? 1u : 0u;
    const u32 same_img =
        (last_shade_ao_img_index_ != 0u && img_index != 0u && last_shade_ao_img_index_ == img_index)
            ? 1u
            : 0u;
    std::fprintf(stderr,
                 "[VkClusteredLightPass][audit-ao] shade_ao_view=%p(%s) legacy_ao_view=%p "
                 "match=%u same_img=%u(%u,%u) fmt=(%s,%s) dim=(%ux%u,%ux%u) ps=0x%08llx img_idx=%u\n",
                 static_cast<const void*>(last_shade_ao_view_),
                 last_shade_ao_from_slot33_ ? "slot33" : "fb_slot32",
                 static_cast<const void*>(ao_view), same_view, same_img, last_shade_ao_img_index_,
                 img_index, vk::to_string(last_shade_ao_fmt_).c_str(),
                 vk::to_string(img_format).c_str(), last_shade_ao_w_, last_shade_ao_h_, img_w,
                 img_h, static_cast<unsigned long long>(ps_hash), shader_img_idx);
}

bool VkClusteredLightPass::EnsureGpuResources() {
    if (gpu_ready_) {
        return true;
    }
    if (gpu_init_failed_ || mode_ == ClusteredLightsMode::Off) {
        return false;
    }

    const vk::Device dev = instance.GetDevice();
    if (!dev) {
        gpu_init_failed_ = true;
        return false;
    }

    const std::array<vk::DescriptorSetLayoutBinding, 4> bindings{{
        {0u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {2u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
        {3u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eCompute},
    }};
    cull_dsl_ = Check(dev.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    }));

    const vk::PushConstantRange pc_range{
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0u,
        .size = sizeof(GpuClusterCullPushConstants),
    };
    const vk::DescriptorSetLayout dsl = *cull_dsl_;
    cull_pipe_layout_ = Check(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &pc_range,
    }));

    const vk::ShaderModule mod = CompileSPV(CLUSTER_LIGHT_CULL_COMP, dev);
    if (!mod) {
        std::fprintf(stderr,
                     "[VkClusteredLightPass] ERROR: failed to compile cluster_light_cull.comp\n");
        gpu_init_failed_ = true;
        return false;
    }
    const vk::PipelineCache vk_cache =
        pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};
    cull_pipeline_ = Check(dev.createComputePipelineUnique(
        vk_cache, vk::ComputePipelineCreateInfo{
                      .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                                .module = mod,
                                .pName = "main"},
                      .layout = *cull_pipe_layout_,
                  }));
    dev.destroyShaderModule(mod);
    if (pipeline_cache_) {
        pipeline_cache_->NoteExternalPipelineCompiled();
    }

    const u64 lights_bytes = static_cast<u64>(pool_.max_lights) * sizeof(GpuClusteredLight);
    const u64 spots_bytes = static_cast<u64>(pool_.max_spots) * sizeof(GpuClusteredSpotProj);
    const u64 grid_bytes = static_cast<u64>(kTotalClusters) * sizeof(GpuClusterGridEntry);
    const u64 indices_bytes = static_cast<u64>(pool_.max_cluster_indices) * sizeof(u32);
    const u64 stats_bytes = sizeof(GpuClusterCullStats);

    for (u32 i = 0u; i < kClusteredLightFramesInFlight; ++i) {
        auto& slot = ring_[i];
        slot.lights_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, lights_bytes, VideoCore::MemoryType::Stream, "ClusteredLightsSSBO");
        slot.spot_proj_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, spots_bytes, VideoCore::MemoryType::Stream, "ClusteredSpotProjSSBO");
        slot.grid_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, grid_bytes, VideoCore::MemoryType::DeviceLocal, "ClusteredLightGridSSBO");
        slot.indices_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, indices_bytes, VideoCore::MemoryType::DeviceLocal,
            "ClusteredLightIndicesSSBO");
        slot.stats_dev_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, stats_bytes, VideoCore::MemoryType::DeviceLocal,
            "ClusteredLightStatsDev");
        slot.stats_rb_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, stats_bytes, VideoCore::MemoryType::HostCached,
            "ClusteredLightStatsReadback");
        slot.last_used_tick = 0u;
        slot.pending_readback = false;
    }

    gpu_ready_ = true;
    return true;
}

bool VkClusteredLightPass::EnsureShadeResources() {
    if (shade_res_ready_) {
        return true;
    }
    if (shade_init_failed_ || mode_ != ClusteredLightsMode::Active) {
        return false;
    }
    const vk::Device dev = instance.GetDevice();
    if (!dev) {
        shade_init_failed_ = true;
        return false;
    }

    const std::array<vk::DescriptorSetLayoutBinding, 14> bindings{{
        {0u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eFragment},
        {1u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eFragment},
        {2u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eFragment},
        {3u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eFragment},
        {4u, vk::DescriptorType::eStorageBuffer, 1u, vk::ShaderStageFlagBits::eFragment},
        {5u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {6u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {7u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {8u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {9u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {10u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eFragment},
        {11u, vk::DescriptorType::eSampler, 1u, vk::ShaderStageFlagBits::eFragment},
        {12u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
        {13u, vk::DescriptorType::eSampledImage, 1u, vk::ShaderStageFlagBits::eFragment},
    }};
    shade_dsl_ = Check(dev.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = static_cast<u32>(bindings.size()),
        .pBindings = bindings.data(),
    }));

    const vk::PushConstantRange pc_range{
        .stageFlags = vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
        .offset = 0u,
        .size = sizeof(GpuClusterShadePushConstants),
    };
    const vk::DescriptorSetLayout dsl = *shade_dsl_;
    shade_pipe_layout_ = Check(dev.createPipelineLayoutUnique({
        .setLayoutCount = 1u,
        .pSetLayouts = &dsl,
        .pushConstantRangeCount = 1u,
        .pPushConstantRanges = &pc_range,
    }));

    const vk::ShaderModule vs_raw = CompileSPV(CLUSTERED_LIGHTS_SHADE_VERT, dev);
    const vk::ShaderModule fs_raw = CompileSPV(CLUSTERED_LIGHTS_SHADE_FRAG, dev);
    if (!vs_raw || !fs_raw) {
        if (vs_raw) dev.destroyShaderModule(vs_raw);
        if (fs_raw) dev.destroyShaderModule(fs_raw);
        std::fprintf(stderr,
                     "[VkClusteredLightPass] ERROR: failed to compile clustered_lights_shade.{vert,frag}\n");
        shade_init_failed_ = true;
        return false;
    }
    shade_vs_mod_ = vk::UniqueShaderModule{vs_raw, dev};
    shade_fs_mod_ = vk::UniqueShaderModule{fs_raw, dev};

    point_sampler_ = Check(dev.createSamplerUnique({
        .magFilter = vk::Filter::eNearest,
        .minFilter = vk::Filter::eNearest,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .minLod = 0.0f,
        .maxLod = 0.0f,
    }));
    linear_sampler_ = Check(dev.createSamplerUnique({
        .magFilter = vk::Filter::eLinear,
        .minFilter = vk::Filter::eLinear,
        .mipmapMode = vk::SamplerMipmapMode::eNearest,
        .addressModeU = vk::SamplerAddressMode::eClampToEdge,
        .addressModeV = vk::SamplerAddressMode::eClampToEdge,
        .addressModeW = vk::SamplerAddressMode::eClampToEdge,
        .minLod = 0.0f,
        .maxLod = 0.0f,
    }));

    // 1x1 R8Unorm white (1.0) fallback for `g_SSAOTexture` (`slot=33`) when SSAO is disabled
    // (`ps_c45c51cb` does not run). Matches Bloodborne's 1x1 white default texture 1:1 without
    // ever falling back to `ps_3fe9e964`'s `g_ShadowTexture` (`slot=32`, CSM shadow in `.x`).
    white_1x1_img_ = VideoCore::HostImage{dev, instance.GetAllocator()};
    white_1x1_img_.Create(vk::ImageCreateInfo{
        .imageType = vk::ImageType::e2D,
        .format = vk::Format::eR8Unorm,
        .extent = {1u, 1u, 1u},
        .mipLevels = 1u,
        .arrayLayers = 1u,
        .samples = vk::SampleCountFlagBits::e1,
        .tiling = vk::ImageTiling::eOptimal,
        .usage = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst,
        .initialLayout = vk::ImageLayout::eUndefined,
    });
    SetObjectName(dev, vk::Image(white_1x1_img_), "ClusteredLights::white_1x1_ao");
    white_1x1_view_ = Check(dev.createImageViewUnique({
        .image = vk::Image(white_1x1_img_),
        .viewType = vk::ImageViewType::e2D,
        .format = vk::Format::eR8Unorm,
        .subresourceRange = {vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u},
    }));
    white_1x1_cleared_ = false;

    shade_res_ready_ = true;
    return true;
}

vk::Pipeline VkClusteredLightPass::GetOrCreateShadePipeline(const ShadePipelineKey& key) {
    for (const auto& entry : shade_pipelines_) {
        if (entry.key == key) {
            return *entry.pipeline;
        }
    }
    if (!EnsureShadeResources()) {
        return VK_NULL_HANDLE;
    }

    const vk::Device dev = instance.GetDevice();
    const std::array<vk::PipelineShaderStageCreateInfo, 2> stages{{
        {.stage = vk::ShaderStageFlagBits::eVertex, .module = *shade_vs_mod_, .pName = "main"},
        {.stage = vk::ShaderStageFlagBits::eFragment, .module = *shade_fs_mod_, .pName = "main"},
    }};

    const vk::PipelineVertexInputStateCreateInfo vi{};
    const vk::PipelineInputAssemblyStateCreateInfo ia{
        .topology = vk::PrimitiveTopology::eTriangleList,
        .primitiveRestartEnable = VK_FALSE,
    };
    const vk::PipelineViewportStateCreateInfo vp{
        .viewportCount = 1u,
        .scissorCount = 1u,
    };
    const vk::PipelineRasterizationStateCreateInfo rs{
        .depthClampEnable = VK_FALSE,
        .rasterizerDiscardEnable = VK_FALSE,
        .polygonMode = vk::PolygonMode::eFill,
        .cullMode = vk::CullModeFlagBits::eNone,
        .frontFace = vk::FrontFace::eCounterClockwise,
        .depthBiasEnable = VK_FALSE,
        .lineWidth = 1.0f,
    };
    const vk::PipelineMultisampleStateCreateInfo ms{
        .rasterizationSamples = vk::SampleCountFlagBits::e1,
    };
    const vk::PipelineDepthStencilStateCreateInfo ds{
        .depthTestEnable = VK_FALSE,
        .depthWriteEnable = VK_FALSE,
        .depthCompareOp = vk::CompareOp::eAlways,
        .depthBoundsTestEnable = VK_FALSE,
        .stencilTestEnable = VK_FALSE,
    };

    // Additive ONE + ONE on RGB for both RT0 (diffuse HDR) and RT1 (specular HDR);
    // preserve destination alpha cleanly.
    const vk::PipelineColorBlendAttachmentState blend_att{
        .blendEnable = VK_TRUE,
        .srcColorBlendFactor = vk::BlendFactor::eOne,
        .dstColorBlendFactor = vk::BlendFactor::eOne,
        .colorBlendOp = vk::BlendOp::eAdd,
        .srcAlphaBlendFactor = vk::BlendFactor::eZero,
        .dstAlphaBlendFactor = vk::BlendFactor::eOne,
        .alphaBlendOp = vk::BlendOp::eAdd,
        .colorWriteMask = vk::ColorComponentFlagBits::eR | vk::ColorComponentFlagBits::eG |
                          vk::ColorComponentFlagBits::eB | vk::ColorComponentFlagBits::eA,
    };
    const std::array<vk::PipelineColorBlendAttachmentState, 2> blend_atts{blend_att, blend_att};
    const vk::PipelineColorBlendStateCreateInfo cb{
        .logicOpEnable = VK_FALSE,
        .attachmentCount = static_cast<u32>(blend_atts.size()),
        .pAttachments = blend_atts.data(),
    };

    const std::array<vk::DynamicState, 2> dyn_states{
        vk::DynamicState::eViewport,
        vk::DynamicState::eScissor,
    };
    const vk::PipelineDynamicStateCreateInfo dyn{
        .dynamicStateCount = static_cast<u32>(dyn_states.size()),
        .pDynamicStates = dyn_states.data(),
    };

    const std::array<vk::Format, 2> color_fmts{key.rt0, key.rt1};
    const vk::PipelineRenderingCreateInfo rend_ci{
        .colorAttachmentCount = static_cast<u32>(color_fmts.size()),
        .pColorAttachmentFormats = color_fmts.data(),
        .depthAttachmentFormat = key.depth,
        .stencilAttachmentFormat = key.stencil,
    };

    const vk::GraphicsPipelineCreateInfo gp_ci{
        .pNext = &rend_ci,
        .stageCount = static_cast<u32>(stages.size()),
        .pStages = stages.data(),
        .pVertexInputState = &vi,
        .pInputAssemblyState = &ia,
        .pViewportState = &vp,
        .pRasterizationState = &rs,
        .pMultisampleState = &ms,
        .pDepthStencilState = &ds,
        .pColorBlendState = &cb,
        .pDynamicState = &dyn,
        .layout = *shade_pipe_layout_,
    };
    const vk::PipelineCache vk_cache =
        pipeline_cache_ ? pipeline_cache_->GetVkPipelineCache() : vk::PipelineCache{};
    vk::UniquePipeline pipe = Check(dev.createGraphicsPipelineUnique(vk_cache, gp_ci));
    if (pipeline_cache_) {
        pipeline_cache_->NoteExternalPipelineCompiled();
    }
    const vk::Pipeline handle = *pipe;
    shade_pipelines_.push_back(CachedShadePipeline{key, std::move(pipe)});
    return handle;
}

void VkClusteredLightPass::PrewarmPipelines() {
    if (!IsEnabled()) {
        return;
    }
    if (!EnsureGpuResources()) {
        return;
    }
    if (mode_ == ClusteredLightsMode::Active && EnsureShadeResources()) {
        // Gameplay 2-MRT LightAcc (`B10G11R11UfloatPack32 + R8G8B8A8Unorm`) + Title/Menu 2-MRT
        // (`B10G11R11UfloatPack32 + B10G11R11UfloatPack32`), depth/stencil unbound (`ds=(0,0)`).
        (void)GetOrCreateShadePipeline(ShadePipelineKey{
            vk::Format::eB10G11R11UfloatPack32, vk::Format::eR8G8B8A8Unorm,
            vk::Format::eUndefined, vk::Format::eUndefined});
        (void)GetOrCreateShadePipeline(ShadePipelineKey{
            vk::Format::eB10G11R11UfloatPack32, vk::Format::eB10G11R11UfloatPack32,
            vk::Format::eUndefined, vk::Format::eUndefined});
    }
}

void VkClusteredLightPass::DrainCompletedReadbacks(bool force_all) {
    if (!gpu_ready_) {
        return;
    }
    for (auto& slot : ring_) {
        if (!slot.pending_readback || !slot.stats_rb_buf ||
            slot.stats_rb_buf->mapped_data.size() < sizeof(GpuClusterCullStats)) {
            continue;
        }
        if (!force_all && slot.last_used_tick != 0u && !scheduler.IsFree(slot.last_used_tick)) {
            continue;
        }
        slot.stats_rb_buf->Invalidate(0u, sizeof(GpuClusterCullStats));
        GpuClusterCullStats st{};
        std::memcpy(&st, slot.stats_rb_buf->mapped_data.data(), sizeof(st));
        slot.pending_readback = false;

        ++stats_.readbacks_completed;
        stats_.total_overflow_events += st.overflow_count;
        stats_.peak_lights_per_cluster =
            std::max(stats_.peak_lights_per_cluster, st.max_lights_per_cluster);
        stats_.last_non_empty_clusters = st.non_empty_clusters;
        stats_.last_indices_written = st.total_indices_written;
        stats_.rb_non_empty_sum += st.non_empty_clusters;
        stats_.rb_indices_sum += st.total_indices_written;

        if (st.overflow_count > 0u) {
            recent_overflow_ = true;
            overflow_clean_readbacks_ = 0u;
            UpdateCpu1CompactGate();
        } else if (recent_overflow_) {
            ++overflow_clean_readbacks_;
            if (overflow_clean_readbacks_ >= 3u) {
                recent_overflow_ = false;
                overflow_clean_readbacks_ = 0u;
                UpdateCpu1CompactGate();
            }
        }

        ++periodic_.readbacks;
        periodic_.non_empty_clusters += st.non_empty_clusters;
        periodic_.indices_written += st.total_indices_written;
        periodic_.overflow_count += st.overflow_count;
        periodic_.clamped_clusters += st.per_cluster_clamped;
        periodic_.peak_max_per_cluster =
            std::max(periodic_.peak_max_per_cluster, st.max_lights_per_cluster);

        if (one_shot_rb_audit_pending_ && slot.uploaded_light_count > 0u) {
            one_shot_rb_audit_pending_ = false;
            const double avg_non_empty =
                (st.non_empty_clusters > 0u)
                    ? (static_cast<double>(st.total_indices_written) /
                       static_cast<double>(st.non_empty_clusters))
                    : 0.0;
            u32 near_slices = 0u;
            u32 mid_slices = 0u;
            u32 far_slices = 0u;
            for (u32 z = 0u; z < 8u; ++z) near_slices += st.slice_non_empty[z];
            for (u32 z = 8u; z < 16u; ++z) mid_slices += st.slice_non_empty[z];
            for (u32 z = 16u; z < 24u; ++z) far_slices += st.slice_non_empty[z];
            std::fprintf(stderr,
                         "[VkClusteredLightPass][audit-rb] lights=%u spots=%u tgt=%ux%u "
                         "nonEmpty=%u/%u (%.1f%%) idx=%u/%u avgPerNonEmpty=%.2f max=%u "
                         "ovf=%u clamped=%u slices(near[0..7]=%u mid[8..15]=%u far[16..23]=%u)\n",
                         slot.uploaded_light_count, slot.uploaded_spot_count, slot.target_w,
                         slot.target_h, st.non_empty_clusters, kTotalClusters,
                         100.0 * static_cast<double>(st.non_empty_clusters) /
                             static_cast<double>(kTotalClusters),
                         st.total_indices_written, pool_.max_cluster_indices * 2u, avg_non_empty,
                         st.max_lights_per_cluster, st.overflow_count, st.per_cluster_clamped,
                         near_slices, mid_slices, far_slices);
        }
    }
}

bool VkClusteredLightPass::ExecuteCull(u32 target_w, u32 target_h) {
    if (mode_ == ClusteredLightsMode::Off || dispatched_this_frame_) {
        return false;
    }
    dispatched_this_frame_ = true;
    DrainCompletedReadbacks(false);

    // B6-2: Fetch directly into `last_snapshot_` on fresh frames (zero per-frame vector deep copy!).
    bool fresh_snap = false;
    const u64 target_seq = pending_snap_seq_;
    pending_snap_seq_ = 0u;
    u64 ring_overwrites = 0u;
    using RingFetch = ClusteredLightSeqRing<ClusteredLightCpuSnapshot, 16u>::FetchResult;
    ClusteredLightCpuSnapshot fetched{};
    const RingFetch fetch_res = FetchClusteredLightSnapshot(target_seq, fetched, ring_overwrites);
    stats_.snap_overwrites = ring_overwrites;
    if (fetch_res == RingFetch::ExactSeq) {
        ++stats_.seq_sync_hits;
        last_snapshot_ = std::move(fetched);
        has_last_snapshot_ = true;
        fresh_snap = true;
    } else if (fetch_res == RingFetch::MissFallbackLatest) {
        ++stats_.seq_sync_misses;
        last_snapshot_ = std::move(fetched);
        has_last_snapshot_ = true;
        fresh_snap = true;
    } else if (fetch_res == RingFetch::LatestUnbound) {
        ++stats_.seq_fallback_latest;
        last_snapshot_ = std::move(fetched);
        has_last_snapshot_ = true;
        fresh_snap = true;
    } else {
        ++stats_.snap_misses;
        if (!has_last_snapshot_) {
            active_snap_valid_ = false;
            return false;
        }
        // Stale snapshot: never claim CPU 1 compacted this frame and do not shade from stale data
        // so legacy draws render seamlessly without missing/stale lights.
        last_snapshot_.cpu1_compacted = false;
    }
    const ClusteredLightCpuSnapshot& snap = last_snapshot_;

    // Live A/B Force Legacy zero-overhead cull skip: in Active mode (NOT Audit), once CPU 1 has
    // stopped compacting unshadowed lights (`!snap.cpu1_compacted`), skip light upload and
    // `vkCmdDispatch` completely (`0.000 ms` GPU) while keeping the single transition frame
    // (`snap.cpu1_compacted == true`) 100% flicker-free.
    {
        const auto& s = BbSettings::Get();
        const bool force_legacy =
            s.dbg_clustered_lights_force_legacy.load(std::memory_order_relaxed) ||
            BbUnifiedBisect::IsAllEverythingActive(s);
        if (ShouldSkipClusteredLightCullForForceLegacy(mode_, force_legacy, snap.cpu1_compacted)) {
            UpdateCpu1CompactGate();
            active_snap_valid_ = false;
            active_cpu1_compacted_ = false;
            return false;
        }
    }

    if (!EnsureGpuResources()) {
        active_snap_valid_ = false;
        return false;
    }
    if (mode_ == ClusteredLightsMode::Active) {
        (void)EnsureShadeResources();
    }
    UpdateCpu1CompactGate();

    const u32 slot_idx = ring_cursor_ % kClusteredLightFramesInFlight;
    ++ring_cursor_;
    auto& slot = ring_[slot_idx];
    if (slot.last_used_tick != 0u && !scheduler.IsFree(slot.last_used_tick)) {
        ++stats_.ring_waits;
        scheduler.Wait(slot.last_used_tick);
        DrainCompletedReadbacks(false);
    }

    const u32 upload_count =
        std::min<u32>(static_cast<u32>(snap.lights.size()), pool_.max_lights);
    const u32 extra_trunc =
        (snap.lights.size() > pool_.max_lights)
            ? static_cast<u32>(snap.lights.size() - pool_.max_lights)
            : 0u;
    const u32 upload_spots =
        std::min<u32>(static_cast<u32>(snap.spot_projs.size()), pool_.max_spots);
    const u32 extra_spot_trunc =
        (snap.spot_projs.size() > pool_.max_spots)
            ? static_cast<u32>(snap.spot_projs.size() - pool_.max_spots)
            : 0u;
    const u32 clamped_unsh = std::min<u32>(snap.unsh_light_count, upload_count);

    if (upload_count > 0u) {
        const u64 upload_bytes = static_cast<u64>(upload_count) * sizeof(GpuClusteredLight);
        std::memcpy(slot.lights_buf->mapped_data.data(), snap.lights.data(), upload_bytes);
        slot.lights_buf->Flush(0u, upload_bytes);
    }
    if (upload_spots > 0u) {
        const u64 spot_bytes = static_cast<u64>(upload_spots) * sizeof(GpuClusteredSpotProj);
        std::memcpy(slot.spot_proj_buf->mapped_data.data(), snap.spot_projs.data(), spot_bytes);
        slot.spot_proj_buf->Flush(0u, spot_bytes);
    }

    // Extract projection scales and depth planes from sealed GXCullContext Proj matrix.
    const float p00 = snap.proj_mat[0];
    const float p11 = snap.proj_mat[5];
    const float p22 = snap.proj_mat[10];
    const float p23 = snap.proj_mat[11];
    const float p32 = snap.proj_mat[14];
    float raw_near = snap.cam_near;
    float raw_far = snap.cam_far;
    if (std::isfinite(p22) && std::isfinite(p32) && p22 > 1.000001f && p32 < -1e-4f) {
        const float proj_near = -p32 / p22;
        const float proj_far = p32 / (1.0f - p22);
        if (std::isfinite(proj_near) && proj_near > 1e-4f && std::isfinite(proj_far) &&
            proj_far > proj_near * 2.0f) {
            raw_near = proj_near;
            raw_far = proj_far;
        }
    }
    const ClusterDepthParams dp = ComputeClusterDepthParams(raw_near, raw_far);
    const float safe_p00 = (std::isfinite(p00) && std::fabs(p00) > 1e-4f) ? std::fabs(p00) : 1.0f;
    const float safe_p11 = (std::isfinite(p11) && std::fabs(p11) > 1e-4f) ? std::fabs(p11) : 1.0f;

    const bool z_neg_fwd = std::isfinite(p23) && p23 < 0.0f;

    GpuClusterCullPushConstants pc{};
    pc.tiles_x = kClusterTilesX;
    pc.tiles_y = kClusterTilesY;
    pc.slices_z = kClusterSlicesZ;
    pc.light_count = upload_count;
    pc.max_per_cluster = pool_.max_lights_per_cluster;
    pc.max_indices = pool_.max_cluster_indices;
    pc.flags = kClusterCullFlagYTopPosNdc;
    if (z_neg_fwd) {
        pc.flags |= kClusterCullFlagZNegForward;
    }
    if (mode_ == ClusteredLightsMode::Active &&
        BbSettings::EffectiveVolumetricFogMode() <= 0) {
        // Phase B shades only unshadowed local lights (`lidx < unsh_light_count`), so skip
        // shadowed lights in cluster culling when Volumetric Fog is Off to preserve cluster slots
        // for dense distant streets. When Volumetric Fog is active, include shadowed lights
        // (bonfires/torches/lanterns) in the grid while `clustered_lights_shade.frag` still breaks
        // early at `lidx >= pc.unsh_light_count`.
        pc.flags |= kClusterCullFlagSkipShadowed;
    }
    pc.z_near = dp.z_near;
    pc.z_cluster_far = dp.z_cluster_far;
    pc.cam_far = dp.cam_far;
    pc.inv_proj_x = 1.0f / safe_p00;
    pc.inv_proj_y = 1.0f / safe_p11;
    pc.log_far_over_near = dp.log_far_over_near;

    // Decide whether to copy the 128-byte DeviceLocal stats buffer to HostCached readback:
    // always in Audit or on one-shot audit, at most every 100 ms during [AB-SNAPSHOT] (DC-5) or
    // overflow recovery (preventing 120-260 PCIe readbacks/s from distorting A/B telemetry),
    // or every ~1.5 s in Active mode for periodic health & stats (0 PCIe copies on 99% of frames!).
    const u64 now_ns = SteadyNowNs();
    const bool ab_snap_active =
        BbSettings::Get().dbg_ab_snapshot_active.load(std::memory_order_relaxed);
    const bool need_rb_copy =
        (mode_ == ClusteredLightsMode::Audit) || one_shot_rb_audit_pending_ ||
        ((ab_snap_active || recent_overflow_) && (now_ns - last_rb_copy_ns_ >= 100'000'000ULL)) ||
        (last_rb_copy_ns_ == 0u) || (now_ns - last_rb_copy_ns_ >= 1'500'000'000ULL);
    if (need_rb_copy) {
        last_rb_copy_ns_ = now_ns;
        pc.flags |= kClusterCullFlagWriteStats;
    }

    // Close any open graphics render pass cleanly before dispatching compute.
    scheduler.EndRendering();

    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Def_DirectLocalPbr);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(0x9A730C01ULL, [] { return std::string{"ClusteredLights:Cull [VULKAN-NATIVE]"}; });
    }

    const vk::Buffer lights_h = slot.lights_buf->Handle();
    const vk::Buffer grid_h = slot.grid_buf->Handle();
    const vk::Buffer indices_h = slot.indices_buf->Handle();
    const vk::Buffer stats_dev_h = slot.stats_dev_buf->Handle();
    const vk::Buffer stats_rb_h = slot.stats_rb_buf->Handle();
    const vk::Pipeline pipe = *cull_pipeline_;
    const vk::PipelineLayout layout = *cull_pipe_layout_;
    const bool do_init_white_ao = shade_res_ready_ && !white_1x1_cleared_ && bool(vk::Image(white_1x1_img_));
    const vk::Image white_ao_img_h = do_init_white_ao ? vk::Image(white_1x1_img_) : VK_NULL_HANDLE;
    if (do_init_white_ao) {
        white_1x1_cleared_ = true;
    }
    constexpr u32 kGroupsX =
        (kTotalClusters + kClusterCullWorkgroupSize - 1u) / kClusterCullWorkgroupSize;

    scheduler.RecordCrumb({.name = "ClusteredLights:Cull"}, [=](vk::CommandBuffer cmdbuf) {
        if (do_init_white_ao) {
            const vk::ImageSubresourceRange rng{vk::ImageAspectFlagBits::eColor, 0u, 1u, 0u, 1u};
            const vk::ImageMemoryBarrier2 to_dst{
                .srcStageMask = vk::PipelineStageFlagBits2::eTopOfPipe,
                .srcAccessMask = {},
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .oldLayout = vk::ImageLayout::eUndefined,
                .newLayout = vk::ImageLayout::eTransferDstOptimal,
                .image = white_ao_img_h,
                .subresourceRange = rng,
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .imageMemoryBarrierCount = 1u,
                .pImageMemoryBarriers = &to_dst,
            });
            const vk::ClearColorValue white_val{std::array<float, 4>{1.0f, 1.0f, 1.0f, 1.0f}};
            cmdbuf.clearColorImage(white_ao_img_h, vk::ImageLayout::eTransferDstOptimal, &white_val,
                                   1u, &rng);
            const vk::ImageMemoryBarrier2 to_ro{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderSampledRead,
                .oldLayout = vk::ImageLayout::eTransferDstOptimal,
                .newLayout = vk::ImageLayout::eShaderReadOnlyOptimal,
                .image = white_ao_img_h,
                .subresourceRange = rng,
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .imageMemoryBarrierCount = 1u,
                .pImageMemoryBarriers = &to_ro,
            });
        }
        if (need_rb_copy) {
            cmdbuf.fillBuffer(stats_dev_h, 0u, sizeof(GpuClusterCullStats), 0u);
            const vk::BufferMemoryBarrier2 pre_stats{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                                 vk::AccessFlagBits2::eShaderStorageWrite,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = stats_dev_h,
                .offset = 0u,
                .size = sizeof(GpuClusterCullStats),
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .bufferMemoryBarrierCount = 1u,
                .pBufferMemoryBarriers = &pre_stats,
            });
        }

        const std::array<vk::DescriptorBufferInfo, 4> buf_infos{{
            {lights_h, 0u, VK_WHOLE_SIZE},
            {grid_h, 0u, VK_WHOLE_SIZE},
            {indices_h, 0u, VK_WHOLE_SIZE},
            {stats_dev_h, 0u, sizeof(GpuClusterCullStats)},
        }};
        std::array<vk::WriteDescriptorSet, 4> writes{};
        for (u32 b = 0u; b < 4u; ++b) {
            writes[b] = {
                .dstBinding = b,
                .descriptorCount = 1u,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .pBufferInfo = &buf_infos[b],
            };
        }

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, pipe);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0u, writes);
        cmdbuf.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0u, sizeof(pc), &pc);
        cmdbuf.dispatch(kGroupsX, 1u, 1u);

        // Targeted post-cull buffer barriers on `grid_h`, `indices_h` (and `stats_dev_h` on readback).
        std::array<vk::BufferMemoryBarrier2, 3> post_bufs{};
        post_bufs[0] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader |
                            vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = grid_h,
            .offset = 0u,
            .size = VK_WHOLE_SIZE,
        };
        post_bufs[1] = {
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader |
                            vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .buffer = indices_h,
            .offset = 0u,
            .size = VK_WHOLE_SIZE,
        };
        u32 post_buf_count = 2u;
        if (need_rb_copy) {
            post_bufs[post_buf_count++] = {
                .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
                .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = stats_dev_h,
                .offset = 0u,
                .size = sizeof(GpuClusterCullStats),
            };
        }
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .bufferMemoryBarrierCount = post_buf_count,
            .pBufferMemoryBarriers = post_bufs.data(),
        });

        if (need_rb_copy) {
            const vk::BufferCopy rb_copy{
                .srcOffset = 0u,
                .dstOffset = 0u,
                .size = sizeof(GpuClusterCullStats),
            };
            cmdbuf.copyBuffer(stats_dev_h, stats_rb_h, 1u, &rb_copy);

            const vk::BufferMemoryBarrier2 post_copy{
                .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
                .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
                .dstStageMask = vk::PipelineStageFlagBits2::eHost,
                .dstAccessMask = vk::AccessFlagBits2::eHostRead,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = stats_rb_h,
                .offset = 0u,
                .size = sizeof(GpuClusterCullStats),
            };
            cmdbuf.pipelineBarrier2(vk::DependencyInfo{
                .bufferMemoryBarrierCount = 1u,
                .pBufferMemoryBarriers = &post_copy,
            });
        }
    });

    slot.last_used_tick = scheduler.CurrentTick();
    slot.pending_readback = need_rb_copy;
    slot.uploaded_light_count = upload_count;
    slot.uploaded_spot_count = upload_spots;
    slot.target_w = target_w;
    slot.target_h = target_h;

    const u32 total_trunc = snap.count_truncated + extra_trunc;
    const u32 total_spot_trunc = snap.spot_truncated + extra_spot_trunc;

    active_ring_slot_ = slot_idx;
    active_light_count_ = upload_count;
    active_unsh_light_count_ = clamped_unsh;
    active_spot_proj_count_ = upload_spots;
    active_rt_shadow_light_count_ = snap.rt_shadow_light_count;
    active_rt_cubemaps_bypassed_ = snap.rt_cubemaps_bypassed;
    active_snap_valid_ = fresh_snap;
    active_truncated_ = (total_trunc > 0u) || (total_spot_trunc > 0u);
    active_cpu1_compacted_ = snap.cpu1_compacted;
    active_z_neg_forward_ = z_neg_fwd;
    active_depth_params_ = dp;

    ++stats_.frames_culled;
    stats_.last_light_count = upload_count;
    stats_.last_unsh_light_count = clamped_unsh;
    stats_.lights_total_sum += upload_count;
    stats_.unsh_lights_sum += clamped_unsh;
    if (snap.cpu1_compacted) {
        ++stats_.cpu1_compacted_frames;
        stats_.cpu1_compacted_lights_sum += snap.cpu1_compacted_lights;
        ++periodic_.cpu1_compacted_frames;
    }

    ++periodic_.frames;
    periodic_.lights_total += upload_count;
    periodic_.unsh_pt_phys += snap.count_unsh_pt_phys;
    periodic_.unsh_pt_leg += snap.count_unsh_pt_leg;
    periodic_.sh_pt_phys += snap.count_sh_pt_phys;
    periodic_.sh_pt_leg += snap.count_sh_pt_leg;
    periodic_.unsh_spot += snap.count_unsh_spot;
    periodic_.sh_spot += snap.count_sh_spot;
    periodic_.line += snap.count_line;
    periodic_.muted += snap.count_muted;
    periodic_.skipped += snap.count_skipped;
    periodic_.truncated += total_trunc;
    periodic_.spot_truncated += total_spot_trunc;

    MaybeLogOneShotAudit(snap, pc, target_w, target_h);
    PublishTelemetrySnapshot();
    MaybeLogPeriodicStats();
    return true;
}

bool VkClusteredLightPass::ExecuteShade(const ClusteredLightShadeInputs& in) {
    if (mode_ != ClusteredLightsMode::Active || shaded_unshadowed_this_frame_ ||
        !dispatched_this_frame_) {
        return false;
    }
    const auto& s = BbSettings::Get();
    const bool force_legacy = s.dbg_clustered_lights_force_legacy.load(std::memory_order_relaxed) ||
                              BbUnifiedBisect::IsAllEverythingActive(s);
    if (!IsClusteredLightsShadeEffective(mode_, force_legacy, gpu_ready_ && !shade_init_failed_,
                                         active_snap_valid_, active_truncated_, recent_overflow_,
                                         active_cpu1_compacted_)) {
        return false;
    }

    if (active_unsh_light_count_ == 0u) {
        // Frame has 0 unshadowed local lights: nothing to shade, mark active so any stray draws skip.
        shaded_unshadowed_this_frame_ = true;
        ++stats_.frames_shaded_empty;
        return false;
    }

    if (s.dbg_bisect_skip_clustered_lights.load(std::memory_order_relaxed)) [[unlikely]] {
        // Unified Draw Bisector hide-only skip: hide ClusteredLights:Shade without falling back to Legacy.
        shaded_unshadowed_this_frame_ = true;
        return false;
    }

    // Stage PT-2C `Full Direct + Emissive` ReSTIR DI replaces raster local point/spot shading
    // cleanly without double-counting (in Split mode, caller clamps scissor to the left half).
    if (BbSettings::EffectiveRtRestirDiMode() >= 2 &&
        BbSettings::EffectiveRtRestirDiDebugMode() != 1) [[unlikely]] {
        shaded_unshadowed_this_frame_ = true;
        return false;
    }

    if (!in.depth_view || !in.normal_view || !in.mat_view || !in.spec_view ||
        !in.ssbo1_info.buffer) {
        return false;
    }

    const ShadePipelineKey pkey{
        .rt0 = in.rt0_format,
        .rt1 = in.rt1_format,
        .depth = in.depth_format,
        .stencil = in.stencil_format,
    };
    const vk::Pipeline pipe = GetOrCreateShadePipeline(pkey);
    if (!pipe) {
        return false;
    }

    const bool use_white_ao = !in.ao_view;
    const vk::ImageView eff_ao_view =
        use_white_ao ? (white_1x1_cleared_ ? *white_1x1_view_ : VK_NULL_HANDLE) : in.ao_view;
    const vk::ImageLayout eff_ao_layout =
        use_white_ao ? vk::ImageLayout::eShaderReadOnlyOptimal : in.ao_layout;
    if (!eff_ao_view) {
        return false;
    }

    auto& slot = ring_[active_ring_slot_];
    if (!slot.lights_buf || !slot.grid_buf || !slot.indices_buf || !slot.spot_proj_buf) {
        return false;
    }

    const bool use_rt_local = in.use_rt_local_shadows && bool(in.rt_local_diff_view);
    const vk::ImageView safe_dummy_view = white_1x1_cleared_ ? *white_1x1_view_ : eff_ao_view;

    GpuClusterShadePushConstants pc{};
    pc.tiles_x = kClusterTilesX;
    pc.tiles_y = kClusterTilesY;
    pc.slices_z = kClusterSlicesZ;
    pc.unsh_light_count = active_unsh_light_count_;
    pc.d0_dword_offset = in.d0_dword_offset;
    pc.flags = (in.viewport_y_flip ? kClusterShadeFlagYFlip : 0u) |
               (active_z_neg_forward_ ? kClusterShadeFlagZNegForward : 0u) |
               (use_rt_local ? kClusterShadeFlagUseRtLocalShadows : 0u) |
               ((use_rt_local && in.rt_local_split_right) ? kClusterShadeFlagRtLocalSplitRight
                                                          : 0u);
    pc.spot_proj_count = active_spot_proj_count_;
    pc.z_near = active_depth_params_.z_near;
    pc.inv_log_far_over_near = (active_depth_params_.log_far_over_near > 1e-6f)
                                   ? (1.0f / active_depth_params_.log_far_over_near)
                                   : 0.0f;
    pc.jitter_ndc_x = in.jitter_ndc_x;
    pc.jitter_ndc_y = in.jitter_ndc_y;

    // Inline markers ONLY: we are inside `ps_3fe9e964`'s already-open 2-MRT HDR RenderPass, so
    // neither `HudMarkPass` nor `prof->Mark` may call `scheduler.EndRendering()` before `draw()`.
    GpuProfiler::HudOnSubPassChange(&scheduler, BbStats::GpuSub_Def_DirectLocalPbr);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->MarkInline(0x9A730C02ULL,
                         [] { return std::string{"ClusteredLights:Shade [VULKAN-NATIVE]"}; });
    }

    const vk::PipelineLayout layout = *shade_pipe_layout_;
    const vk::Viewport draw_vp =
        (std::fabs(in.viewport.width) > 0.5f && std::fabs(in.viewport.height) > 0.5f)
            ? in.viewport
            : vk::Viewport{
                  .x = 0.0f,
                  .y = in.viewport_y_flip ? static_cast<float>(in.target_h) : 0.0f,
                  .width = static_cast<float>(in.target_w),
                  .height = in.viewport_y_flip ? -static_cast<float>(in.target_h)
                                               : static_cast<float>(in.target_h),
                  .minDepth = 0.0f,
                  .maxDepth = 1.0f,
              };
    const vk::Rect2D draw_scissor =
        (in.scissor.extent.width > 0u && in.scissor.extent.height > 0u)
            ? in.scissor
            : vk::Rect2D{.offset = {0, 0}, .extent = {in.target_w, in.target_h}};

    const std::array<vk::DescriptorBufferInfo, 5> buf_infos{{
        {slot.lights_buf->Handle(), 0u, VK_WHOLE_SIZE},
        {slot.grid_buf->Handle(), 0u, VK_WHOLE_SIZE},
        {slot.indices_buf->Handle(), 0u, VK_WHOLE_SIZE},
        {slot.spot_proj_buf->Handle(), 0u, VK_WHOLE_SIZE},
        in.ssbo1_info,
    }};
    const std::array<vk::DescriptorImageInfo, 9> img_infos{{
        {.imageView = in.depth_view, .imageLayout = in.depth_layout},
        {.imageView = in.normal_view, .imageLayout = in.normal_layout},
        {.imageView = in.mat_view, .imageLayout = in.mat_layout},
        {.imageView = in.spec_view, .imageLayout = in.spec_layout},
        {.imageView = eff_ao_view, .imageLayout = eff_ao_layout},
        {.sampler = *point_sampler_},
        {.sampler = *linear_sampler_},
        {.imageView = use_rt_local ? in.rt_local_diff_view : safe_dummy_view,
         .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
        {.imageView = use_rt_local ? in.rt_local_spec_view : safe_dummy_view,
         .imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal},
    }};

    scheduler.RecordCrumb({.name = "ClusteredLights:Shade"}, [=](vk::CommandBuffer cmdbuf) {
        std::array<vk::WriteDescriptorSet, 14> writes{};
        for (u32 b = 0u; b < 5u; ++b) {
            writes[b] = {
                .dstBinding = b,
                .descriptorCount = 1u,
                .descriptorType = vk::DescriptorType::eStorageBuffer,
                .pBufferInfo = &buf_infos[b],
            };
        }
        for (u32 b = 0u; b < 5u; ++b) {
            writes[5u + b] = {
                .dstBinding = 5u + b,
                .descriptorCount = 1u,
                .descriptorType = vk::DescriptorType::eSampledImage,
                .pImageInfo = &img_infos[b],
            };
        }
        writes[10] = {
            .dstBinding = 10u,
            .descriptorCount = 1u,
            .descriptorType = vk::DescriptorType::eSampler,
            .pImageInfo = &img_infos[5],
        };
        writes[11] = {
            .dstBinding = 11u,
            .descriptorCount = 1u,
            .descriptorType = vk::DescriptorType::eSampler,
            .pImageInfo = &img_infos[6],
        };
        writes[12] = {
            .dstBinding = 12u,
            .descriptorCount = 1u,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .pImageInfo = &img_infos[7],
        };
        writes[13] = {
            .dstBinding = 13u,
            .descriptorCount = 1u,
            .descriptorType = vk::DescriptorType::eSampledImage,
            .pImageInfo = &img_infos[8],
        };

        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, pipe);
        cmdbuf.setViewport(0u, draw_vp);
        cmdbuf.setScissor(0u, draw_scissor);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, layout, 0u, writes);
        cmdbuf.pushConstants(layout,
                             vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                             0u, sizeof(pc), &pc);
        cmdbuf.draw(3u, 1u, 0u, 0u);
    });

    // Keep the active ring slot alive until this shade submission completes as well.
    slot.last_used_tick = scheduler.CurrentTick();
    shaded_unshadowed_this_frame_ = true;
    last_shade_ao_view_ = eff_ao_view;
    last_shade_ao_img_index_ = use_white_ao ? 0u : in.ao_img_index;
    last_shade_ao_fmt_ = use_white_ao ? vk::Format::eR8Unorm : in.ao_format;
    last_shade_ao_w_ = use_white_ao ? 1u : in.ao_width;
    last_shade_ao_h_ = use_white_ao ? 1u : in.ao_height;
    last_shade_ao_from_slot33_ = !use_white_ao && in.ao_from_slot33;
    ++stats_.frames_shaded;
    ++periodic_.shaded_frames;

    if (!one_shot_shade_audit_logged_) {
        one_shot_shade_audit_logged_ = true;
        std::fprintf(stderr,
                     "[VkClusteredLightPass][audit-shade] tgt=%ux%u unsh=%u/%u spots=%u "
                     "d0=%u yFlip=%u zNeg=%u rt=(%d,%d) ds=(%d,%d) ao_view=%p(%s %s %ux%u) "
                     "cpu1Compact=%u\n",
                     in.target_w, in.target_h, active_unsh_light_count_, active_light_count_,
                     active_spot_proj_count_, in.d0_dword_offset, in.viewport_y_flip ? 1u : 0u,
                     active_z_neg_forward_ ? 1u : 0u, static_cast<int>(in.rt0_format),
                     static_cast<int>(in.rt1_format), static_cast<int>(in.depth_format),
                     static_cast<int>(in.stencil_format), static_cast<const void*>(eff_ao_view),
                     use_white_ao ? "white1x1(ssaoOff)"
                                  : (in.ao_from_slot33 ? "slot33(ssao)" : "fb"),
                     vk::to_string(last_shade_ao_fmt_).c_str(), last_shade_ao_w_, last_shade_ao_h_,
                     active_cpu1_compacted_ ? 1u : 0u);
    }

    UpdateCpu1CompactGate();
    PublishTelemetrySnapshot();
    return true;
}

vk::Buffer VkClusteredLightPass::ActiveLightsBuffer() const noexcept {
    return (gpu_ready_ && ring_[active_ring_slot_].lights_buf)
               ? ring_[active_ring_slot_].lights_buf->Handle()
               : VK_NULL_HANDLE;
}

vk::Buffer VkClusteredLightPass::ActiveSpotProjBuffer() const noexcept {
    return (gpu_ready_ && ring_[active_ring_slot_].spot_proj_buf)
               ? ring_[active_ring_slot_].spot_proj_buf->Handle()
               : VK_NULL_HANDLE;
}

vk::Buffer VkClusteredLightPass::ActiveGridBuffer() const noexcept {
    return (gpu_ready_ && ring_[active_ring_slot_].grid_buf)
               ? ring_[active_ring_slot_].grid_buf->Handle()
               : VK_NULL_HANDLE;
}

vk::Buffer VkClusteredLightPass::ActiveIndicesBuffer() const noexcept {
    return (gpu_ready_ && ring_[active_ring_slot_].indices_buf)
               ? ring_[active_ring_slot_].indices_buf->Handle()
               : VK_NULL_HANDLE;
}

void VkClusteredLightPass::MaybeLogOneShotAudit(const ClusteredLightCpuSnapshot& snap,
                                                const GpuClusterCullPushConstants& pc,
                                                u32 target_w, u32 target_h) {
    if (!one_shot_audit_logged_ && !snap.lights.empty()) {
        one_shot_audit_logged_ = true;
        one_shot_rb_audit_pending_ = true;

        std::fprintf(stderr,
                     "[VkClusteredLightPass][audit] tgt=%ux%u cam=%ux%u fovY=%.3f "
                     "Proj(P00=%.4f P11=%.4f P22=%.5f P23=%.1f P32=%.5f) "
                     "z(near=%.3f cFar=%.1f camFar=%.1f) "
                     "lights=%zu(unsh=%u raw=%u: unshPt=%uP+%uL shPt=%uP+%uL unshSp=%u shSp=%u "
                     "spots=%zu line=%u muted=%u skip=%u cpu1Compact=%u)\n",
                     target_w, target_h, snap.cam_width, snap.cam_height, snap.fov_y,
                     snap.proj_mat[0], snap.proj_mat[5], snap.proj_mat[10], snap.proj_mat[11],
                     snap.proj_mat[14], pc.z_near, pc.z_cluster_far, pc.cam_far,
                     snap.lights.size(), snap.unsh_light_count, snap.raw_input_count,
                     snap.count_unsh_pt_phys, snap.count_unsh_pt_leg, snap.count_sh_pt_phys,
                     snap.count_sh_pt_leg, snap.count_unsh_spot, snap.count_sh_spot,
                     snap.spot_projs.size(), snap.count_line, snap.count_muted, snap.count_skipped,
                     snap.cpu1_compacted ? 1u : 0u);

        for (const auto& l : snap.lights) {
            const u32 t = l.meta[0] & kClusterLightTypeMask;
            if (t == static_cast<u32>(ClusteredLightType::PointPhysical) ||
                t == static_cast<u32>(ClusteredLightType::PointLegacy)) {
                float rim_pow = 0.0f;
                std::memcpy(&rim_pow, &l.meta[1], sizeof(float));
                std::fprintf(stderr,
                             "[VkClusteredLightPass][audit-pt] type=%s bkt=0x%02x sh=%u "
                             "posV=(%.2f,%.2f,%.2f) r=%.2f posW=(%.2f,%.2f,%.2f) "
                             "diff=(%.2f,%.2f,%.2f) specExp=%.1f rim=(%.2f,%.2f)\n",
                             LightTypeName(l.meta[0]), (l.meta[0] >> 8u) & 0xFFu,
                             (l.meta[0] & kClusterLightFlagShadowed) ? 1u : 0u,
                             l.pos_view_radius[0], l.pos_view_radius[1], l.pos_view_radius[2],
                             l.pos_view_radius[3], l.pos_world_inv_r2[0], l.pos_world_inv_r2[1],
                             l.pos_world_inv_r2[2], l.diff_color_spec_exp[0],
                             l.diff_color_spec_exp[1], l.diff_color_spec_exp[2],
                             l.diff_color_spec_exp[3], l.spec_color_rim_scale[3], rim_pow);
                break;
            }
        }
    }

    // Independent one-shot spotlight audit so `[audit-sp]` fires on the first real scene spotlight
    // even if `[audit]` fired earlier on a loading screen with `unshSp=0`.
    if (!one_shot_sp_audit_logged_ && !snap.lights.empty()) {
        for (const auto& l : snap.lights) {
            const u32 t = l.meta[0] & kClusterLightTypeMask;
            if (t == static_cast<u32>(ClusteredLightType::SpotPhysical) ||
                t == static_cast<u32>(ClusteredLightType::SpotLegacy)) {
                one_shot_sp_audit_logged_ = true;
                const u32 sp_idx = UnpackClusterLightSpotProjIdx(l.meta[0]);
                const float cull_r = ComputeClusterLightCullRadius(
                    static_cast<ClusteredLightType>(t), l.pos_view_radius[3], l.spot_dir_cos[3]);
                std::fprintf(stderr,
                             "[VkClusteredLightPass][audit-sp] type=%s bkt=0x%02x sh=%u spIdx=%u "
                             "posV=(%.2f,%.2f,%.2f) r=%.2f cullR=%.2f dirV=(%.3f,%.3f,%.3f) "
                             "cosOuter=%.4f\n",
                             LightTypeName(l.meta[0]), (l.meta[0] >> 8u) & 0xFFu,
                             (l.meta[0] & kClusterLightFlagShadowed) ? 1u : 0u, sp_idx,
                             l.pos_view_radius[0], l.pos_view_radius[1], l.pos_view_radius[2],
                             l.pos_view_radius[3], cull_r, l.spot_dir_cos[0], l.spot_dir_cos[1],
                             l.spot_dir_cos[2], l.spot_dir_cos[3]);
                break;
            }
        }
    }
}

void VkClusteredLightPass::MaybeLogPeriodicStats() {
    const u64 now = SteadyNowNs();
    if (now - last_periodic_log_ns_ < 5'000'000'000ULL) {
        return;
    }
    last_periodic_log_ns_ = now;
    LogSummary("5s");
    periodic_ = {};
}

void VkClusteredLightPass::LogSummary(const char* reason) {
    const double nf = (periodic_.frames > 0u) ? static_cast<double>(periodic_.frames) : 1.0;
    const double nrb = (periodic_.readbacks > 0u) ? static_cast<double>(periodic_.readbacks) : 1.0;
    const double nlf =
        (periodic_.legacy_frames > 0u) ? static_cast<double>(periodic_.legacy_frames) : 1.0;
    const double avg_non_empty_clusters =
        (periodic_.readbacks > 0u) ? (static_cast<double>(periodic_.non_empty_clusters) / nrb)
                                   : static_cast<double>(stats_.last_non_empty_clusters);
    const double avg_indices =
        (periodic_.readbacks > 0u) ? (static_cast<double>(periodic_.indices_written) / nrb)
                                   : static_cast<double>(stats_.last_indices_written);
    const double avg_per_non_empty =
        (periodic_.non_empty_clusters > 0u)
            ? (static_cast<double>(periodic_.indices_written) /
               static_cast<double>(periodic_.non_empty_clusters))
            : ((stats_.last_non_empty_clusters > 0u)
                   ? (static_cast<double>(stats_.last_indices_written) /
                      static_cast<double>(stats_.last_non_empty_clusters))
                   : 0.0);

    u64 dropped_snaps = 0u;
    {
        std::scoped_lock lk{g_clustered_snap_mutex};
        dropped_snaps = g_clustered_snap_ring.Overwrites();
    }
    const bool force_legacy =
        BbSettings::Get().dbg_clustered_lights_force_legacy.load(std::memory_order_relaxed);

    std::fprintf(stderr,
                 "[VkClusteredLightPass][%s] mode=%s%s frames=%llu(tot=%llu shaded=%llu cpu1Cmp=%llu) "
                 "lights/f=%.1f(unshPt=%.1fP+%.1fL shPt=%.1fP+%.1fL sp=%.1f+%.1fsh line=%.1f muted=%.1f skip=%.1f trunc=%llu+%llusp) | "
                 "grid(rb=%llu nonEmpty=%.1f/%u idx=%.1f/%u avgPerNE=%.2f peakMax=%u ovf=%llu clamp=%llu) | "
                 "legacyAcc/f(dirIbl=%.1f unshPt=%.1f shPt=%.1f sp=%.1f line=%.1f oth=%.1f skip=%.1f) | "
                 "seq_sync=%llu/%llu(fb=%llu) ring_waits=%llu snap_miss=%llu drop=%llu\n",
                 reason, ModeName(mode_), force_legacy ? "(ForceLegacy)" : "",
                 static_cast<unsigned long long>(periodic_.frames),
                 static_cast<unsigned long long>(stats_.frames_culled),
                 static_cast<unsigned long long>(periodic_.shaded_frames),
                 static_cast<unsigned long long>(periodic_.cpu1_compacted_frames),
                 static_cast<double>(periodic_.lights_total) / nf,
                 static_cast<double>(periodic_.unsh_pt_phys) / nf,
                 static_cast<double>(periodic_.unsh_pt_leg) / nf,
                 static_cast<double>(periodic_.sh_pt_phys) / nf,
                 static_cast<double>(periodic_.sh_pt_leg) / nf,
                 static_cast<double>(periodic_.unsh_spot) / nf,
                 static_cast<double>(periodic_.sh_spot) / nf,
                 static_cast<double>(periodic_.line) / nf,
                 static_cast<double>(periodic_.muted) / nf,
                 static_cast<double>(periodic_.skipped) / nf,
                 static_cast<unsigned long long>(periodic_.truncated),
                 static_cast<unsigned long long>(periodic_.spot_truncated),
                 static_cast<unsigned long long>(periodic_.readbacks), avg_non_empty_clusters,
                 kTotalClusters, avg_indices, pool_.max_cluster_indices * 2u, avg_per_non_empty,
                 periodic_.peak_max_per_cluster,
                 static_cast<unsigned long long>(periodic_.overflow_count),
                 static_cast<unsigned long long>(periodic_.clamped_clusters),
                 static_cast<double>(periodic_.legacy_dir_ibl) / nlf,
                 static_cast<double>(periodic_.legacy_unsh_pt) / nlf,
                 static_cast<double>(periodic_.legacy_sh_pt) / nlf,
                 static_cast<double>(periodic_.legacy_spot) / nlf,
                 static_cast<double>(periodic_.legacy_line) / nlf,
                 static_cast<double>(periodic_.legacy_other) / nlf,
                 static_cast<double>(periodic_.legacy_skipped) / nlf,
                 static_cast<unsigned long long>(stats_.seq_sync_hits),
                 static_cast<unsigned long long>(stats_.seq_sync_misses),
                 static_cast<unsigned long long>(stats_.seq_fallback_latest),
                 static_cast<unsigned long long>(stats_.ring_waits),
                 static_cast<unsigned long long>(stats_.snap_misses),
                 static_cast<unsigned long long>(dropped_snaps));
}

} // namespace Vulkan

// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 2 (v1.3.8): GPU Clustered Light Culling (Forward+ 3D Light Grid) — Compute Pass & Audit.

#include "render/vk_clustered_lights.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>

#include "bbgpu/shaders/cluster_light_cull_comp.h"
#include "render/scheduler.h"
#include "render/vk_gpu_profiler.h"
#include "shim/bbport_toggles.h"
#include "vulkan/instance.h"
#include "vulkan/platform.h"
#include "vulkan/shader_module.h"

namespace Vulkan {

namespace {

std::atomic<bool> g_clustered_lights_enabled{false};
std::mutex g_clustered_snap_mutex;
constexpr size_t kMaxQueuedSnapshots = 4u;
std::deque<ClusteredLightCpuSnapshot> g_clustered_snap_fifo;
u64 g_clustered_snap_dropped = 0u;
u64 g_clustered_snap_seq = 0u;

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
        return "Active(PhaseA-Audit)";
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

[[nodiscard]] bool PopFifoClusteredLightSnapshot(ClusteredLightCpuSnapshot& out) {
    std::scoped_lock lk{g_clustered_snap_mutex};
    if (g_clustered_snap_fifo.empty()) {
        return false;
    }
    out = std::move(g_clustered_snap_fifo.front());
    g_clustered_snap_fifo.pop_front();
    return true;
}

void ClearSnapshotQueue() {
    std::scoped_lock lk{g_clustered_snap_mutex};
    g_clustered_snap_fifo.clear();
    g_clustered_snap_dropped = 0u;
}

} // namespace

bool ClusteredLightsEnabledGlobal() noexcept {
    return g_clustered_lights_enabled.load(std::memory_order_relaxed);
}

void PublishClusteredLightSnapshotGlobal(ClusteredLightCpuSnapshot&& snapshot) {
    if (!g_clustered_lights_enabled.load(std::memory_order_relaxed)) {
        return;
    }
    std::scoped_lock lk{g_clustered_snap_mutex};
    snapshot.seq = ++g_clustered_snap_seq;
    if (g_clustered_snap_fifo.size() >= kMaxQueuedSnapshots) {
        g_clustered_snap_fifo.pop_front();
        ++g_clustered_snap_dropped;
    }
    g_clustered_snap_fifo.push_back(std::move(snapshot));
}

LegacyLightAccCategory ClassifyLegacyLightAccPsHash(u64 ps_hash) noexcept {
    switch (ps_hash) {
    // Fullscreen Directional + IBL passes (kept as fullscreen passes in Step 2.2)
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

VkClusteredLightPass::VkClusteredLightPass(const Instance& instance_, Scheduler& scheduler_)
    : instance{instance_}, scheduler{scheduler_} {
    mode_ = ParseClusteredLightsModeEnv(std::getenv("BB_GPU_CLUSTERED_LIGHTS"));
    pool_ = ComputeClusteredLightPoolProfile(instance.IsTightVramDevice());

    ClearSnapshotQueue();
    if (mode_ == ClusteredLightsMode::Off) {
        g_clustered_lights_enabled.store(false, std::memory_order_release);
        return;
    }

    g_clustered_lights_enabled.store(true, std::memory_order_release);
    last_periodic_log_ns_ = SteadyNowNs();
    std::fprintf(stderr,
                 "[VkClusteredLightPass] init mode=%s grid=%ux%ux%u(%u) pool=%s"
                 "(maxLights=%u maxPerCluster=%u maxIdx=%u ring=%u %.2f MiB)\n",
                 ModeName(mode_), kClusterTilesX, kClusterTilesY, kClusterSlicesZ, kTotalClusters,
                 pool_.tight_vram ? "compact(<=6.5GiB)" : "full", pool_.max_lights,
                 pool_.max_lights_per_cluster, pool_.max_cluster_indices, pool_.ring_slots,
                 static_cast<double>(pool_.total_ring_bytes) / (1024.0 * 1024.0));
}

VkClusteredLightPass::~VkClusteredLightPass() {
    g_clustered_lights_enabled.store(false, std::memory_order_release);
    if (gpu_ready_) {
        scheduler.Finish();
        DrainCompletedReadbacks(true);
    }
    if (stats_.frames_culled > 0u || stats_.snap_misses > 0u) {
        LogSummary("shutdown");
    }
    for (auto& slot : ring_) {
        slot.stats_buf.reset();
        slot.indices_buf.reset();
        slot.grid_buf.reset();
        slot.lights_buf.reset();
    }
    cull_pipeline_.reset();
    cull_pipe_layout_.reset();
    cull_dsl_.reset();
    ClearSnapshotQueue();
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
        ++periodic_.legacy_frames;
    }
    cur_frame_legacy_ = {};
    cur_frame_saw_legacy_ = false;
    dispatched_this_frame_ = false;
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
        std::fprintf(stderr, "[VkClusteredLightPass] ERROR: failed to compile cluster_light_cull.comp\n");
        gpu_init_failed_ = true;
        return false;
    }
    cull_pipeline_ = Check(dev.createComputePipelineUnique(
        {}, vk::ComputePipelineCreateInfo{
                .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                          .module = mod,
                          .pName = "main"},
                .layout = *cull_pipe_layout_,
            }));
    dev.destroyShaderModule(mod);

    const u64 lights_bytes = static_cast<u64>(pool_.max_lights) * sizeof(GpuClusteredLight);
    const u64 grid_bytes = static_cast<u64>(kTotalClusters) * sizeof(GpuClusterGridEntry);
    const u64 indices_bytes = static_cast<u64>(pool_.max_cluster_indices) * sizeof(u32);
    const u64 stats_bytes = sizeof(GpuClusterCullStats);

    for (u32 i = 0u; i < kClusteredLightFramesInFlight; ++i) {
        auto& slot = ring_[i];
        slot.lights_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, lights_bytes, VideoCore::MemoryType::HostUncached, "ClusteredLightsSSBO");
        slot.grid_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, grid_bytes, VideoCore::MemoryType::DeviceLocal, "ClusteredLightGridSSBO");
        slot.indices_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, indices_bytes, VideoCore::MemoryType::DeviceLocal,
            "ClusteredLightIndicesSSBO");
        slot.stats_buf = std::make_unique<VideoCore::Buffer>(
            instance, 0, stats_bytes, VideoCore::MemoryType::HostCached,
            "ClusteredLightStatsReadback");
        slot.last_used_tick = 0u;
        slot.pending_readback = false;
    }

    gpu_ready_ = true;
    return true;
}

void VkClusteredLightPass::DrainCompletedReadbacks(bool force_all) {
    if (!gpu_ready_) {
        return;
    }
    for (auto& slot : ring_) {
        if (!slot.pending_readback || !slot.stats_buf || slot.stats_buf->mapped_data.size() < sizeof(GpuClusterCullStats)) {
            continue;
        }
        if (!force_all && slot.last_used_tick != 0u && !scheduler.IsFree(slot.last_used_tick)) {
            continue;
        }
        slot.stats_buf->Invalidate(0u, sizeof(GpuClusterCullStats));
        GpuClusterCullStats st{};
        std::memcpy(&st, slot.stats_buf->mapped_data.data(), sizeof(st));
        slot.pending_readback = false;

        ++stats_.readbacks_completed;
        stats_.total_overflow_events += st.overflow_count;
        stats_.peak_lights_per_cluster =
            std::max(stats_.peak_lights_per_cluster, st.max_lights_per_cluster);
        stats_.last_non_empty_clusters = st.non_empty_clusters;
        stats_.last_indices_written = st.total_indices_written;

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
                         "[VkClusteredLightPass][audit-rb] lights=%u tgt=%ux%u "
                         "nonEmpty=%u/%u (%.1f%%) idx=%u/%u avgPerNonEmpty=%.2f max=%u "
                         "ovf=%u clamped=%u slices(near[0..7]=%u mid[8..15]=%u far[16..23]=%u)\n",
                         slot.uploaded_light_count, slot.target_w, slot.target_h,
                         st.non_empty_clusters, kTotalClusters,
                         100.0 * static_cast<double>(st.non_empty_clusters) /
                             static_cast<double>(kTotalClusters),
                         st.total_indices_written, pool_.max_cluster_indices, avg_non_empty,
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

    ClusteredLightCpuSnapshot snap{};
    if (PopFifoClusteredLightSnapshot(snap)) {
        last_snapshot_ = snap;
        has_last_snapshot_ = true;
    } else {
        ++stats_.snap_misses;
        if (!has_last_snapshot_) {
            return false;
        }
        snap = last_snapshot_;
    }

    if (!EnsureGpuResources()) {
        return false;
    }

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
    if (upload_count > 0u) {
        const u64 upload_bytes = static_cast<u64>(upload_count) * sizeof(GpuClusteredLight);
        std::memcpy(slot.lights_buf->mapped_data.data(), snap.lights.data(), upload_bytes);
        slot.lights_buf->Flush(0u, upload_bytes);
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

    GpuClusterCullPushConstants pc{};
    pc.tiles_x = kClusterTilesX;
    pc.tiles_y = kClusterTilesY;
    pc.slices_z = kClusterSlicesZ;
    pc.light_count = upload_count;
    pc.max_per_cluster = pool_.max_lights_per_cluster;
    pc.max_indices = pool_.max_cluster_indices;
    pc.flags = kClusterCullFlagYTopPosNdc;
    if (std::isfinite(p23) && p23 < 0.0f) {
        pc.flags |= kClusterCullFlagZNegForward;
    }
    pc.z_near = dp.z_near;
    pc.z_cluster_far = dp.z_cluster_far;
    pc.cam_far = dp.cam_far;
    pc.inv_proj_x = 1.0f / safe_p00;
    pc.inv_proj_y = 1.0f / safe_p11;
    pc.log_far_over_near = dp.log_far_over_near;

    // Close any open graphics render pass cleanly before dispatching compute.
    scheduler.EndRendering();

    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Def_DirectLocalPbr);
    if (auto* prof = GpuProfiler::Get(); prof && prof->Records(&scheduler)) {
        prof->Mark(0x9A730C01ULL, [] { return std::string{"ClusteredLights:Cull [VULKAN-NATIVE]"}; });
    }

    const vk::Buffer lights_h = slot.lights_buf->Handle();
    const vk::Buffer grid_h = slot.grid_buf->Handle();
    const vk::Buffer indices_h = slot.indices_buf->Handle();
    const vk::Buffer stats_h = slot.stats_buf->Handle();
    const vk::Pipeline pipe = *cull_pipeline_;
    const vk::PipelineLayout layout = *cull_pipe_layout_;
    constexpr u32 kGroupsX = (kTotalClusters + kClusterCullWorkgroupSize - 1u) / kClusterCullWorkgroupSize;

    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        cmdbuf.fillBuffer(stats_h, 0u, sizeof(GpuClusterCullStats), 0u);
        const vk::MemoryBarrier2 pre_barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                             vk::AccessFlagBits2::eShaderStorageWrite,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &pre_barrier,
        });

        const std::array<vk::DescriptorBufferInfo, 4> buf_infos{{
            {lights_h, 0u, VK_WHOLE_SIZE},
            {grid_h, 0u, VK_WHOLE_SIZE},
            {indices_h, 0u, VK_WHOLE_SIZE},
            {stats_h, 0u, sizeof(GpuClusterCullStats)},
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

        const vk::MemoryBarrier2 post_barrier{
            .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eFragmentShader |
                            vk::PipelineStageFlagBits2::eComputeShader |
                            vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead |
                             vk::AccessFlagBits2::eHostRead,
        };
        cmdbuf.pipelineBarrier2(vk::DependencyInfo{
            .memoryBarrierCount = 1u,
            .pMemoryBarriers = &post_barrier,
        });
    });

    slot.last_used_tick = scheduler.CurrentTick();
    slot.pending_readback = true;
    slot.uploaded_light_count = upload_count;
    slot.target_w = target_w;
    slot.target_h = target_h;

    active_ring_slot_ = slot_idx;
    active_light_count_ = upload_count;
    active_depth_params_ = dp;

    ++stats_.frames_culled;
    stats_.last_light_count = upload_count;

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
    periodic_.truncated += snap.count_truncated + extra_trunc;

    MaybeLogOneShotAudit(snap, pc, target_w, target_h);
    MaybeLogPeriodicStats();
    return true;
}

vk::Buffer VkClusteredLightPass::ActiveLightsBuffer() const noexcept {
    return (gpu_ready_ && ring_[active_ring_slot_].lights_buf)
               ? ring_[active_ring_slot_].lights_buf->Handle()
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
    if (one_shot_audit_logged_ || snap.lights.empty()) {
        return;
    }
    one_shot_audit_logged_ = true;
    one_shot_rb_audit_pending_ = true;

    std::fprintf(stderr,
                 "[VkClusteredLightPass][audit] tgt=%ux%u cam=%ux%u fovY=%.3f "
                 "Proj(P00=%.4f P11=%.4f P22=%.5f P23=%.1f P32=%.5f) "
                 "z(near=%.3f cFar=%.1f camFar=%.1f) "
                 "lights=%zu(raw=%u: unshPt=%uP+%uL shPt=%uP+%uL unshSp=%u shSp=%u line=%u muted=%u skip=%u)\n",
                 target_w, target_h, snap.cam_width, snap.cam_height, snap.fov_y,
                 snap.proj_mat[0], snap.proj_mat[5], snap.proj_mat[10], snap.proj_mat[11],
                 snap.proj_mat[14], pc.z_near, pc.z_cluster_far, pc.cam_far,
                 snap.lights.size(), snap.raw_input_count,
                 snap.count_unsh_pt_phys, snap.count_unsh_pt_leg,
                 snap.count_sh_pt_phys, snap.count_sh_pt_leg,
                 snap.count_unsh_spot, snap.count_sh_spot,
                 snap.count_line, snap.count_muted, snap.count_skipped);

    const GpuClusteredLight* sample_pt = nullptr;
    const GpuClusteredLight* sample_sp = nullptr;
    for (const auto& l : snap.lights) {
        const u32 t = l.meta[0] & kClusterLightTypeMask;
        if (!sample_pt && (t == static_cast<u32>(ClusteredLightType::PointPhysical) ||
                           t == static_cast<u32>(ClusteredLightType::PointLegacy))) {
            sample_pt = &l;
        }
        if (!sample_sp && (t == static_cast<u32>(ClusteredLightType::SpotPhysical) ||
                           t == static_cast<u32>(ClusteredLightType::SpotLegacy))) {
            sample_sp = &l;
        }
        if (sample_pt && sample_sp) {
            break;
        }
    }
    if (sample_pt) {
        float rim_pow = 0.0f;
        std::memcpy(&rim_pow, &sample_pt->meta[1], sizeof(float));
        std::fprintf(stderr,
                     "[VkClusteredLightPass][audit-pt] type=%s bkt=0x%02x sh=%u "
                     "posV=(%.2f,%.2f,%.2f) r=%.2f posW=(%.2f,%.2f,%.2f) "
                     "diff=(%.2f,%.2f,%.2f) specExp=%.1f rim=(%.2f,%.2f)\n",
                     LightTypeName(sample_pt->meta[0]), (sample_pt->meta[0] >> 8u) & 0xFFu,
                     (sample_pt->meta[0] & kClusterLightFlagShadowed) ? 1u : 0u,
                     sample_pt->pos_view_radius[0], sample_pt->pos_view_radius[1],
                     sample_pt->pos_view_radius[2], sample_pt->pos_view_radius[3],
                     sample_pt->pos_world_inv_r2[0], sample_pt->pos_world_inv_r2[1],
                     sample_pt->pos_world_inv_r2[2], sample_pt->diff_color_spec_exp[0],
                     sample_pt->diff_color_spec_exp[1], sample_pt->diff_color_spec_exp[2],
                     sample_pt->diff_color_spec_exp[3], sample_pt->spec_color_rim_scale[3], rim_pow);
    }
    if (sample_sp) {
        std::fprintf(stderr,
                     "[VkClusteredLightPass][audit-sp] type=%s bkt=0x%02x sh=%u "
                     "posV=(%.2f,%.2f,%.2f) r=%.2f dirV=(%.3f,%.3f,%.3f) cosOuter=%.4f\n",
                     LightTypeName(sample_sp->meta[0]), (sample_sp->meta[0] >> 8u) & 0xFFu,
                     (sample_sp->meta[0] & kClusterLightFlagShadowed) ? 1u : 0u,
                     sample_sp->pos_view_radius[0], sample_sp->pos_view_radius[1],
                     sample_sp->pos_view_radius[2], sample_sp->pos_view_radius[3],
                     sample_sp->spot_dir_cos[0], sample_sp->spot_dir_cos[1],
                     sample_sp->spot_dir_cos[2], sample_sp->spot_dir_cos[3]);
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
    const double avg_non_empty_clusters = static_cast<double>(periodic_.non_empty_clusters) / nrb;
    const double avg_indices = static_cast<double>(periodic_.indices_written) / nrb;
    const double avg_per_non_empty =
        (periodic_.non_empty_clusters > 0u)
            ? (static_cast<double>(periodic_.indices_written) /
               static_cast<double>(periodic_.non_empty_clusters))
            : 0.0;

    u64 dropped_snaps = 0u;
    {
        std::scoped_lock lk{g_clustered_snap_mutex};
        dropped_snaps = g_clustered_snap_dropped;
    }

    std::fprintf(stderr,
                 "[VkClusteredLightPass][%s] frames=%llu(tot=%llu) "
                 "lights/f=%.1f(unshPt=%.1fP+%.1fL shPt=%.1fP+%.1fL sp=%.1f+%.1fsh line=%.1f muted=%.1f skip=%.1f trunc=%llu) | "
                 "grid(nonEmpty=%.1f/%u idx=%.1f/%u avgPerNE=%.2f peakMax=%u ovf=%llu clamp=%llu) | "
                 "legacyAcc/f(dirIbl=%.1f unshPt=%.1f shPt=%.1f sp=%.1f line=%.1f oth=%.1f) | "
                 "ring_waits=%llu snap_miss=%llu drop=%llu\n",
                 reason, static_cast<unsigned long long>(periodic_.frames),
                 static_cast<unsigned long long>(stats_.frames_culled),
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
                 avg_non_empty_clusters, kTotalClusters, avg_indices, pool_.max_cluster_indices,
                 avg_per_non_empty, periodic_.peak_max_per_cluster,
                 static_cast<unsigned long long>(periodic_.overflow_count),
                 static_cast<unsigned long long>(periodic_.clamped_clusters),
                 static_cast<double>(periodic_.legacy_dir_ibl) / nlf,
                 static_cast<double>(periodic_.legacy_unsh_pt) / nlf,
                 static_cast<double>(periodic_.legacy_sh_pt) / nlf,
                 static_cast<double>(periodic_.legacy_spot) / nlf,
                 static_cast<double>(periodic_.legacy_line) / nlf,
                 static_cast<double>(periodic_.legacy_other) / nlf,
                 static_cast<unsigned long long>(stats_.ring_waits),
                 static_cast<unsigned long long>(stats_.snap_misses),
                 static_cast<unsigned long long>(dropped_snaps));
}

} // namespace Vulkan

// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: the Rasterizer turns the command processor's draws, dispatches and DMA into
// Vulkan work: pipeline selection, resource binding, render passes and dynamic state, recorded on
// the GPU command thread or on the draw recording thread (the two-stage draw pipeline). It also
// writes the fences and labels the guest observes, in GPU order. Its parts are in
// render/raster_*.cpp (raster_internal.h).
#pragma once

#include <string>

namespace BbCp {
class CommandProcessor;
}

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <boost/icl/interval_set.hpp>
#include <thread>
#include "common/recursive_lock.h"
#include "common/shared_first_mutex.h"
#include "buffers/buffer_cache.h"
#include "buffers/direct_buffers.h"
#include "memory/page_watch.h"
#include "render/vk_bind_helper.h"
#include "upscale/vk_camera_motion.h"
#include "render/vk_constant_ring.h"
#include "upscale/vk_scene_resolution.h"
#include "upscale/vk_object_motion.h"
#include "render/vk_draw_pipe.h"
#include "render/vk_draw_prep.h"
#include "upscale/vk_temporal_upscaler.h"
#include "render/pipeline_cache.h"
#include "render/native_cmd_stream.h"
#include "render/native_stream_consumer.h"
#include "render/scheduler.h"
#include "render/vk_native_ssr.h"
#include "render/vk_rt_accel.h"
#include "render/vk_rt_emissive_pool.h"
#include "render/vk_rt_hash_grid.h"
#include "render/vk_rt_path_tracer.h"
#include "render/vk_rt_restir_di.h"
#include "render/vk_rt_gi.h"
#include "render/vk_rt_reflections.h"
#include "render/vk_rt_shadows.h"
#include "render/vk_volumetric_fog.h"
#include "textures/texture_cache.h"


namespace Core {
class MemoryManager;
}

namespace BbCp::DirectVk {
struct NativePostProcessArgs;
struct GenerateMipsSpdArgs;
struct LocalShadowStaticOpArgs;
struct ShadowMdiDrawArgs;
struct GbufMdiDrawArgs;
struct ClusteredLightBindArgs;
struct GpuSkinningDispatchArgs;
struct SkinShadowMdiDrawArgs;
struct SkinGbufMdiDrawArgs;
struct SkinVelMdiDrawArgs;
}

#include "render/bb_draw_bisect.h"
#include "render/sampler_lod_bias_policy.h"

namespace Vulkan {

class GraphicsPipeline;
class Runtime;
struct BatchedLightStageOverride;
struct BatchedLightDrawOverride;
class LightTileBatcher;
class VsmShadowMemo;
class ObjectVelocityCuller;
class VfxUiBatcher;
class VkMtDirectRecorder;
class NativeStreamConsumer;
struct SceneOcclusionCuller;

class Rasterizer {
    friend struct BatchedLightStageOverride;
    friend struct BatchedLightDrawOverride;
    friend class LightTileBatcher;
    friend class VsmShadowMemo;
    friend class ObjectVelocityCuller;
    friend class VfxUiBatcher;
    friend class VkMtDirectRecorder;
    friend class NativeStreamConsumer;

public:
    explicit Rasterizer(const Instance& instance, Scheduler& scheduler, Runtime& runtime,
                        BbCp::CommandProcessor* liverpool);
    ~Rasterizer();

    [[nodiscard]] Runtime& GetRuntime() noexcept {
        return runtime;
    }

    [[nodiscard]] VideoCore::BufferCache& GetBufferCache() noexcept {
        return buffer_cache;
    }

    [[nodiscard]] VideoCore::DirectBuffers::Manager& GetDirectBuffers() noexcept {
        return direct_buffers;
    }

    [[nodiscard]] TemporalUpscaler& GetUpscaler() noexcept {
        return *upscaler;
    }

    [[nodiscard]] class NativePostFx* GetNativePostFx() const noexcept {
        return native_postfx.get();
    }

    [[nodiscard]] VideoCore::TextureCache& GetTextureCache() noexcept {
        return texture_cache;
    }

    [[nodiscard]] Scheduler& GetScheduler() noexcept {
        return scheduler;
    }

    [[nodiscard]] const Instance& GetInstance() const noexcept {
        return instance;
    }

    [[nodiscard]] VkMtDirectRecorder* GetMtDirectRecorder() noexcept {
        return mt_direct_recorder.get();
    }

    /// Phase 4.1/4.2: Thread-safe lock-free read-only SRV `VkImageView` + `VkSampler` resolution
    /// for `GXWorker:1..5` and Stage B (wait-free seqlock fast path, safe mutex fallback on cold
    /// miss). Counts hits/misses into caller-owned non-atomic worker counters.
    [[nodiscard]] vk::ImageView ResolveSrvViewMt(const Gcn::Image& raw_sharp,
                                                 const Shader::ImageResource& res,
                                                 u64* out_hits = nullptr,
                                                 u64* out_misses = nullptr);
    [[nodiscard]] vk::Sampler ResolveSamplerMt(const Gcn::Sampler& raw_ssharp, bool is_depth,
                                               float lod_bias, Gcn::BorderColorBuffer bc_base,
                                               u64* out_hits = nullptr,
                                               bool no_lod_bias = false,
                                               bool cube_clamp_edge = false);

    struct MtShadowCullState {
        VAddr cb_addr{0};
        VAddr db_addr{0};
        u32 face_draw_idx{0};
    };

    struct MtOcclusionDecision {
        bool skip_draw{false};
        s32 query_slot{-1};
        vk::QueryPool pool{};
    };

    struct MtPassTargetSummary {
        u32 num_color_attachments{0};
        std::array<vk::Format, 8> color_formats{};
        std::array<VideoCore::ImageId, Gcn::NUM_COLOR_BUFFERS> cb_ids{};
        VideoCore::ImageId db_id{};
        vk::Format depth_format{vk::Format::eUndefined};
        vk::Format stencil_format{vk::Format::eUndefined};
        vk::SampleCountFlagBits rasterization_samples{vk::SampleCountFlagBits::e1};
        float sampler_lod_bias{0.0f};
        std::array<float, 2> target_scale{1.0f, 1.0f};
        std::array<float, 2> frame_jitter{0.0f, 0.0f};
        u32 scene_size{0};
        bool reduced_scene_active{false};
        bool is_gbuffer{false};
        bool is_scene_depth{false};
        bool is_scene_color{false};
        bool is_csm_shadow_pass{false};
        bool depth_write_or_stencil_write{false};
        bool has_motion_attachment{false};
        u8 bail_substep{0};
        VAddr diag_addr{0};
        u32 diag_flags{0};
        u32 diag_w{0};
        u32 diag_h{0};
        u32 diag_guest_size{0};
    };

    struct MtResolvedSrv {
        vk::ImageView view{};
        vk::ImageLayout layout{vk::ImageLayout::eShaderReadOnlyOptimal};
        VideoCore::ImageId id{};
        u64 uid{0};
        VideoCore::SubresourceRange range{};
        bool needs_stage_b_transit{false};
        u8 bail_substep{0};
        u32 diag_flags{0};
        u32 diag_w{0};
        u32 diag_h{0};
        u32 diag_guest_size{0};
    };

    using MtResolveCbBytesFn = bool (*)(void* ctx, const Gcn::Buffer& sharp, const u8*& out_ptr,
                                        u32& out_size) noexcept;

    [[nodiscard]] bool InspectMtPassTargets(
        const Gcn::Regs& regs, const GraphicsPipeline* first_pso,
        std::span<const Gcn::CbDbExtent, Gcn::NUM_COLOR_BUFFERS> cb_extents,
        Gcn::CbDbExtent db_extent, MtPassTargetSummary& out) noexcept;
    [[nodiscard]] bool InspectMtPassTargets(const Gcn::Regs& regs,
                                            const GraphicsPipeline* first_pso,
                                            MtPassTargetSummary& out) noexcept {
        const std::array<Gcn::CbDbExtent, Gcn::NUM_COLOR_BUFFERS> empty_cb{};
        return InspectMtPassTargets(regs, first_pso, empty_cb, Gcn::CbDbExtent{}, out);
    }
    [[nodiscard]] MtResolvedSrv ResolveSceneSrvViewMt(const Gcn::Image& raw_sharp,
                                                      const Shader::ImageResource& res,
                                                      const MtPassTargetSummary& pass_targets,
                                                      u64* out_hits = nullptr,
                                                      u64* out_misses = nullptr);
    [[nodiscard]] ObjectMotion* GetObjectMotion() noexcept {
        return object_motion.get();
    }
    [[nodiscard]] u8 FrameMbFpsQ4() const noexcept {
        return frame_mb_fps_q4.load(std::memory_order_relaxed);
    }
    void ExecuteSecondaryCmdBuf(u32 worker_id, u64 cmd_seq, u32 recorded_draws, u16 occ_block_id);
    [[nodiscard]] Core::MemoryManager* GetMemoryManager() const noexcept {
        return memory;
    }
    [[nodiscard]] bool IsRegionGpuModifiedForMt(VAddr addr, u64 size) noexcept;
    [[nodiscard]] ObjectVelocityCuller* GetObjectVelocityCuller() noexcept {
        return object_vel_culler.get();
    }

    [[nodiscard]] static bool TryCullMicroShadowDrawMt(const Gcn::Regs& regs,
                                                       const GraphicsPipeline* pipeline,
                                                       bool is_indexed, MtShadowCullState& state,
                                                       u64* out_skipped = nullptr) noexcept;
    [[nodiscard]] u16 AcquireMtOcclusionQueryBlock(u32 frame_tag) noexcept;
    void SealMtOcclusionQueryBlock(u16& io_block_id) noexcept;
    void AbortMtOcclusionQueryBlock(u16 block_id) noexcept;
    void NoteMtOcclusionQueryBlockExecuted(u16 block_id, u64 submit_tick) noexcept;
    [[nodiscard]] MtOcclusionDecision EvaluateGBufferOcclusionMt(
        const Gcn::Regs& regs, const GraphicsPipeline* pipeline, const u32* vs_flat_ud,
        VAddr vs_pgm_base, bool is_indexed, u32 index_offset,
        std::span<const Gcn::Buffer> vsharps, u16 mt_query_block_id, MtResolveCbBytesFn resolve_cb,
        void* resolve_ctx, u64* out_candidates = nullptr, u64* out_skipped = nullptr,
        u64* out_probed = nullptr) noexcept;
    void FlushWorkerCullerStats(u64 occ_cand, u64 occ_skip, u64 occ_probe, u64 shadow_skip,
                                u64 vel_seen, u64 vel_culled) noexcept;

    void Draw(bool is_indexed, u32 index_offset = 0, const PreparedDraw* prepared = nullptr);

    /// Pack #2: Fused final 1DArray Display Gamma LUT pass (`ps_38d65b32`) handed directly
    /// from Rasterizer to Presenter::PrepareFrame to eliminate a redundant fullscreen pass.
    struct FusedGammaDisplay {
        VAddr display_addr = 0;
        vk::ImageView src_view{};
        vk::ImageLayout src_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        vk::Extent2D src_size{};
        vk::Format src_format{};
        vk::ComponentMapping src_mapping{};
        bool has_src_view_params = false;
        vk::ImageView lut1d_view{};
        vk::ImageLayout lut1d_layout = vk::ImageLayout::eShaderReadOnlyOptimal;
        VideoCore::ImageId src_image_id{};
        u64 src_image_uid = 0;
        VideoCore::ImageId lut1d_image_id{};
        u64 lut1d_image_uid = 0;
        u64 ui_generation = 0;
        bool src_from_upscaler = false;
        bool needs_srgb_decode = false;
        bool valid = false;
    };
    [[nodiscard]] bool ConsumeFusedGammaDisplay(VAddr display_addr, FusedGammaDisplay& out) noexcept;

    /// bbport: draw preparation workers (vk_draw_prep.h), fed and consumed by Liverpool.
    DrawPreparation& GetDrawPreparation() {
        return *draw_prep;
    }
    void DrawIndirect(bool is_indexed, VAddr arg_address, u32 offset, u32 size, u32 max_count,
                      VAddr count_address, u16 vertex_sgpr_offset, u16 instance_sgpr_offset);

    void DispatchDirect();
    void DispatchIndirect(VAddr address, u32 offset, u32 size);

    [[nodiscard]] bool HostMarkersEnabled() const noexcept {
        return host_markers_enabled;
    }

    void ScopeMarker(fmt::string_view fmt, fmt::format_args args, auto&& func) {
        if (host_markers_enabled) {
            ScopeMarkerBegin(fmt::vformat(fmt, args));
            func();
            ScopeMarkerEnd();
        } else {
            func();
        }
    }

    void ScopeMarkerBegin(const std::string_view& str, bool from_guest = false);
    void ScopeMarkerEnd(bool from_guest = false);
    void ScopedMarkerInsert(const std::string_view& str, bool from_guest = false);
    void ScopedMarkerInsertColor(const std::string_view& str, const u32 color,
                                 bool from_guest = false);

    void FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds);
    void CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds);
    struct DirectCopyRegion {
        VAddr dst_va;
        VAddr src_va;
        u32 byte_size;
        u32 reserved;
    };
    struct DirectClearColorArgs {
        VAddr dst_va;
        u32 byte_size;
        u32 num_bits;
        u32 clear_rgba[4];
        u64 tsharp[4];
    };
    struct DirectCopyTextureRegionArgs {
        u64 srv_tsharp[4];
        u64 uav_tsharp[4];
        VAddr dst_va;
        VAddr src_va;
        u32 dst_byte_size;
        u32 src_byte_size;
        u32 src_x;
        u32 src_y;
        u32 src_z;
        u32 dst_x;
        u32 dst_y;
        u32 dst_z;
        u32 copy_w;
        u32 copy_h;
        u32 copy_d;
        u32 reserved;
    };
    struct DirectDecompressDepthArgs {
        VAddr dst_va;
        u32 dst_byte_size;
        u32 db_view;
        u32 db_regs[8];
        u32 htile_data_base;
        u32 htile_surface;
        u32 cb_db_extent;
        u32 first_slice;
        u32 slice_count;
        u32 reserved;
    };
    struct DirectEliminateFastClearArgs {
        VAddr dst_va;
        u32 dst_byte_size;
        u32 first_slice;
        u32 slice_count;
        u32 cb_regs[11];
    };
    struct DirectResolveColorArgs {
        VAddr dst_va;
        VAddr src_va;
        u32 dst_byte_size;
        u32 src_byte_size;
        u32 src_cb_regs[11];
        u32 dst_cb_regs[11];
    };
    struct DirectUploadTextureArgs {
        u64 real_tsharp[4];
        VAddr src_stage_va;
        VAddr dst_va;
        u32 src_byte_size;
        u32 dst_byte_size;
        u32 offset_x;
        u32 offset_y;
        u32 offset_z;
        u32 extent_w;
        u32 extent_h;
        u32 extent_d;
        u32 buf_row_len;
        u32 buf_img_height;
        u32 reserved0;
        u32 reserved1;
    };
    struct DirectClearDepthStencilArgs {
        VAddr dst_va;
        u32 dst_byte_size;
        u32 db_view;
        u32 db_regs[8];
        u32 htile_data_base;
        u32 cb_db_extent;
        u32 first_slice;
        u32 slice_count;
        float depth_clear;
        u32 stencil_and_flags;
    };
    void DirectCopyBuffers(std::span<const DirectCopyRegion> regions);
    void FlushPendingBufferCopies();
    void ExecuteDirectCopyBuffers(std::span<const DirectCopyRegion> regions);
    [[nodiscard]] bool NextPipePacketIsBufferCopyBatch() const noexcept;
    void DirectFillBuffer(VAddr dst, u32 num_bytes, u32 value);
    void DirectClearColorImage(const DirectClearColorArgs& args);
    void DirectCopyTextureRegion(const DirectCopyTextureRegionArgs& args);
    void FlushPendingTextureRegionCopies();
    void FlushDeferredVsmCopy();
    void FlushVsmBlurCopyBacks(bool allow_async = false);
    void FlushDeferredBilateralCopy();
    bool HasPendingCmbAlbedo() const noexcept {
        return pending_cmb_albedo.active;
    }
    void CheckPendingCmbAlbedoForActiveDraw();
    void FinalizePendingCmbAlbedoOnBoundary();
    void MaterializePendingCmbAlbedo(bool transit_dst_sampled = false);
    [[nodiscard]] bool NextPipePacketIsTextureRegionCopy() const noexcept;
    void DirectDecompressDepth(const DirectDecompressDepthArgs& args);
    void DirectEliminateFastClear(const DirectEliminateFastClearArgs& args);
    void DirectResolveColor(const DirectResolveColorArgs& args);
    void DirectNativePostProcess(const BbCp::DirectVk::NativePostProcessArgs& args);
    void DirectGenerateMipsSpd(const BbCp::DirectVk::GenerateMipsSpdArgs& args);
    void DirectLocalShadowStaticOp(const BbCp::DirectVk::LocalShadowStaticOpArgs& args);
    void DirectShadowMdiDraw(const BbCp::DirectVk::ShadowMdiDrawArgs& args);
    void DirectGbufMdiDraw(const BbCp::DirectVk::GbufMdiDrawArgs& args);
    void DirectClusteredLightBind(const BbCp::DirectVk::ClusteredLightBindArgs& args);
    void DirectGpuSkinningDispatch(const BbCp::DirectVk::GpuSkinningDispatchArgs& args);
    void DirectSkinShadowMdiDraw(const BbCp::DirectVk::SkinShadowMdiDrawArgs& args);
    void DirectSkinGbufMdiDraw(const BbCp::DirectVk::SkinGbufMdiDrawArgs& args);
    void DirectSkinVelMdiDraw(const BbCp::DirectVk::SkinVelMdiDrawArgs& args);
    [[nodiscard]] bool HasPendingGbufMdi() const noexcept {
        return pending_gbuf_mdi_active_ || pending_skin_gbuf_target_audit_ ||
               pending_skin_gbuf_mdi_active_;
    }
    bool TryExecutePendingGbufMdiForCurrentDraw(const GraphicsPipeline* pipeline);
    [[nodiscard]] bool HasClusteredLightPassEnabled() const noexcept {
        return clustered_light_pass_enabled_;
    }
    bool PrepareClusteredSsaoForIblDraw();
    bool TryExecuteClusteredLightCullForCurrentDraw(const GraphicsPipeline* pipeline);
    void TryExecuteClusteredLightShadeAfterIbl(const vk::ImageView ps_imgs[8],
                                               const vk::ImageLayout ps_img_layouts[8],
                                               const RenderState& active_state);
    [[nodiscard]] bool ShouldSkipClusteredLegacyLightAccDraw(const GraphicsPipeline* pipeline,
                                                             const RenderState* state) noexcept;
    void DirectUploadTextureSubresource(const DirectUploadTextureArgs& args);
    void DirectClearDepthStencil(const DirectClearDepthStencilArgs& args);
    /// bbport: whether FillBuffer/CopyBuffer into guest memory at `dst` may write it on the CPU
    /// now (otherwise the GPU writes it, in stream order).
    [[nodiscard]] bool DmaMayWriteOnCpu(VAddr dst, u32 num_bytes);
    u32 ReadDataFromGds(u32 gsd_offset);
    bool InvalidateMemory(VAddr addr, u64 size, bool assume_locks = false);
    /// bbport: data written into GPU memory by a path we hear of (file reads, the game's resource
    /// loaders, DMA on the CPU): invalidated, and an asset for the buffer cache.
    void NoteAssetWrite(VAddr addr, u64 size);
    /// bbport: the CPU has written [addr, addr + size): invalidated, its bytes kept over GPU data that
    /// is read back first.
    void InvalidateAfterWrite(VAddr addr, u64 size);
    /// bbport (any thread): the command processor wrote these bytes outside the command stream
    /// (labels, timestamps, occlusion results): VRAM copies of them get them too.
    void NoteLateCommandWrite(VAddr addr, const void* data, u64 size) {
        InvalidateStageACpuShadow(addr, size);
        buffer_cache.NoteLateCommandWrite(addr, data, size);
    }
    /// Stage 8: Stage-A CPU-source constant shadow & deferred local-light tile batcher hooks.
    void NoteStageACpuCopyBatch(const u32* raw_regions, u32 count) noexcept;
    void NotePendingCopySrcBatch(const u32* raw_regions, u32 count) noexcept;
    void InvalidateStageACpuShadow(VAddr addr, u64 size) noexcept;
    void NoteOccCullStageACpuCopyBatch(const u32* raw_regions, u32 count) noexcept;
    void NoteLightBatchCullStats(u64 seen_tiles, u64 saved_draws) noexcept;
    void InvalidateOccCullStageACpuShadow(VAddr addr, u64 size) noexcept;
    void InvalidateStageARtMeta() noexcept {
        stage_a_rt_meta_valid = false;
    }
    void FlushLightTileBatches();
    [[nodiscard]] bool HasPendingLightTiles() const noexcept;
    /// Stage 9: Stage-A local VSM point/spot shadow map & Sample13Weight blur memoization hooks.
    [[nodiscard]] bool TryInterceptVsmClearColor(const DirectClearColorArgs& args);
    [[nodiscard]] bool TryInterceptVsmClearDepth(const DirectClearDepthStencilArgs& args);
    [[nodiscard]] bool TryInterceptVsmCopyTextureRegion(const DirectCopyTextureRegionArgs& args);
    void NotifyVsmBeforeCopyBatch(const u32* raw_regions, u32 count);
    void InvalidateVsmTargetRange(VAddr dst_va, u64 byte_size);
    void FlushVsmShadowMemo(const char* reason = "flush");
    [[nodiscard]] bool HasPendingVsmShadowWork() const noexcept;
    /// Stage 11: Stage-A VFX soft-particle, Scaleform 2D HUD & small-draw batcher hooks.
    void FlushVfxUiBatches();
    [[nodiscard]] bool HasPendingVfxUiBatches() const noexcept;
    /// bbport: the command processor wrote `size` bytes of `data` at addr with the CPU in decode order
    /// (WriteData, a constant RAM dump; the decoder reads them there). Where the GPU's own data there
    /// is in VRAM the bytes go into it in stream order, else the caches are invalidated (no write
    /// tracking). `recording_thread`: the draw recording thread, which owns the caches (no drain).
    void NoteCommandWrite(VAddr addr, const void* data, u64 size, bool recording_thread);
    /// bbport (stage A, BB_CONSTRAM_PIPE, default on): before the command processor writes guest
    /// memory with the CPU (a constant RAM dump), waits until the recording thread has run the
    /// queued packets that read those bytes (their buffer bindings, DMA), not all of them.
    void WaitForPendingReads(VAddr address, u64 size);
    /// V2.2: marks guest pages written by ConstantEngine DUMP_CONST_RAM for synchronous streaming.
    void NoteConstRamWrite(VAddr addr, u64 size) noexcept {
        buffer_cache.NoteConstRamWrite(addr, size);
    }
    /// Stage A, the game's memory in place: waits until the GPU has run `packet` (drawn reading in
    /// place what a CPU write is about to replace), when it has not yet.
    void WaitForInPlaceReads(u64 packet);
    /// NoteCommandWrite for a write made on stage A: handed to the recording thread in order (a copy
    /// of the bytes) instead of draining it first.
    void NoteCommandWriteInOrder(VAddr addr, const void* data, u64 size);
    static void NoteCommandWriteTask(Rasterizer& self, const u8* bytes);
    /// bbport: a guest thread wrote [addr, addr + size) with a libc import (memcpy, memset, memmove)
    /// over pages the caches watch (no write tracking): what a write fault did.
    void OnCpuWrite(VAddr addr, u64 size);
    /// GPU thread, before a write the guest can observe (see Scheduler::WaitHostCopies).
    void WaitHostCopies() {
        DrainDrawPipe();
        scheduler.WaitHostCopies();
    }
    /// Before a write into [address, address + size): waits only when a host copy may still read
    /// it (Scheduler::WaitHostCopiesFor). BB_HOST_COPY_WAITS=all: always (the old behaviour).
    void WaitHostCopiesFor(VAddr address, u64 size) {
        DrainDrawPipe();
        static const bool all = [] {
            const char* env = std::getenv("BB_HOST_COPY_WAITS");
            return env && std::string_view{env} == "all";
        }();
        if (all) {
            scheduler.WaitHostCopies();
        } else {
            scheduler.WaitHostCopiesFor(address, size);
        }
    }
    /// Notes the guest memory a host copy issued now reads (see Scheduler::NoteHostCopySource).
    void NoteHostCopySource(VAddr address, u64 size) {
        scheduler.NoteHostCopySource(address, size);
    }

    /// Sprint 3 (Zero-Copy Dual-Atlas CSM): Emits the 1-draw VK_BLEND_OP_MIN alpha overlay
    /// immediately after ps_f55643de evaluates static Cascades 1..3 + full Cascade 0.
    void DrawCsmDynamicOverlay(const GraphicsPipeline* pipeline, const RenderState& active_state);
    /// Native Vulkan 1.3 Smooth Normal-Offset CSM Shadow Pass: transitions the current frame's
    /// smooth G-Buffer normal target outside the render pass before ps_f55643de begins.
    bool PrepareCsmNormalShadow(const GraphicsPipeline* pipeline, const RenderState& active_state,
                                bool& out_flushed_barrier);
    /// Draws the Smooth Normal-Offset CSM shadow pass in place of ps_f55643de using binding 6
    /// (g_GBuffer2 smooth world-space normal). Returns false if fallback to ps_f55643de is needed.
    bool DrawCsmNormalShadow(const GraphicsPipeline* pipeline, const RenderState& active_state);
    /// Stage 3A (RT Shadows): executes unlimited local point/spot RT shadows + SVGF denoiser
    /// cleanly outside any RenderPass right before `ps_3fe9e964` opens its 2-MRT HDR LightAcc pass.
    bool PrepareClusteredRtLocalShadows(const GraphicsPipeline* pipeline,
                                        const RenderState& active_state,
                                        bool& out_flushed_barrier);

    /// bbport: GPU command thread: waits until the draw recording thread has recorded every
    /// draw handed to it (vk_draw_pipe.h); no-op on other threads.
    /// `line`/`function`: the caller, for the statistics of where stage A waits.
    void DrainDrawPipe(u32 reason = DrawPipe::ReasonRasterizer, u32 line = __builtin_LINE(),
                       const char* function = __builtin_FUNCTION());
    /// Runs `task(rasterizer, copy of data)` in order with the draws: on the draw recording
    /// thread while the draw pipeline is in use (PipelinedTasks), else here after a drain.
    using OrderedTask = void (*)(Rasterizer& rasterizer, const u8* data);
    /// Returns true when the task was handed to the recording thread (not run yet).
    /// `reads_guest_memory`: the task may read guest memory (a CPU write on stage A over memory
    /// waits for it, WaitForPendingReads); false for fences, flips and signals.
    bool RunInOrder(OrderedTask task, const void* data, u32 size,
                    u64 toggle = BbToggle::PipelinedTasks, bool reads_guest_memory = true);
    /// Stage A: the draw pipe position after the last handed-over packet, and whether the
    /// recording thread has run everything before a position.
    [[nodiscard]] u64 DrawPipeHead() const {
        return draw_pipe ? draw_pipe->Head() : 0;
    }
    [[nodiscard]] bool DrawPipeReached(u64 position) const {
        return !draw_pipe || draw_pipe->Reached(position);
    }
    /// Stage A: no draws waiting for the recording thread.
    [[nodiscard]] bool DrawPipeIdle() const {
        return !draw_pipe || draw_pipe->Idle();
    }
    /// Stage A, end of a submission: its prepared draws stay alive until the recording thread
    /// has recorded them (instead of a drain).
    void RetireSubmission();
    /// Stage A: guest memory the recording thread will write for work handed to it (storage
    /// buffers, DMA, WriteData, fences); constants overlapping it are bound there, not copied here.
    void NotePendingGpuWrite(VAddr address, u64 size, bool invalidate_stage_a_shadow = true);
    /// GPU command thread: a copy into guest memory by the command processor (DMA_DATA), kept
    /// until the GPU has run it for the program checks (SyncProgramWrites).
    void NoteCopyIntoMemory(VAddr address, u64 size);
    /// Stage A: guest memory the recording thread will read for the next packet (buffer bindings).
    /// `gpu_in_place`: true if the GPU may read guest memory in place after Stage B records it.
    void NotePendingRead(VAddr address, u64 size, bool gpu_in_place = true);
    /// Before a guest-visible write: fences deferred earlier are written first.
    void WaitDeferredSignals() {
        scheduler.WaitDeferredSignals();
    }
    /// Runs `signal` after the guest memory copies issued so far, without waiting here.
    void SignalAfterHostCopies(std::function<void()> signal, bool force_kick = true) {
        scheduler.SignalAfterHostCopies(std::move(signal), force_kick);
    }
    template <typename Func>
    void SignalAfterHostCopiesFast(Func&& signal, bool force_kick = true) {
        scheduler.SignalAfterHostCopiesFast(std::forward<Func>(signal), force_kick);
    }
    /// bbport BB_HONEST_LABELS=1: runs `signal` once the GPU has finished every command recorded
    /// before this call (the submission of the current tick), in call order, on a thread that
    /// waits on the work semaphore: fences the guest sees when the work is done, not when it is
    /// recorded. `label` and `value`: the fence it writes (PendingSignalValue).
    void SignalAfterGpu(std::function<void()> signal, VAddr label = 0, u64 value = 0);
    /// Whether signals wait for work not submitted yet (the GPU command thread submits it when
    /// it runs out of work, or the guest could wait for them forever).
    bool HasUnsubmittedSignals();
    /// For a stall report: the signals waiting for the GPU, the ticks and the draw pipe.
    std::string DescribeSignals();
    /// Active OS thread ID of async `bb:PsoPrewarm` (0 once prewarm finishes).
    [[nodiscard]] u32 PrewarmTid() const noexcept {
        return pipeline_cache.PrewarmTid();
    }
    /// bbport BB_GUEST_IN_PLACE (draw recording thread): `data` written into the game's memory by the
    /// GPU in stream order, like the command processor's writes; false when the range is not
    /// bound in place (the caller writes it with the CPU).
    bool WriteGuestMemory(VAddr address, const void* data, u32 size);
    /// bbport BB_GUEST_IN_PLACE (in stream order: the recording thread): a WRITE_DATA performed by
    /// the GPU, as the command processor does, instead of a CPU store now (ahead of the GPU work
    /// recorded before it). Values of up to 8 bytes are registered for WAIT_REG_MEM until the GPU
    /// has written them. False: not in place (or BB_GPU_COMMAND_WRITES=0), the caller stores it.
    bool WriteDataOnGpu(VAddr address, const void* data, u32 size);
    /// bbport BB_GUEST_IN_PLACE (in stream order: the recording thread): an end-of-pipe label
    /// (EVENT_WRITE_EOP/EOS) written by the GPU itself once the work recorded before it is done,
    /// as the command processor does: a buffer marker into the game's memory, where the CPU sees
    /// it. Registered for WAIT_REG_MEM like the CPU-written ones. False (the caller signals it
    /// from the CPU): not in GPU-visible guest memory, no VK_AMD_buffer_marker, BB_GPU_LABELS=0.
    bool WriteLabelOnGpu(VAddr address, u64 value, u32 num_bytes);
    bool WriteZeroLabelsBatchOnGpu(std::span<const VAddr> addresses);
    bool WriteU32LabelsBatchOnGpu(std::span<const VAddr> addresses, u32 value);
    /// bbport: a ZPASS_DONE event (the game's occlusion query) at `address` for `pairs` depth
    /// blocks, in stream order (vk_occlusion.h). False when it is left to the caller (the old
    /// memory model).
    bool OcclusionEvent(VAddr address, u32 pairs);
    void DirectOcclusionQuery(VAddr base_addr, u32 pairs, u32 query_op);
    /// Whether ZPASS_DONE events go to OcclusionEvent (the new memory model).
    static bool OcclusionTranslated();
    /// ZPASS_DONE events translated so far.
    u64 OcclusionEvents() const;
    /// bbport BB_GUEST_IN_PLACE (in stream order): the GPU clock (PS4: 100 MHz) written as 64 bits
    /// at `address` by the GPU, at the end of the pipe or when it gets there (vk_timestamps.h).
    /// False (the caller writes it with the CPU): BB_GPU_TIMESTAMPS=0, no timestamps, the old model.
    bool WriteTimestampOnGpu(VAddr address, bool end_of_pipe);
    /// A fault on a page of occlusion counters watched for the game's first access
    /// (BB_OCCLUSION_READ_TRACE); false: not such a page.
    bool OnOcclusionPageAccess(VAddr addr, u64 rip, bool write, bool gpu_thread);
    /// A CPU access hit a page whose newest data the GPU wrote into a VRAM copy only
    /// (BB_LAYER_READ_TRAPS): copied back first. False: not such a page.
    bool OnVramDataAccess(VAddr addr, bool gpu_thread);
    /// BB_LAYER_PROBE (diagnostics): a CPU access to a probed block (BufferCache::LayerProbeHit).
    bool OnProbeAccess(VAddr addr, u64 rip, bool write, bool gpu_thread) {
        return buffer_cache.LayerProbeHit(addr, rip, write, gpu_thread);
    }
    /// End of a guest submission: submits the work recorded so far when signals wait for it and
    /// the last submission is BB_HONEST_FLUSH_US (1000) old: the GPU starts on it as the hardware
    /// would, instead of at the end of the frame, and the guest's mid-frame waits end sooner.
    void SubmitForSignals();
    static void SubmitForSignalsTask(Rasterizer& self, const u8*);
    static void ProcessDirectTextureEventsTask(Rasterizer& self, const u8*);
    /// bbport BB_PIPE_SIGNALS (default on with honest labels; 0: off): on the GPU command thread with
    /// the draw pipe, fences, the GPU idle and frame signals and the submissions for them are
    /// handed to the draw recording thread as ordered tasks instead of that thread being drained
    /// first (the GPU command thread waited for it ~15 times a frame and the GPU ran dry meanwhile).
    bool PipeSignals() const;
    bool PipeOrder() const {
        return UseDrawPipe() && OnStageA();
    }
    /// Stage A: the fences the recording thread ran up to `position` are in the signal queue (or
    /// written): a fence it ran but holds still (PublishSignals) is not visible there yet.
    bool SignalsPublished(u64 position) const;
    /// Stage A (BB_PIPE_SIGNALS): the recording thread hands over its signals and submits the work
    /// they wait for, in order, when it gets there (one request in flight at a time).
    void RequestSignalFlush();
    u64 CurrentTick() const {
        return scheduler.CurrentTick();
    }
    /// The newest queued value of the fence at `address` (a WaitRegMem in the same stream is met
    /// by it in stream order).
    bool PendingSignalValue(VAddr address, u64& value);
    static bool HonestLabels();
    /// The GPU command thread or the draw recording thread (fault handling runs inline there).
    bool IsGpuSideThread() const;
    bool IsGpuSideThreadId(u32 tid) const;
    /// A guest write hit a protected page.
    /// `guest_rip`: the guest instruction that wrote (0: unknown), see BufferCache::NoteCpuWrite.
    bool OnWriteFault(VAddr addr, bool assume_locks, u64 guest_rip = 0);
    bool ReadMemory(VAddr addr, u64 size, bool assume_locks = false);
    void ProcessDownloadImages();
    void ProcessDirectTextureEvents();
    bool IsMapped(VAddr addr, u64 size);
    void MapMemory(VAddr addr, u64 size);
    void RegisterMemory(VAddr addr, u64 size);
    void UnmapMemory(VAddr addr, u64 size);

    u64 Flush();
    bool HasPendingWork();
    void Finish();
    void WaitPendingFrame() {
        scheduler.WaitPendingFrame();
    }
    /// BB_PASS_DUMP (diagnostics): rows of chosen render targets at each display pass.
    void DumpPassImages(char tag);
    /// BB_TRACE_GPU_INPUTS (diagnostics): the traced draw's buffer ranges, dumped at the display pass.
    void DumpTracedInputs();
    struct TracedRange {
        vk::Buffer buffer;
        vk::DeviceSize offset, size;
    };
    std::vector<TracedRange> traced_inputs;
    u64 traced_inputs_frame = 0;
    /// BB_EXP_FLIP_LAG (recording thread, at a flip): waits for the GPU to finish the frame before.
    void WaitPreviousFrame();
    void OnSubmit();

    PipelineCache& GetPipelineCache() {
        return pipeline_cache;
    }

    static bool DrawPipeWanted();
    static bool UnifiedPipeWanted();
    bool UseDrawPipe() const;
    bool UseUnifiedPipe() const noexcept;
    bool OnStageA() const;

    template <typename Func>
    void ForEachMappedRangeInRange(VAddr addr, u64 size, Func&& func) {
        const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
        Common::RecursiveSharedLock lock{mapped_ranges_mutex};
        for (const auto& mapped_range : (mapped_ranges & range)) {
            func(mapped_range);
        }
    }

    std::thread::id GetGpuCommandProcessorThread();
#ifdef __linux__
    u32 GetGpuCommandProcessorThreadId();
#endif

private:
    static constexpr bool IsSceneVfxOrDistortionVs(u64 vs_hash) noexcept {
        switch (vs_hash) {
        case 0x000000000934da13ULL: // GXFfxbumpTexture.vpo
        case 0x000000005dba4ec5ULL: // GXFfxcolorOnly.vpo
        case 0x0000000050ef54e7ULL: // GXFfxmultiTexture.vpo
        case 0x0000000089be0747ULL: // GXFfxpointSprite.vpo
        case 0x00000000ff9ac40bULL: // GXFfxsimpleTexture.vpo
        case 0x000000007d63e82dULL: // GXFfxsoftBumpTexture.vpo
        case 0x00000000a54ce70eULL: // GXFfxsoftMultiTexture.vpo
        case 0x0000000041ae600fULL: // GXFfxsoftTexture.vpo
        case 0x000000004cd21a0fULL: // GXFfxtessellate(Soft)(Bump)Texture.vpo
        case 0x000000008b2c5098ULL: // GXFfxtessellateMultiTexture.vpo
        case 0x00000000c863cbbcULL: // GXFfxtessellatePointSprite.vpo
        case 0x00000000df0f1658ULL: // GXFfxtessellateQuadLineColorOnly.vpo
        case 0x00000000d2a80d7aULL: // GXFfxtessellateSoftMultiTexture.vpo
        case 0x000000004dde1a10ULL: // GXFfxtessellateTexture.vpo
        case 0x00000000e8b6cda1ULL: // GXFfxtessellateTracerBumpTexture.vpo
        case 0x000000002cdb6271ULL: // GXFfxtessellateTracerTexture.vpo
        case 0x000000004d803411ULL: // GXFfxtexture.vpo
        case 0x0000000065dd13b5ULL: // GXFfxdistortion.vpo (3D fire heat haze)
        case 0x000000000ed5d637ULL: // VS_VFX_OptStandardParticle.vpo
        case 0x00000000073ddffcULL: // VS_VFX_SparkParticle.vpo
        case 0x0000000016e3fa9fULL: // VS_VFX_StandardParticle.vpo
            return true;
        default:
            return false;
        }
    }
    void PrepareRenderState(const GraphicsPipeline* pipeline, bool is_indirect = false);
    RenderState BeginRendering(const GraphicsPipeline* pipeline, u8 secondary_mode = 0u);
    RenderState BeginRenderingFull(const GraphicsPipeline* pipeline);
    /// The upscaler's redirection of the pass's targets to its output-size images.
    struct TargetRedirect {
        TemporalUpscaler::Target target{};
        bool color = false, depth = false;
        std::pair<u32, u32> guest_extent{1, 1};
        std::pair<vk::ImageView, vk::ImageLayout> original_color{};
    };
    /// Whether the pass draws into the reduced scene proxies (BB_SCENE_RESOLUTION); `pass_size`:
    /// the proxies' common size.
    bool ReducedPass(const GraphicsPipeline* pipeline,
                     std::optional<SceneResolution::Size>& pass_size);
    void BindColorAttachments(RenderState& state, const GraphicsPipelineKey& key, bool reduced,
                              TargetRedirect& redirect);
    void BindDepthAttachment(RenderState& state, bool reduced, TargetRedirect& redirect);
    void ApplyTargetRedirect(RenderState& state, const TargetRedirect& redirect);
    /// bbport: a draw continuing the open render pass with the same inputs gets the same render
    /// state (RenderStateMemo); nothing can have broken the pass in between (barriers, copies and
    /// dispatches end it).
    struct BeginSignature {
        std::array<VideoCore::ImageId, Gcn::NUM_COLOR_BUFFERS + 1> ids{};
        std::array<VideoCore::ImageViewInfo, Gcn::NUM_COLOR_BUFFERS + 1> views{};
        u32 mrt_mask = 0;
        u32 num_samples = 0;
        std::array<u8, Gcn::NUM_COLOR_BUFFERS> color_samples{};
        bool motion = false;
        bool scene_started = false;
        bool raster_scaling = false;
        u64 upscaler_state = 0;
        u64 generation = 0;
        u64 scene_generation = 0;
        u64 ui_generation = 0;
        u32 depth_control = 0;
        bool depth_valid = false;
        bool stencil_valid = false;
        bool stencil_write = false;
        bool native_viewport = false; ///< the UI composition's placement depends on it
        bool operator==(const BeginSignature&) const = default;
    };
    BeginSignature MakeBeginSignature(const GraphicsPipeline* pipeline) const;
    /// The game's UI in an output of another aspect ratio: where its 16:9 screen ends
    /// (UiComposition::ScreenEdges), 0: not such a pass.
    struct UiPlacement {
        float edge_x = 0.0f, edge_y = 0.0f;
    };
    struct BeginMemo {
        bool valid = false;
        BeginSignature signature;
        RenderState state;
        u32 scene_size = 0;
        std::array<float, 2> target_scale{};
        UiPlacement ui_placement;
        u64 cmd_epoch = 0;
        bool in_csm_shadow_pass = false;
    } begin_memo;
    bool last_begin_memo_hit = false;
    mutable u64 last_dyn_reg_epoch = 0;
    mutable u64 last_dyn_cmd_epoch = 0;
    mutable std::array<float, 2> last_dyn_target_scale{};
    mutable std::array<float, 2> last_dyn_jitter{};
    mutable bool last_dyn_is_indexed = false;
    mutable bool last_dyn_feedback_loop = false;
    mutable bool last_dyn_from_stage_b = false;
    mutable bool last_dyn_csm_shadow_pass = false;
    mutable bool last_dyn_depth_ro = false;
    mutable bool last_dyn_stencil_ro = false;
    u64 pipe_dyn_reg_epoch = 1;
    u64 pipe_vp_scissor_epoch = 1;
    u16 pipe_rs_id = 0;
    u16 pipe_bs_id = 0;
    u16 pipe_ds_id = 0;
    mutable u64 last_vp_epoch = 0;
    mutable u64 last_vp_cmd_epoch = 0;
    mutable std::array<float, 2> last_vp_target_scale{};
    mutable std::array<float, 2> last_vp_jitter{};
    mutable u8 last_vp_ctrl_bits = 0xFFu;
    mutable bool last_vp_from_stage_b = false;
    u64 begin_memo_hits = 0, begin_memo_misses = 0;
    void Resolve();
    void DepthStencilCopy(bool is_depth, bool is_stencil);
    void EliminateFastClear();

    void UpdateDynamicState(const GraphicsPipeline* pipeline, bool is_indexed,
                            bool pass_depth_ro = false, bool pass_stencil_ro = false) const;
    void UpdateViewportScissorState() const;
    void UpdateDepthStencilState(bool pass_depth_ro = false, bool pass_stencil_ro = false) const;
    void UpdatePrimitiveState(bool is_indexed) const;
    void UpdateRasterizationState() const;
    void UpdateColorBlendingState(const GraphicsPipeline* pipeline) const;

    bool FilterDraw();
    bool FilterDrawPasses() const;
    /// Parts of DrawRecord and DrawIndirectRecord: the upscaler's view of the draw, the push
    /// data scaled to the target drawn into, and the pipeline bind, dynamic state and render
    /// pass (`jitter_eligible`: not a full-screen pass).
    void NoteUpscalerDraw(const GraphicsPipeline* pipeline);
    void ScaleToTarget(const GraphicsPipeline* pipeline);
    u8 ComputeFullscreenOverwriteMask(const GraphicsPipeline* pipeline, const RenderState& state,
                                      const PreparedDraw* draw_prepared, bool is_indexed,
                                      u32 index_offset);
    void BeginDraw(const GraphicsPipeline* pipeline, const RenderState& state, bool is_indexed,
                   bool jitter_eligible, const PreparedDraw* draw_prepared = nullptr,
                   u32 index_offset = 0, bool allow_dont_care = false);
    static constexpr u16 kOccNoProbe = 0xFFFFu;
    static constexpr u16 kOccStageBFallback = 0xFFFEu;

    /// Everything of a direct draw after the pipeline selection (GPU thread or stage B).
    void DrawRecord(const GraphicsPipeline* pipeline, const PreparedDraw* used_prepared,
                    bool is_indexed, u32 index_offset, u16 occ_handoff = kOccStageBFallback,
                    u8 gbuf_bucket = 0xFFu);
    /// Arguments of an indirect draw: `args` holds `max_count` commands `stride` apart.
    struct IndirectDraw {
        VAddr args;
        VAddr count; ///< the draw count, or 0 for max_count draws
        u32 stride;
        u32 max_count;
    };
    /// Everything of an indirect draw after the pipeline selection (GPU thread or stage B).
    void DrawIndirectRecord(const GraphicsPipeline* pipeline, bool is_indexed,
                            const IndirectDraw& indirect);
    /// Everything of an indirect dispatch after the pipeline selection.
    void DispatchIndirectRecord(const ComputePipeline* pipeline, VAddr args, u32 size);
    /// Hands a draw (or, with `cs`, a dispatch) to the recording thread.
    void PostDraw(const Pipeline* pipeline, const PreparedDraw* used_prepared, bool is_indexed,
                  u32 index_offset, const Gcn::ComputeProgram* cs = nullptr,
                  const IndirectDraw* indirect = nullptr,
                  const BatchedLightDrawOverride* batch_override = nullptr,
                  u16 occ_handoff = kOccNoProbe, u8 gbuf_bucket = 0xFFu);
    /// Unified 2-pipeline mode (`BB_UNIFIED_PIPE=1`): executes a draw directly on the single
    /// native Vulkan thread with zero `DrawPipe` / `NativeStream` serialization or `Resolve0`.
    void ExecuteUnifiedDraw(const Pipeline* pipeline, const PreparedDraw* used_prepared,
                            bool is_indexed, u32 index_offset,
                            const Gcn::ComputeProgram* cs = nullptr,
                            const IndirectDraw* indirect = nullptr,
                            const BatchedLightDrawOverride* batch_override = nullptr,
                            u16 occ_handoff = kOccNoProbe, u8 gbuf_bucket = 0xFFu);
    /// Everything of a direct dispatch after the pipeline selection (GPU thread or stage B).
    void DispatchRecord(const ComputePipeline* pipeline);
    /// The compute registers of the dispatch being recorded.
    const Gcn::ComputeProgram& CsRegs() const;
    static void RunDrawPacket(void* rasterizer, const u8* packet, u32 size);
    struct RingBinding;
    void CollectRingBindings(const Shader::Info& stage, const PreparedDraw* prepared,
                             boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS>& out,
                             const Gcn::ComputeProgram* cs = nullptr,
                             const BatchedLightStageOverride* st_ovr = nullptr,
                             Gcn::Buffer* out_vsharps = nullptr,
                             u64* out_motion_hashes = nullptr,
                             u64* out_motion_hash_mask = nullptr);
    void PrintPipeStats();
    /// The registers of the draw being recorded: stage B's copy there, else Liverpool's.
    const Gcn::Regs& Regs() const;
    Gcn::CbDbExtent CbExtent(u32 index) const;
    Gcn::CbDbExtent DbExtent() const;
    u16 CbUid(u32 index) const;
    u16 DbUid() const;

    void BindBuffers(const Shader::Info& stage, const PreparedStage* prepared,
                     Shader::Backend::Bindings& binding,
                     Shader::PushData& push_data, u32& write_index);
    /// A buffer the translator adds (GDS, flattened user data, clip planes, page table, fault
    /// buffer, LDS) / a guest V#, at buffer slot `slot`: into buffer_infos.
    void BindSpecialBuffer(const Shader::BufferResource& desc, const Shader::Info& stage, u32 slot,
                           u64 alignment);
    void BindGuestBuffer(const Shader::BufferResource& desc, const Gcn::Buffer& vsharp,
                         const Shader::Info& stage, u32 slot, Shader::PushData& push_data,
                         u64 alignment);
    /// `on_helper`: run by the texture binding helper; out-of-date images are not refreshed.
    void BindTextures(const Shader::Info& stage, const PreparedStage* prepared,
                      Shader::Backend::Bindings& binding, u32& write_index, bool& barrier,
                      bool on_helper = false, const Gcn::Image* override_sharps = nullptr,
                      bool bind_samplers = true, u16 pure_cube_sampler_mask = 0u);
    void BindNativeTextures(const Shader::Info& stage,
                            std::span<const bb_native_stream::NativeSrvBinding> srvs,
                            std::span<const u32> samplers, u32 ta_bc_base,
                            Shader::Backend::Bindings& binding, u32& write_index, bool& barrier,
                            u32& out_srv_fast, u32& out_srv_slow, u32& out_smp_fast,
                            u32& out_smp_slow, u32* out_srv_uid_miss = nullptr,
                            u16 pure_cube_sampler_mask = 0u);
    /// Point 9 (P9.2 / P9.3 / P9.4): Single-pass Unified direct SRV + Sampler binder reading
    /// `T#`/`S#` straight from `stage_flat` using 32-byte `NativeSrvFastEntry`, precomputed
    /// `img_contig_mask`/`smp_contig_mask`, and lock-free `raw_sampler_mru`.
    void BindDirectTextures(const Shader::Info& stage, const u32* stage_flat, u32 ta_bc_base,
                            u32 img_contig_mask, u16 smp_contig_mask,
                            Shader::Backend::Bindings& binding, u32& write_index, bool& barrier,
                            u32& out_srv_fast, u32& out_srv_slow, u32& out_smp_fast,
                            u32& out_smp_slow, u32* out_first_srv_dw7 = nullptr,
                            u16 pure_cube_sampler_mask = 0u);
    void BindNativeSamplers(const Shader::Info& stage, std::span<const u32> samplers,
                            u32 ta_bc_base, Shader::Backend::Bindings& binding, u32& write_index,
                            u32& out_smp_fast, u32& out_smp_slow,
                            u16 pure_cube_sampler_mask = 0u);
    bool BindResources(const Pipeline* pipeline);
    /// The layout transition of an image a shader reads (or writes, `is_storage`); true when
    /// it records a barrier.
    bool TransitSampled(VideoCore::Image& image, const VideoCore::TextureCache::ImageDesc& desc,
                        const VideoCore::Image::Binding& binding, bool is_storage);
    void ForceAnisotropy(Gcn::Sampler& sharp, bool is_depth) const;
    void BindSamplers(const Shader::Info& stage, const PreparedStage* prepared,
                      Shader::Backend::Bindings& binding, u32& write_index,
                      u16 pure_cube_sampler_mask = 0u);
    /// bbport: a stage's resolved textures remembered by its prepared T# hashes
    /// (TextureSetMemo): a hit only redoes the per-draw effects (binding flags, transitions).
    struct TextureSetEntry {
        VideoCore::ImageId id{}; ///< after the depth redirect; null descriptor when invalid
        bool proxy = false; ///< sampled from the scene proxy (view: SampleProxy on each use)
        bool immutable_ro = false; ///< DirectImmutable non-depth non-proxy read-only texture
        vk::ImageView view;
        const void* backing = nullptr;
        u64 image_uid = 0;
        VideoCore::SubresourceRange range;
    };
    struct TextureSet {
        u64 key = 0;
        const Shader::Info* stage = nullptr;
        u64 generation = ~0ull;
        u64 scene_generation = 0; ///< SceneTargets::Generation of the proxy views
        u64 last_use = 0;
        u16 imm_epoch16 = 0;
        u8 count = 0;
        u8 native_count = 0;
        u8 valid_entries = 0;
        bool all_direct_immutable = false;
        static constexpr u32 MaxImages = 24; ///< larger sets fall back to ImageDescCacheEntry
        std::array<u64, MaxImages> hashes{};
        std::array<TextureSetEntry, MaxImages> entries{};
    };
    /// V3.2: 2-way set-associative (8192 sets x 2 ways = 16384 slots, ~22 MB, fits in L3 cache).
    std::array<TextureSet, 16384> texture_sets{};
    u64 texture_set_use_counter = 0;
    u64 texture_set_hits = 0, texture_set_misses = 0;
    std::array<u64, 4> texture_set_why{}; ///< misses: other key, generation, image check, new
    /// Returns true when the stage's images were bound from the memo.
    bool BindTexturesFromSet(const Shader::Info& stage, const u64* image_hashes,
                             u64 precomputed_key, u32 first_image_idx, bool& barrier,
                             TextureSet*& slot, u64& out_key);
    struct StageBVertexMemoEntry {
        static constexpr size_t NumSets = 2048;
        static constexpr size_t NumWays = 2;
        static constexpr size_t TableSize = NumSets * NumWays;
        u64 key = 0;
        u64 gen = 0; ///< Stage 4B: monotonic write generation for zero-copy EmitVertexBuffers dedup
        u64 last_use = 0;
        u64 erase_gen = 0;
        u64 exact_gen = 0;
        u32 frame_number = ~0u;
        bool has_transient_cue = false;
        bool resolved_direct_valid = false;
        const GraphicsPipeline* pipeline = nullptr;
        u32 step_rate_0 = 0;
        u32 step_rate_1 = 0;
        u32 count = 0;
        u32 num_ranges = 0;
        u64 buffers_hash = 0;
        std::array<Gcn::Buffer, 16> vsharps{};
        std::array<vk::VertexInputAttributeDescription2EXT, 16> attributes{};
        std::array<vk::VertexInputBindingDescription2EXT, 16> bindings{};
        std::array<std::pair<VAddr, VAddr>, 16> ranges{};
        std::array<u64, 16> range_min_spans{};
        std::array<u8, 16> range_indices{};
        std::array<const VideoCore::Buffer*, 16> range_direct_buffers{};
        std::array<vk::Buffer, 16> host_buffers{};
        std::array<vk::DeviceSize, 16> host_offsets{};
    };
    u64 stage_b_vertex_memo_clock = 0;
    u64 stage_b_vertex_memo_gen = 0;
    std::unique_ptr<std::array<u64, StageBVertexMemoEntry::TableSize>> stage_b_vertex_memo_keys;
    std::unique_ptr<std::array<StageBVertexMemoEntry, StageBVertexMemoEntry::TableSize>>
        stage_b_vertex_memo;
    u64 packet_vsharps_hash = 0; ///< Cached XXH3 of `packet_vsharps` shared across DrawRecord & ResolveVertexBuffers
    boost::container::small_vector<DirectCopyTextureRegionArgs, 16> pending_tex_copies;
    std::vector<DirectCopyRegion> pending_buf_copies;
    VAddr stage_a_shadow_cb_addr = 0;
    VAddr stage_a_shadow_db_addr = 0;
    u32 stage_a_shadow_face_draw_idx = 0;
    u32 stage_a_shadow_frame = ~0u;
    [[nodiscard]] bool TryCullMicroShadowDraw(const GraphicsPipeline* pipeline,
                                              bool is_indexed) noexcept;
    [[nodiscard]] bool TryCullSceneOcclusionStageA(const GraphicsPipeline* pipeline,
                                                   const PreparedDraw* used_prepared,
                                                   bool is_indexed, u32 index_offset,
                                                   u16& out_handoff, u8& out_gbuf_bucket);
    vk::Pipeline bound_graphics_pipeline{};
    u64 bound_graphics_epoch = 0;
    std::array<vk::Pipeline, Scheduler::kNumReorderBuckets> bound_bucket_pipeline{};
    std::array<u64, Scheduler::kNumReorderBuckets> bound_bucket_epoch{};
    vk::PipelineLayout bound_motion_set1_layout{};
    u64 bound_motion_set1_epoch = 0;
    std::array<vk::PipelineLayout, Scheduler::kNumReorderBuckets> bound_bucket_motion_set1_layout{};
    std::array<u64, Scheduler::kNumReorderBuckets> bound_bucket_motion_set1_epoch{};
    void InvalidateBoundGraphicsState() noexcept {
        bound_graphics_epoch = 0;
        bound_graphics_pipeline = nullptr;
        bound_bucket_pipeline.fill(nullptr);
        bound_bucket_epoch.fill(0);
        bound_motion_set1_layout = vk::PipelineLayout{};
        bound_motion_set1_epoch = 0;
        bound_bucket_motion_set1_layout.fill(vk::PipelineLayout{});
        bound_bucket_motion_set1_epoch.fill(0);
    }
    /// Binds Set 1 (`ObjectMotion::AddrSet()`) after Set 0 when `pipeline->HasMotionSet1()`, and
    /// tracks Vulkan §14.2.2/§14.2.7 layout compatibility across primary & reorder-bucket draws.
    void SyncMotionSet1Binding(const GraphicsPipeline* pipeline,
                               u8 reorder_bucket = Scheduler::kNumReorderBuckets);
    /// The prepared sharps of `stage` in the current prepared draw, if they fit it.
    const PreparedStage* FindPreparedStage(const Shader::Info& stage) const;
    /// Whether the helper may bind textures for this pipeline at all (fixed descriptor layout,
    /// no storage writes that invalidate cached images).
    bool HelperEligible(const Pipeline* pipeline) const;
    /// Pure read-only fast-path on `bb:TexBind` using `native_srv_fast_cache` +
    /// `native_sampler_cache` (zero `thread_local` / `texture_cache` mutations).
    bool TryBindTexturesFastOnHelper(const Shader::Info& stage, const PreparedStage* prepared,
                                     const u32* stage_flat, Gcn::BorderColorBuffer bc_base,
                                     Shader::Backend::Bindings binding, u32 write_index,
                                     u16 pure_cube_sampler_mask = 0u);
    /// Whether every texture of `stage` takes the memoized path without refreshing, creating or
    /// redirecting anything that records commands or touches the buffer cache.
    bool TexturesBindableOnHelper(const Shader::Info& stage, const PreparedStage* prepared);
    static void RunTextureTask(void* rasterizer);
    static void JoinBindHelper(void* rasterizer);

    /// Display pass: counts the frame (BbStats::gpu_frames) and, with BB_BUFFER_STATS, the lag.
    void NoteFrameStart();
    /// BB_GPU_PROFILE: a timestamp where a render pass starts (vk_gpu_profiler.h).
    void MarkPass(const GraphicsPipeline* pipeline, const RenderState& state,
                  bool will_begin = false);
    /// Zero-`Gcn::Regs` overload for `NativeStreamConsumer` (same F9 HUD & profiler parity).
    void MarkPassDirect(const GraphicsPipeline* pipeline, const RenderState& state,
                        bool will_begin, u32 num_indices, u32 num_instances);
    bool CheckDebugDrawBisect(const GraphicsPipeline* pipeline, const RenderState* state,
                              u32 num_indices, u32 num_instances, bool is_indexed = false,
                              VAddr ib_va = 0u, bool ib_u32 = false,
                              u32 first_vertex = 0u) noexcept;
    BbDrawBisect::LegacyDrawDetail BuildLegacyDrawDetail(
        const GraphicsPipeline* pipeline, const RenderState* state, u32 ordinal, u32 num_indices,
        u32 num_instances, u8 cull_bits, bool is_indexed, VAddr ib_va, bool ib_u32,
        u32 first_vertex) noexcept;
    void FinalizeDebugDrawBisectFrame() noexcept;
    void BindVertexBuffers(const GraphicsPipeline* pipeline,
                           const PreparedDraw* prepared = nullptr);
    void BindIndexBuffer(u32 index_offset = 0);
    /// bbport: BindVertexBuffers/BindIndexBuffer in two halves: obtaining the buffers
    /// (vertex_binds, index_bind) and recording the binds.
    struct DirectVertexDrawInfo {
        VAddr index_va = 0;
        u32 num_indices = 0;
        u32 num_instances = 1;
        u32 first_vertex = 0;
        u32 first_instance = 0;
        u32 prim_restart_idx = 0;
        bool is_indexed = false;
        bool index16 = true;
        bool prim_restart = false;
    };
    void ResolveVertexBuffers(const GraphicsPipeline* pipeline, const PreparedDraw* prepared);
    void ResolveVertexBuffersDirect(const GraphicsPipeline* pipeline, u32 step0, u32 step1,
                                    const DirectVertexDrawInfo* direct_info = nullptr);
    void ResolveVertexBuffersImpl(const GraphicsPipeline* pipeline, const PreparedDraw* prepared,
                                  u32 step0_reg, u32 step1_reg,
                                  const DirectVertexDrawInfo* direct_info);
    void EmitVertexBuffers(vk::Pipeline target_pipeline = VK_NULL_HANDLE);
    void ResolveIndexBuffer(u32 index_offset);
    void ResolveIndexBufferDirect(VAddr address, bool index16, u32 num_indices);
    bool TryAllocateSceneOccQuery(u16 occ_handoff, vk::QueryPool& out_pool,
                                  u32& out_slot) noexcept;
    struct NativeOccCbSlot {
        VAddr gpu_va = 0;
        u32 byte_size = 0;
        u32 ring_offset = 0xFFFFFFFFu;
        u8 ring_id = 0xFFu;
        bool stride16 = false;
    };
    [[nodiscard]] static bool IsSafeOpaqueGBufferDrawForOcc(const Gcn::Regs& regs, u32 mrt_mask,
                                                            u32 expected_mrt_mask) noexcept;
    [[nodiscard]] bool EvalNativeSceneOcclusion(const GraphicsPipeline* pipeline, VAddr index_va,
                                                u32 num_indices, u32 num_instances,
                                                u32 first_vertex, u32 first_instance,
                                                std::span<const Gcn::Buffer> vsharps,
                                                u64& io_vsharps_hash,
                                                std::span<const NativeOccCbSlot> vs_cbs,
                                                u16 occ_handoff, bool allow_skip,
                                                u16& out_probe_entry) noexcept;
    void EmitIndexBuffer();

    void ResetBindings(bool is_compute);
    /// bbport BB_DRAW_WATCH=1 (diagnostics): a draw whose viewport, targets or textures differ from
    /// what the same shaders and target had before, for one frame.
    void WatchDraw(const GraphicsPipeline* pipeline, const RenderState& state);

    bool IsComputeMetaClear(const Pipeline* pipeline);
    bool IsComputeImageCopy(const Pipeline* pipeline, bool dry_run = false);
    bool IsComputeImageClear(const Pipeline* pipeline);
    void PrewarmNativeMdiPipelines();

private:
    friend class VideoCore::BufferCache;

    const Instance& instance;
    Scheduler& scheduler;
    Runtime& runtime;
    BbMem::PageWatch page_watch;
    VideoCore::BufferCache buffer_cache;
    VideoCore::TextureCache texture_cache;
    BbCp::CommandProcessor* liverpool;
    Core::MemoryManager* memory;
    boost::icl::interval_set<VAddr> mapped_ranges;
    Common::SharedFirstMutex mapped_ranges_mutex;
    PipelineCache pipeline_cache;
    std::unique_ptr<DrawPreparation> draw_prep;
    std::unique_ptr<CameraMotion> camera_motion; // bbport: motion vectors (docs/upscaler.md)
    std::unique_ptr<SceneTargets> scene_targets;
    bool scene_started = false;
    bool ui_pass_started = false;
    std::unique_ptr<ObjectMotion> object_motion;
    bool motion_draw = false;
    u64 motion_geometry{};    ///< vertex-stream identity of the current direct draw
    bool gbuffer_draw = false;
    bool offscreen_gbuf_draw = false;
    std::unique_ptr<TemporalUpscaler> upscaler; // bbport: FSR (docs/upscaler.md)
    std::array<float, 2> draw_jitter{};         ///< viewport offset of the current draw, pixels
    std::array<float, 2> target_scale{1.0f, 1.0f}; ///< pass drawn into the upscaler's output-size images
    bool in_csm_shadow_pass = false;               ///< depth-only pass writing the 4096x4096 CSM atlas
    UiPlacement ui_placement;
    /// A solid fill of the UI on the edges of the game's screen reaches the output's edges.
    void UiEdgeStretch(const GraphicsPipeline* pipeline);
    const bool host_markers_enabled;
    const bool guest_markers_enabled;

    using RenderTargetInfo = std::pair<VideoCore::ImageId, VideoCore::TextureCache::ImageDesc>;
    std::array<RenderTargetInfo, Gcn::NUM_COLOR_BUFFERS> cb_descs;
    std::pair<VideoCore::ImageId, VideoCore::TextureCache::ImageDesc> db_desc;
    // Pointer-stable inline descriptor buffers sized for multi-stage (VS+PS+...) pipelines.
    boost::container::static_vector<vk::DescriptorImageInfo,
                                    (Shader::NUM_IMAGES + Shader::NUM_SAMPLERS) * 2>
        image_infos;
    boost::container::static_vector<vk::DescriptorBufferInfo, Shader::NUM_BUFFERS * 2> buffer_infos;
    boost::container::small_vector<VideoCore::ImageId, Shader::NUM_IMAGES * 2> bound_images;
    struct BoundBuffer {
        const VideoCore::Buffer* buffer;
        u64 offset;
        u64 size;
        bool is_written;
    };
    boost::container::small_vector<BoundBuffer, Shader::NUM_BUFFERS> bound_buffers;

    u32 set_write_index{};
    Pipeline::DescriptorWrites set_writes;
    Shader::PushData push_data;

    // bbport: bindings point at their description instead of copying it (a hot spot): into
    // image_desc_cache for memoized lookups (pinned for the current BindTextures call), else
    // into image_desc_storage.
    using ImageBindingInfo = std::pair<VideoCore::ImageId, const VideoCore::TextureCache::ImageDesc*>;
    // bbport: texture descriptions depend only on the T# and three resource flags; building
    // them (mip layout sizes) for every binding of every draw was a hot spot.
    struct ImageDescCacheEntry {
        std::array<u64, 4> sharp{};
        u32 flags = ~0u;
        u8 srv_gen8 = 0;
        bool found_direct_immutable = false;
        VideoCore::TextureCache::ImageDesc desc;
        // Memoized FindImage for bindings without mip overrides (TextureBindingMemo).
        u64 found_generation = ~0ULL;
        u64 found_uid = 0;
        VideoCore::ImageId found_id{};
        VideoCore::TextureCache::ImageDesc found_desc;
        u64 pinned = 0; ///< bind_epoch of the BindTextures call referencing found_desc
        u64 last_use = 0;
        // Memoized FindView for found_id (after the depth redirect): valid while the entry's
        // FindImage memo holds and the image keeps this backing (TextureViewMemo).
        VideoCore::TextureCache::ViewMemo view_memo;
    };
    std::array<ImageDescCacheEntry, 4096> image_desc_cache{};
    /// N2.1: Direct O(1) 65,536-slot Stage-B SRV/UAV cache indexed by T#.dw[7] uid16 (0 hash evictions).
    std::unique_ptr<ImageDescCacheEntry[]> native_srv_cache;
    /// Point 9 (P9.3): Compact 32-byte ready VkImageView mirror (`2.0 MiB` total — 2x L2 cache
    /// density vs 64B) for settled DirectImmutable read-only SRVs indexed by T#.dw[7] uid16,
    /// carrying `qw0 + rest_sig(dw2..dw6) + dw7_tag` for full 28-byte integrity + `last_access_tick8`
    /// guard (zero seqlock reads, zero cold `Image` touches per draw).
    static inline u32 ComputeSrvRestSig(const u32* dw) noexcept {
        return dw[2] ^ std::rotl(dw[3], 7) ^ std::rotl(dw[4], 13) ^ std::rotl(dw[5], 19) ^
               std::rotl(dw[6], 25);
    }
    struct alignas(32) NativeSrvFastEntry {
        u64 qw0 = 0;
        vk::ImageView view{};
        u32 dw7_tag = 0;
        u32 rest_sig = 0;
        VideoCore::ImageId id{};
        u16 imm_epoch16 = 0;
        u8 last_access_tick8 = 0xFFu;
        u8 res_flags_valid = 0u; ///< bit 0 = valid, bits 1..7 = res_flags
    };
    static_assert(sizeof(NativeSrvFastEntry) == 32);
    std::unique_ptr<NativeSrvFastEntry[]> native_srv_fast_cache;
    /// N2.1: Direct O(1) 4,096-slot Stage-B VkSampler cache indexed by S#.dw[3] uid12 (0 mutex/XXH3).
    struct NativeSamplerStageBEntry {
        Gcn::Sampler tagged_sharp{};
        Gcn::Sampler clean_sharp{};
        u32 bias_bits = 0;
        Gcn::BorderColorBuffer bc_base{};
        u8 forced_aniso = 16;
        bool forced_aniso_off = false;
        // [0]=gfx_color, [1]=cs_color, [2]=depth, [3]=gfx_color_unbiased, [4]=gfx_cube_clamp
        std::array<u64, SamplerLodBiasPolicy::kStageBVariantCount> touched_ticks{
            ~0ULL, ~0ULL, ~0ULL, ~0ULL, ~0ULL};
        std::array<vk::Sampler, SamplerLodBiasPolicy::kStageBVariantCount> handles{};
        std::array<vk::DescriptorImageInfo, SamplerLodBiasPolicy::kStageBVariantCount> desc_infos{};
    };
    std::unique_ptr<NativeSamplerStageBEntry[]> native_sampler_cache;
    /// Point 9 (P9.4): Lock-free 32-entry MRU for untagged & `post_op` (`DisableAniso`) samplers
    /// in `BindDirectTextures` (eliminates repeated `RegisterNativeSampler` mutex locks).
    struct RawSamplerMruEntry {
        Gcn::Sampler raw_sharp{};
        u64 evict_gen = ~0ULL;
        u32 bias_bits = 0u;
        u32 bc_base_addr = 0u;
        vk::DescriptorImageInfo desc_info{};
        u8 variant = 0xFFu;
        u8 forced_aniso = 0u;
        bool forced_aniso_off = false;
    };
    std::array<RawSamplerMruEntry, 32> raw_sampler_mru{};
    /// Phase 4.1: Heap-allocated wait-free seqlock publication mirrors for DirectSrvs [65536] and
    /// DirectSamplers [4096] read concurrently by `GXWorker:1..5` and Stage B (+0 B PT_TLS).
    struct alignas(32) MtSrvPublishEntry {
        std::atomic<u32> seq{0};
        u32 dw7_tag{0};
        u64 qw0{0};
        VkImageView view{VK_NULL_HANDLE};
        u16 imm_epoch16{0};
        u8 res_flags{0xFFu};
        u8 pad0{0};
        VideoCore::ImageId image_id{};
    };
    static_assert(sizeof(MtSrvPublishEntry) == 32);
    std::unique_ptr<MtSrvPublishEntry[]> mt_srv_publish;

    struct alignas(64) MtSamplerPublishEntry {
        std::atomic<u32> seq{0};
        u32 bias_bits{0};
        std::array<u32, 4> tagged_words{};
        u64 bc_base_addr{0};
        // [0]=gfx_color, [1]=depth, [2]=gfx_color_unbiased, [3]=gfx_cube_clamp
        std::array<VkSampler, SamplerLodBiasPolicy::kMtSlotCount> handles{
            VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
        u32 evict_gen{~0u};
        u8 forced_aniso{16};
        u8 forced_aniso_off{0};
    };
    static_assert(sizeof(MtSamplerPublishEntry) == 128);
    std::unique_ptr<MtSamplerPublishEntry[]> mt_sampler_publish;
    std::unique_ptr<VkMtDirectRecorder> mt_direct_recorder;
    std::unique_ptr<Gcn::Regs> mt_stage_b_regs;
    u64 desc_use_counter = 0;
    /// Entries replacing pinned cache slots during one BindTextures call.
    boost::container::static_vector<ImageDescCacheEntry, Shader::NUM_IMAGES> image_desc_overflow;
    boost::container::static_vector<VideoCore::TextureCache::ImageDesc, Shader::NUM_IMAGES * 2>
        image_desc_storage;
    u64 bind_epoch = 0;
    // bbport: render/depth target lookups memoized by their raw register bytes while image
    // registrations are unchanged (the descriptions depend only on those registers).
    struct TargetMemo {
        std::array<u8, 256> key{};
        u32 key_size = 0;
        u64 generation = ~0ULL;
        VideoCore::ImageId image_id{};
        VideoCore::TextureCache::ImageDesc desc;
        VideoCore::TextureCache::ViewMemo color_view_memo{};
        std::array<VideoCore::TextureCache::ViewMemo, 2> depth_view_memo{};
    };
    std::array<TargetMemo, 64> target_memo{};
    // bbport: consecutive draws mostly keep their targets; the slot's description (cb_descs,
    // db_desc) is then still the right one and is neither looked up nor copied.
    struct LastTarget {
        std::array<u8, 256> key{};
        u32 key_size = 0;
        u32 memo_slot = ~0u;
        bool changed = true;
        u64 generation = ~0ULL;
        VideoCore::ImageId image_id{};
    };
    std::array<LastTarget, Gcn::NUM_COLOR_BUFFERS + 1> last_targets{}; ///< CBs, then DB
    template <typename... Parts>
    VideoCore::ImageId FindTargetMemoized(VideoCore::TextureCache::ImageDesc& desc,
                                          LastTarget& last, auto&& make_desc,
                                          const Parts&... parts);

    // V3.1: Direct RenderTarget & DepthTarget O(1) Stage-B cache + per-pass fast signature.
    struct DirectTargetStageBCache {
        u32 slot_epoch = 0;
        u64 registry_generation = ~0ULL;
        bool parent_ensured = false;
        VideoCore::ImageId image_id{};
        VideoCore::TextureCache::ImageDesc desc{};
        VideoCore::TextureCache::ViewMemo color_view_memo{};
        std::array<VideoCore::TextureCache::ViewMemo, 2> depth_view_memo{};
    };
    std::array<DirectTargetStageBCache, 4096> direct_target_cache{};
    std::array<u16, Gcn::NUM_COLOR_BUFFERS> active_cb_uid{};
    u16 active_db_uid = 0;
    std::array<VideoCore::TextureCache::ViewMemo, Gcn::NUM_COLOR_BUFFERS> fallback_cb_view_memo{};
    std::array<VideoCore::TextureCache::ViewMemo, 2> fallback_db_view_memo{};

    struct PreparedPassMemo {
        bool valid = false;
        bool skip_cb = false;
        bool has_depth = false;
        u8 mrt_mask = 0;
        u8 active_cb_mask = 0;
        u64 generation = ~0ULL;
        std::array<Gcn::ColorBuffer, Gcn::NUM_COLOR_BUFFERS> cb_buf{};
        std::array<Gcn::CbDbExtent, Gcn::NUM_COLOR_BUFFERS> cb_extent{};
        Gcn::DepthBuffer depth_buf{};
        u32 depth_view_raw = 0;
        VAddr htile_addr = 0;
        Gcn::CbDbExtent db_extent{};
    };
    PreparedPassMemo prepared_pass{};

    VideoCore::ImageId ResolveDirectColorTarget(u16 uid, const Gcn::ColorBuffer& col_buf,
                                                Gcn::CbDbExtent hint,
                                                VideoCore::TextureCache::ImageDesc& out_desc);
    VideoCore::ImageId ResolveDirectDepthTarget(u16 uid, const Gcn::DepthBuffer& depth_buf,
                                                Gcn::DepthView depth_view,
                                                Gcn::DepthControl depth_ctrl,
                                                VAddr htile_address, Gcn::CbDbExtent hint,
                                                VideoCore::TextureCache::ImageDesc& out_desc);
    /// The prepared draw whose pipeline the current Draw uses (its sharps are valid), or null.
    const PreparedDraw* bind_prepared = nullptr;
    /// `hash` is ImageDescHash(sharp, res), computed by a draw-preparation worker or here.
    ImageDescCacheEntry& CachedImageDescEntry(const Gcn::Image& sharp,
                                              const Shader::ImageResource& res, u64 hash);
    ImageDescCacheEntry& CachedImageDescEntry(const Gcn::Image& sharp,
                                              const Shader::ImageResource& res) {
        return CachedImageDescEntry(sharp, res, ImageDescHash(sharp, res));
    }
    ImageDescCacheEntry& ResolveImageDescEntry(const Gcn::Image& clean_sharp, u16 srv_uid,
                                               u8 srv_gen8, const Shader::ImageResource& res,
                                               const u64* prepared_hash);
    const VideoCore::TextureCache::ImageDesc& CachedImageDesc(const Gcn::Image& sharp,
                                                              const Shader::ImageResource& res) {
        return CachedImageDescEntry(sharp, res).desc;
    }
    boost::container::static_vector<ImageBindingInfo, Shader::NUM_IMAGES> image_bindings;
    struct VertexBinds {
        VertexInputs<vk::VertexInputAttributeDescription2EXT> attributes;
        VertexInputs<vk::VertexInputBindingDescription2EXT> bindings;
        VertexInputs<vk::Buffer> host_buffers;
        VertexInputs<vk::DeviceSize> host_offsets;
        VertexInputs<vk::DeviceSize> host_sizes;
        VertexInputs<vk::DeviceSize> host_strides;
        u32 num_buffers = 0;
        const StageBVertexMemoEntry* memo_hit = nullptr; ///< Stage 4B: zero-copy direct memo hit
        u64 memo_gen = 0;
    } vertex_binds;
    struct IndexBind {
        vk::Buffer handle;
        u64 offset;
        vk::IndexType type;
    } index_bind{};
    /// The direct draw whose vertex/index buffers BindResources may resolve early.
    struct DrawInputs {
        const GraphicsPipeline* pipeline;
        const PreparedDraw* prepared;
        u32 index_offset;
        bool is_indexed;
        bool pending;
        bool resolved;
    } draw_inputs{};
    // bbport: textures of a draw bound on the helper thread while this thread binds buffers.
    static bool BindHelperWanted();
    BindHelper bind_helper{BindHelperWanted()};
    struct TextureTask {
        struct Stage {
            const Shader::Info* info;
            const PreparedStage* prepared;
            const u32* flat_ud;
            Shader::Backend::Bindings binding;
            u32 write_index;
            u16 pure_cube_sampler_mask = 0u;
        };
        std::array<Stage, Shader::MaxStageTypes> stages;
        Gcn::BorderColorBuffer bc_base{};
        u32 count = 0;
        u32 completed = 0; ///< stages the helper bound; the rest are bound after the join
        bool barrier = false;
    } texture_task;
    u8 frame_fx_mask = 0;
    u8 frame_mb_mask = 0x0Au; // default: cam=2 (Default), obj=2 (Default)
    u8 frame_baked_atten = 0u; // 0 = 100% vanilla baked lightmaps; 255 = 0% pure RT test
    std::atomic<u8> frame_mb_fps_q4{16u}; // Q4.4 FPS normalization scale (16 = 1.0x at 30 FPS)
    bool frame_fx_mask_valid = false;
    vk::ImageView csm_normal_view{};
    vk::ImageLayout csm_normal_layout = vk::ImageLayout::eUndefined;
    vk::ImageView csm_rt_moon_view{};
    // Persistent G-Buffer RT2 (world-space normal) handle captured from ps_3fe9e964 across frames
    // so Smooth Normal-Offset CSM (ps_f55643de, which executes before ps_3fe9e964 each frame) can
    // sample the current frame's already-rendered G-Buffer normals; cleared only on image deletion.
    vk::ImageView csm_gbuf_normal_view{};
    VideoCore::ImageId csm_gbuf_normal_id{};
    u64 csm_gbuf_normal_uid = 0u;
    /// Draws whose textures the helper bound completely, partly or not at all (BB_FRAME_STATS).
    u64 helper_full = 0, helper_partial = 0, helper_serial = 0;
    /// The memoized cache entry of each image binding (FindImage memo taken), else null.
    boost::container::static_vector<ImageDescCacheEntry*, Shader::NUM_IMAGES> image_binding_entries;
    bool fault_process_pending{};
    bool attachment_feedback_loop{};
    bool needs_barrier{};
    // bbport: two-stage draw pipeline (stage B state; the thread is the last member so it
    // stops first).
    static inline thread_local const Gcn::Regs* stage_regs = nullptr;
    static inline thread_local const Gcn::ComputeProgram* stage_cs = nullptr;
    Gcn::Regs pipe_regs{};
    bool pipe_synced = false;
    std::array<Gcn::CbDbExtent, Gcn::NUM_COLOR_BUFFERS> pipe_cb_extent{};
    Gcn::CbDbExtent pipe_db_extent{};
    std::array<u16, Gcn::NUM_COLOR_BUFFERS> pipe_cb_uid{};
    u16 pipe_db_uid = 0;
    // Stage 7: FIFO packet compression caches between Stage A (`PostDraw`) and Stage B
    // (`RunDrawPacket`), separated onto distinct cache lines and stored on `Rasterizer` (0 bytes PT_TLS).
    static constexpr u32 kMaxCachedStageWords = 256;
    struct PipeRtMeta {
        std::array<Gcn::CbDbExtent, Gcn::NUM_COLOR_BUFFERS> cb_extent{};
        Gcn::CbDbExtent db_extent{};
        std::array<u16, Gcn::NUM_COLOR_BUFFERS> cb_uid{};
        u16 db_uid = 0;
        u16 uid_pad = 0;
    };
    static_assert(sizeof(PipeRtMeta) == 56);
    struct StageAUdMemo {
        const Shader::Info* info = nullptr;
        VAddr pgm_base = 0;
        u32 ud_size = 0;
        u32 flat_size = 0;
        std::array<u32, kMaxCachedStageWords> words{};
    };
    alignas(64) std::array<StageAUdMemo, Shader::MaxStageTypes> stage_a_ud_memo{};
    std::array<Gcn::Buffer, Shader::NUM_BUFFERS> stage_a_last_vsharps{};
    u32 stage_a_last_num_vsharps = ~0u;
    u64 stage_a_last_vsharps_gen = 0u;
    PipeRtMeta stage_a_last_rt_meta{};
    bool stage_a_rt_meta_valid = false;
    /// Stage 5 / Step 1: Stage-A pass & dynamic-state tracker for emitting compact `NativeDraw`
    /// (`bb_native_stream`) packets on steady-pass 3D draws without copying `Gcn::Regs` or
    /// `flattened_ud_buf`.
    struct NativeStageAPassTrack {
        bool valid = false;
        bool has_dyn = false;
        u32 cb_mask = 0;
        u32 mrt_mask = 0;
        u32 color_mode = 0;
        u32 msaa_samples = 0;
        bool depth_write = false;
        bool writes_stencil = false;
        bool depth_valid = false;
        bool stencil_valid = false;
        std::array<u16, Gcn::NUM_COLOR_BUFFERS> cb_uid{};
        u16 db_uid = 0;
        u16 last_rs_id = 0;
        u8 active_cb_mask = 0;
        bool want_depth = false;
        bool want_cb0_hint = false;
        u32 db_extent_raw = 0;
        std::array<u32, Gcn::NUM_COLOR_BUFFERS> cb_extent_raw{};
        u64 last_non_shader_epoch = 0;
        u64 targets_sig = 0;
        u64 last_dyn_epoch = 0;
        bb_native_stream::SetDynamicStatePayload last_dyn{};
    } native_stage_a_pass{};
    // Stage-A compact L1 cache for zero-atomic append-only sampler UID lookup (1.5 KiB, 99.3% hit;
    // written & read strictly on Stage A / bb:GpuComm; zero static TLS).
    struct StageASmpCacheEntry {
        u64 clean_qw0 = 0;
        u64 clean_qw1 = 0;
        u16 uid = 0;
        u16 pad = 0;
        u32 pad2 = 0;
    };
    static constexpr u32 kStageASmpCacheSize = 64u;
    std::array<StageASmpCacheEntry, kStageASmpCacheSize> stage_a_smp_cache{};
    // Stage-A persistent scratch buffer for NativeDraw packet serialization (avoids 8 KiB stack
    // frame / Windows __chkstk per draw on PostDraw).
    std::array<u32, 2048> native_stream_scratch_{};
    struct StageAFlatMemoEntry {
        VAddr key = 0;
        u32 size = 0;
        u32 offset = 0;
        u64 subm_seq = ~0ull;
        u64 epoch_sig = 0;
        u64 start_pos = 0;
    };
    static constexpr u32 kStageAFlatMemoSize = 256u;
    std::array<StageAFlatMemoEntry, kStageAFlatMemoSize> stage_a_flat_memo_{};
    std::unique_ptr<NativeStreamConsumer> native_consumer;
    alignas(64) std::array<std::array<u32, kMaxCachedStageWords>, Shader::MaxStageTypes>
        stage_b_ud_cache{};
    std::array<Gcn::Buffer, Shader::NUM_BUFFERS> stage_b_last_vsharps{};
    /// Stage A: small read-only guest buffers copied into the constant ring for a packet.
    struct RingBinding {
        u32 index;  ///< buffer resource of the stage
        u32 size;
        u64 offset; ///< in the ring; RingPending / RingNotCopied with resolve workers
        VAddr address;
        u32 ring;   ///< 0: stage A's constant_ring, 1 + n: resolve worker n's
        u32 always_note; ///< resolve workers: note the read even when copied (HLE compute)
    };
    static constexpr u64 RingPending = ~0ull;    ///< stage A left the copy to a resolve worker
    static constexpr u64 RingNotCopied = ~1ull;  ///< the worker left it to stage B (ObtainBuffer)
    /// Stage 2 (resolve workers): checks and copies the constants stage A left pending in a packet.
    static void ResolvePacket(void* context, u8* packet, u32 size, u64 number, u32 worker);
    std::vector<std::unique_ptr<ConstantRing>> worker_rings; ///< one per resolve worker
    [[nodiscard]] vk::Buffer RingHandle(u32 ring) const {
        return ring == 0 ? constant_ring->Handle() : worker_rings[ring - 1]->Handle();
    }
    /// Stage A: the newest draw pipe packet that reads guest memory, hashed per granule with a
    /// 24-bit granule tag + active-collision bit so unrelated vertex/index buffers never cause
    /// false-positive ConstRam GPU waits while preserving 0% false negatives.
    struct PendingReads {
        static constexpr u64 Shifts[4] = {8, 12, 16, 19};
        static constexpr u64 Limits[3] = {4_KB, 32_KB, 256_KB};
        static constexpr u32 Bits = 16;
        static constexpr u64 kPktBits = 39;
        static constexpr u64 kPktMask = (u64{1} << kPktBits) - 1;
        static constexpr u64 kTagMask = 0xFFFFFFull;
        static constexpr u64 kCollidedBit = u64{1} << 63;

        // Atomic: resolve workers note reads and look up writes while stage A notes them.
        std::array<std::vector<std::atomic<u64>>, 4> tables{
            std::vector<std::atomic<u64>>(1u << Bits), std::vector<std::atomic<u64>>(1u << Bits),
            std::vector<std::atomic<u64>>(1u << Bits), std::vector<std::atomic<u64>>(1u << Bits)};
        static u64 Slot(u64 granule, u32 level) {
            return ((granule * 4 + level) * 0x9E3779B97F4A7C15ull) >> (64 - Bits);
        }
        static u64 Tag(u64 granule) {
            return ((granule * 0xBF58476D1CE4E5B9ull) >> 40) & kTagMask;
        }
        static u64 MergeEntry(u64 seen, u64 tag, u64 pkt, u64 retired) {
            pkt &= kPktMask;
            const u64 cur_pkt = seen & kPktMask;
            if (cur_pkt <= retired) {
                return (tag << kPktBits) | pkt;
            }
            const u64 max_pkt = std::max(cur_pkt, pkt);
            if ((seen & kCollidedBit) == 0 && ((seen >> kPktBits) & kTagMask) == tag) {
                return (tag << kPktBits) | max_pkt;
            }
            return kCollidedBit | max_pkt;
        }
        /// Exact interval cache for ranges past Limits[2] (> 256 KiB); evicted entries spill into
        /// level 3 (512 KiB granules) only if still unretired. Written by stage A only.
        struct Big {
            std::atomic<VAddr> begin{0}, end{0};
            std::atomic<u64> packet{0};
        };
        std::array<Big, 128> big{};
        u32 big_next = 0;
        std::atomic<u64> total_max{0};
        std::atomic<u64> big_max{0};
        std::array<std::atomic<u64>, 4> level_max{};
        /// Substep 4.8: L1/L2-resident 1 MiB page max-packet filter (`(VAddr >> 20) & 4095`, 32 KiB)
        /// rejecting untouched multi-MiB ranges in O(1) and narrowing partial overlaps before
        /// scanning `big[128]` or 256-byte `tables[0]` granules.
        std::array<std::atomic<u64>, 4096> mpage_max{};
        std::atomic<u64> mpage_overflow_max{0};
        std::atomic<VAddr> active_min_addr{~VAddr{0}};
        std::atomic<VAddr> active_max_addr{0};
        static void BumpMax(std::atomic<u64>& target, u64 packet, bool single_writer) {
            u64 seen = target.load(std::memory_order_relaxed);
            if (seen >= packet) {
                return;
            }
            if (single_writer) {
                target.store(packet, std::memory_order_relaxed);
                return;
            }
            while (seen < packet &&
                   !target.compare_exchange_weak(seen, packet, std::memory_order_relaxed)) {
            }
        }
        void NoteMpages(VAddr address, u64 size, u64 packet, bool single_writer) noexcept {
            const VAddr last_addr = (address + size > address) ? (address + size - 1) : ~VAddr{0};
            const u64 m0 = address >> 20;
            const u64 m1 = last_addr >> 20;
            if (m1 - m0 < 64) {
                for (u64 m = m0; m <= m1; ++m) {
                    BumpMax(mpage_max[m & 4095u], packet, single_writer);
                }
            } else {
                BumpMax(mpage_overflow_max, packet, single_writer);
            }
        }
        void UpdateAddrBounds(VAddr address, u64 size, u64 prev_max, u64 retired,
                              bool single_writer) {
            const VAddr end = address + size;
            if (single_writer && prev_max <= retired) {
                active_min_addr.store(address, std::memory_order_relaxed);
                active_max_addr.store(end, std::memory_order_relaxed);
                return;
            }
            VAddr cur_min = active_min_addr.load(std::memory_order_relaxed);
            if (address < cur_min) {
                if (single_writer) {
                    active_min_addr.store(address, std::memory_order_relaxed);
                } else {
                    while (address < cur_min && !active_min_addr.compare_exchange_weak(
                                                    cur_min, address, std::memory_order_relaxed)) {
                    }
                }
            }
            VAddr cur_max = active_max_addr.load(std::memory_order_relaxed);
            if (end > cur_max) {
                if (single_writer) {
                    active_max_addr.store(end, std::memory_order_relaxed);
                } else {
                    while (end > cur_max && !active_max_addr.compare_exchange_weak(
                                                cur_max, end, std::memory_order_relaxed)) {
                    }
                }
            }
        }
        void Note(VAddr address, u64 size, u64 packet, bool single_writer = false,
                  u64 retired = 0) {
            if (size == 0 || packet <= retired) {
                return;
            }
            const u64 prev_max = total_max.load(std::memory_order_relaxed);
            UpdateAddrBounds(address, size, prev_max, retired, single_writer);
            BumpMax(total_max, packet, single_writer);
            if (size > Limits[2]) {
                NoteMpages(address, size, packet, single_writer);
                BumpMax(big_max, packet, single_writer);
                u32 free_idx = ~0u;
                for (u32 i = 0; i < big.size(); ++i) {
                    auto& b = big[i];
                    const VAddr b_end = b.end.load(std::memory_order_relaxed);
                    if (b_end == 0) {
                        if (free_idx == ~0u) {
                            free_idx = i;
                        }
                        continue;
                    }
                    const u64 b_pkt = b.packet.load(std::memory_order_relaxed);
                    if (b.begin.load(std::memory_order_relaxed) == address &&
                        b_end == address + size) {
                        if (b_pkt < packet) {
                            b.packet.store(packet, std::memory_order_relaxed);
                        }
                        return;
                    }
                    if (free_idx == ~0u && b_pkt <= retired) {
                        free_idx = i;
                    }
                }
                auto& out = free_idx != ~0u ? big[free_idx] : big[big_next++ % big.size()];
                if (const VAddr end = out.end.load(std::memory_order_relaxed); end != 0) {
                    const u64 old_pkt = out.packet.load(std::memory_order_relaxed);
                    if (old_pkt > retired) {
                        const VAddr begin = out.begin.load(std::memory_order_relaxed);
                        NoteTables(begin, end - begin, old_pkt, single_writer, retired);
                    }
                    out.end.store(0, std::memory_order_release);
                }
                out.packet.store(packet, std::memory_order_relaxed);
                out.begin.store(address, std::memory_order_relaxed);
                out.end.store(address + size, std::memory_order_release);
                return;
            }
            NoteTables(address, size, packet, single_writer, retired);
        }
        void NoteTables(VAddr address, u64 size, u64 packet, bool single_writer = false,
                        u64 retired = 0) {
            if (size == 0 || packet <= retired) {
                return;
            }
            const u64 prev_max = total_max.load(std::memory_order_relaxed);
            UpdateAddrBounds(address, size, prev_max, retired, single_writer);
            BumpMax(total_max, packet, single_writer);
            NoteMpages(address, size, packet, single_writer);
            const u32 level = size <= Limits[0] ? 0 : size <= Limits[1] ? 1 : size <= Limits[2] ? 2 : 3;
            BumpMax(level_max[level], packet, single_writer);
            auto& table = tables[level];
            if (single_writer) {
                for (u64 g = address >> Shifts[level]; g <= (address + size - 1) >> Shifts[level];
                     ++g) {
                    auto& slot = table[Slot(g, level)];
                    const u64 seen = slot.load(std::memory_order_relaxed);
                    const u64 desired = MergeEntry(seen, Tag(g), packet, retired);
                    if (desired != seen) {
                        slot.store(desired, std::memory_order_relaxed);
                    }
                }
                return;
            }
            for (u64 g = address >> Shifts[level]; g <= (address + size - 1) >> Shifts[level];
                 ++g) {
                const u64 tag = Tag(g);
                auto& slot = table[Slot(g, level)];
                u64 seen = slot.load(std::memory_order_relaxed);
                for (;;) {
                    const u64 desired = MergeEntry(seen, tag, packet, retired);
                    if (desired == seen ||
                        slot.compare_exchange_weak(seen, desired, std::memory_order_relaxed)) {
                        break;
                    }
                }
            }
        }
        u64 Newest(VAddr address, u64 size, u64 min_needed = 1) const {
            if (size == 0 || total_max.load(std::memory_order_relaxed) < min_needed) {
                return 0;
            }
            const VAddr cur_min = active_min_addr.load(std::memory_order_relaxed);
            const VAddr cur_max = active_max_addr.load(std::memory_order_relaxed);
            const VAddr req_end = (address + size > address) ? (address + size) : ~VAddr{0};
            if (req_end <= cur_min || address >= cur_max) {
                return 0;
            }
            VAddr q_addr = std::max(address, cur_min);
            VAddr q_end = std::min(req_end, cur_max);
            if (q_addr >= q_end) {
                return 0;
            }
            const u64 m0 = q_addr >> 20;
            const u64 m1 = (q_end - 1) >> 20;
            if (mpage_overflow_max.load(std::memory_order_relaxed) < min_needed &&
                (m1 - m0) < 64) {
                u64 first_hit = ~0ULL;
                u64 last_hit = 0ULL;
                for (u64 m = m0; m <= m1; ++m) {
                    if (mpage_max[m & 4095u].load(std::memory_order_relaxed) >= min_needed) {
                        if (first_hit == ~0ULL) {
                            first_hit = m;
                        }
                        last_hit = m;
                    }
                }
                if (first_hit == ~0ULL) {
                    return 0;
                }
                const VAddr hit_begin = static_cast<VAddr>(first_hit << 20);
                const VAddr hit_end = (last_hit < (~0ULL >> 20))
                                          ? static_cast<VAddr>((last_hit + 1ULL) << 20)
                                          : ~VAddr{0};
                q_addr = std::max(q_addr, hit_begin);
                q_end = std::min(q_end, hit_end);
                if (q_addr >= q_end) {
                    return 0;
                }
            }
            u64 newest = 0;
            if (big_max.load(std::memory_order_relaxed) >= min_needed) {
                for (const auto& b : big) {
                    const u64 bpkt = b.packet.load(std::memory_order_relaxed);
                    if (bpkt < min_needed || bpkt <= newest) {
                        continue;
                    }
                    const VAddr end = b.end.load(std::memory_order_acquire);
                    if (end > q_addr && b.begin.load(std::memory_order_relaxed) < q_end) {
                        newest = bpkt;
                    }
                }
            }
            for (u32 level = 0; level < 4; ++level) {
                if (level_max[level].load(std::memory_order_relaxed) <
                    std::max(min_needed, newest + 1)) {
                    continue;
                }
                for (u64 g = q_addr >> Shifts[level]; g <= (q_end - 1) >> Shifts[level]; ++g) {
                    const u64 entry = tables[level][Slot(g, level)].load(std::memory_order_relaxed);
                    const u64 pkt = entry & kPktMask;
                    if (pkt < min_needed || pkt <= newest) {
                        continue;
                    }
                    if ((entry & kCollidedBit) == 0 &&
                        ((entry >> kPktBits) & kTagMask) != Tag(g)) {
                        continue;
                    }
                    newest = pkt;
                }
            }
            return newest;
        }
    };
    PendingReads pending_reads;
    PendingReads pending_gpu_reads;
    std::atomic<u64> gpu_retired_packet{0};
    u64 gpu_retired_min_tick = 1;
    u64 AdvanceGpuRetiredPacket();
    /// Stage A: packets whose constants a resolve worker copies, by the bytes they read (a
    /// constant RAM dump over them waits for the workers first: WaitForPendingReads).
    PendingReads pending_resolve;

    /// V2.4: Stage-A-exclusive L1D write-combining cache (256 slots = 8 KiB) coalescing repeated
    /// (address, size, mask) buffer read notes across draws before touching the 6 MiB atomic hash
    /// tables. Flushed automatically before every WaitForPendingReads / DrainDrawPipe / RetireSubmission.
    static constexpr u8 kCoalesceResolve = 1u << 0;
    static constexpr u8 kCoalesceStageB  = 1u << 1;
    static constexpr u8 kCoalesceGpuInPl = 1u << 2;
    struct CoalescedReadEntry {
        VAddr addr = 0;
        u64 size = 0;
        u64 packet = 0;
        u8 mask = 0;
    };
    static constexpr size_t kStageACoalescerSlots = 256;
    std::array<CoalescedReadEntry, kStageACoalescerSlots> stage_a_read_coalescer{};
    u64 stage_a_cached_gpu_retired = 0;
    u64 stage_a_last_gpu_retired_pkt = 0;
    bool stage_a_coalescer_dirty = false;
    void NoteStageACoalescedRead(VAddr address, u64 size, u64 packet, u8 mask);
    void FlushStageAReadCoalescer();
    /// Stage B: the scheduler tick each recent packet was recorded in (packet number & mask).
    struct PacketTick {
        std::atomic<u64> packet{0}, tick{0};
    };
    std::unique_ptr<std::array<PacketTick, 1u << 16>> packet_ticks =
        std::make_unique<std::array<PacketTick, 1u << 16>>();
    PendingReads pending_write_table; ///< the same per granule for GPU writes queued (NotePendingGpuWrite)
    /// Copies into guest memory by the command processor since the GPU last ran everything
    /// (a ring; `copies_begin`..`copies_end` bounds them all, empty when begin >= end).
    struct CopyIntoMemory {
        VAddr begin, end;
    };
    std::array<CopyIntoMemory, 64> copies_into_memory{};
    u32 num_copies_into_memory = 0;
    VAddr copies_begin = ~VAddr{0}, copies_end = 0;
    u64 copies_mask = 0;
    void SyncProgramWrites(VAddr address, u64 size);
    u64 untracked_reads_packet = 0; ///< newest packet reading guest memory it does not list
    u64 constram_waits_skipped = 0; ///< statistics: CPU writes that did not have to wait
    u64 constram_gpu_waits = 0;       ///< statistics: dumps that waited for the GPU (WaitForInPlaceReads)
    u64 constram_gpu_wait_cycles = 0;
    u64 proxy_samples = 0; ///< texture bindings that read a scene proxy (statistics)
    float sampler_lod_bias = 0.0f; ///< bbport: extra bias of this draw's samplers
    bool pipeline_is_compute = false; ///< bbport: the bound pipeline of BindResources
    bool scene_debug_frame = false; ///< BB_SCENE_DEBUG: this frame's passes are printed
    u32 preupload_frame = ~0u; ///< bbport: frame of the last background pre-upload
    bool PendingWriteOverlaps(VAddr address, u64 size);
    /// Stage B: the ring bindings of the stages of the packet being recorded.
    struct RingStage {
        const Shader::Info* info;
        const RingBinding* bindings;
        u32 count;
    };
    std::array<RingStage, Shader::MaxStageTypes> ring_stages{};
    u32 num_ring_stages = 0;
    /// bbport: the vertex stream V#s of the packet being recorded (stage B; empty elsewhere).
    std::span<const Gcn::Buffer> packet_vsharps;
    const RingBinding* FindRingBinding(const Shader::Info& stage, u32 index) const {
        for (u32 i = 0; i < num_ring_stages; ++i) {
            if (ring_stages[i].info == &stage) {
                for (u32 j = 0; j < ring_stages[i].count; ++j) {
                    if (ring_stages[i].bindings[j].index == index) {
                        // Left to stage B by its resolve worker: bound as without a ring.
                        const auto& binding = ring_stages[i].bindings[j];
                        return binding.offset >= RingNotCopied ? nullptr : &binding;
                    }
                }
                return nullptr;
            }
        }
        return nullptr;
    }
    static constexpr size_t kDirectBufImgCopyMemoSlots = 64;
    struct DirectBufImgCopyMemo {
        VAddr src_va{0};
        VAddr dst_va{0};
        u32 byte_size{0};
        VideoCore::ImageId src_id{};
        VideoCore::ImageId dst_id{};
        u64 tex_gen{0};
    };
    std::array<DirectBufImgCopyMemo, kDirectBufImgCopyMemoSlots> direct_buf_img_copy_memo{};
    VideoCore::DirectBuffers::Manager direct_buffers{instance, scheduler, runtime};
    std::unique_ptr<ConstantRing> constant_ring;
    std::unique_ptr<LightTileBatcher> light_tile_batcher;
    std::unique_ptr<VsmShadowMemo> vsm_shadow_memo;
    std::unique_ptr<ObjectVelocityCuller> object_vel_culler;
    std::unique_ptr<SceneOcclusionCuller> scene_occlusion_culler;
    std::unique_ptr<VfxUiBatcher> vfx_ui_batcher;
    std::unique_ptr<class OcclusionQueries> occlusion;
    std::atomic<bool> guest_occlusion_seen{false};
    std::unique_ptr<class ButtonPrompts> prompts; ///< bbport: the key guide icons for the device in use
    std::unique_ptr<class PortraitStudio> portrait_studio; ///< Alpha-aware AA, mipmaps, & studio post-process for SYSTEX_Menu_* offscreen views
    vk::Sampler pending_portrait_sampler{}; ///< Single-draw trilinear mipmap sampler override for SYSTEX_Menu_* Scaleform quad
    std::unique_ptr<class AsyncComputeQueue> async_compute; ///< Sprint 1: dedicated hardware Async Compute Queue
    std::unique_ptr<class NativePostFx> native_postfx; ///< Remaster v2: native Vulkan 1.3 PostFX (A/B vs Yebis2)
    std::unique_ptr<NativeSsr> native_ssr; ///< Native Vulkan 1.3 Compute Hi-Z SSR (pre-VFX current-frame)
    NativeSsrInputs native_ssr_inputs{};   ///< G-Buffer/IBL views & cbSceneParam captured on ps_3fe9e964
    void MaybeCaptureNativeSsrInputs(const GraphicsPipeline* pipeline, const RenderState& state);
    std::unique_ptr<VkVolumetricFog> volumetric_fog; ///< Stage 1 (v1.3.9): Native Volumetric Froxel Fog
    VolFogCsmCapture volfog_csm_capture_{};          ///< Live 4-cascade CSM atlas & matrices from ps_f55643de
    VolFogDirLightCapture volfog_dir_capture_{};     ///< Live directional Moon/Sun CB from ps_d92266b9
    void MaybeCaptureVolFogCsmInputs(const GraphicsPipeline* pipeline, const RenderState& state);
    void MaybeCaptureVolFogDirLightInputs(const GraphicsPipeline* pipeline,
                                          const RenderState& state);
    std::array<VideoCore::ImageId, 6> last_gbuf_rt_ids_{};
    std::array<vk::Format, 6> last_gbuf_rt_fmts_{};
    VideoCore::ImageId last_gbuf_db_id_{};
    u32 last_gbuf_w_{0u};
    u32 last_gbuf_h_{0u};
    void MaybeCaptureGbufRtCompare(const GraphicsPipeline* pipeline, const RenderState& state);
    struct DbgBisectMeshKey {
        u64 vs = 0;
        u64 ps = 0;
        u32 idx_cnt = 0;
        u32 inst_cnt = 1;
        u16 w = 0;
        u16 h = 0;
        u8 mrt = 0;
        u8 cull = 0;
    };
    struct DbgShadowSeenEntry {
        u32 idx_cnt = 0;
        u16 res = 0;
        u8 is_csm = 0;
        u8 cull = 0;
        u64 vs = 0;
        u64 ps = 0;
    };
    static constexpr u32 kMaxDbgBisectKeys = 2048u;
    static constexpr u32 kMaxDbgShadowSeen = 2048u;
    int dbg_bisect_last_filter = -1;
    bool dbg_bisect_frozen = false;
    u32 dbg_bisect_table_count = 0;
    u32 dbg_bisect_live_count = 0;
    u32 dbg_bisect_shadow_count = 0;
    u32 dbg_bisect_logged_count = 0;
    bool dbg_bisect_log_frame = false;
    u64 dbg_bisect_pin_epoch = 0;
    u32 dbg_bisect_pin_count = 0;
    bool dbg_bisect_detail_captured = false;
    u32 dbg_bisect_ps_tex_count = 0;
    std::array<BbDrawBisect::LegacyDrawTexCapture, BbDrawBisect::kMaxLegacyDrawTextures>
        dbg_bisect_ps_tex{};
    std::array<BbDrawBisect::PinnedDrawKey, BbDrawBisect::kMaxPinnedDraws> dbg_bisect_pinned{};
    std::array<DbgBisectMeshKey, kMaxDbgBisectKeys> dbg_bisect_table{};
    std::array<DbgBisectMeshKey, kMaxDbgBisectKeys> dbg_bisect_live{};
    std::array<DbgShadowSeenEntry, kMaxDbgShadowSeen> dbg_bisect_shadow_seen{};
    std::unique_ptr<class VsmBlurBatcher> vsm_blur_batcher; ///< Pack #4 v2: Deferred Single-Wave Compute VSM blur batcher
    std::unique_ptr<class BilateralBlurCompute> bilateral_blur; ///< Pack #3: Compute + LDS 12-tap bilateral shadow blur (ps_11ffdfb5)
    std::unique_ptr<class NativeAo> native_ao; ///< Full-Resolution Native Vulkan 1.3 Compute AO (VBAO / XeGTAO)
    bool native_ao_upscale_armed = false; ///< True once ps_c45c51cb has run for main scene (safe to skip half-res ps_cbbca5dc/83da8467)
    VideoCore::ImageId rtao_nrm_id_{};    ///< G-Buffer normal captured from ps_cbbca5dc/83da8467 for Hardware RTAO
    u64 rtao_nrm_uid_{0u};
    vk::ImageView rtao_nrm_view_{};
    std::unique_ptr<class LightShaftCompute> light_shaft; ///< Pack #6: Half-res FP16 LightShaft Compute + Sparse Additive Composite (ps_e55e45eb)
    std::unique_ptr<class SsrSpdCompute> ssr_spd; ///< Phase 2 (v1.2.4): Compute SPD (LDS) for SSR glossy mips 1..5
    std::unique_ptr<class GpuTimestamps> timestamps;
    std::unique_ptr<class IndirectGuard> indirect_guard; ///< stage B only (lazily)
    std::unique_ptr<class BindlessRegistry> bindless_registry;      ///< GPU-Driven Tier 2 Set 2 Bindless Registry
    std::unique_ptr<class StaticMeshRegistry> static_mesh_registry; ///< GPU-Driven Tier 1/2 + RT foundation
    std::unique_ptr<class VkShadowMdiPass> shadow_mdi_pass;         ///< GPU-Driven Tier 1 batched shadow MDI executor
    std::unique_ptr<class VkGbufMdiPass> gbuf_mdi_pass;             ///< GPU-Driven Tier 2 static G-Buffer MDI executor
    std::unique_ptr<class VkClusteredLightPass> clustered_light_pass; ///< Stage 2 Forward+ 3D Clustered Light Culler
    bool clustered_light_pass_enabled_{false};
    std::unique_ptr<class VkGpuSkinningPass> gpu_skinning_pass;       ///< Stage 3 GPU Compute Skinning (Phase A)
    bool gpu_skinning_pass_enabled_{false};
    std::unique_ptr<VkRtAccelManager> rt_accel;                       ///< Stage 2 (v1.3.9) Hardware RT BLAS/TLAS & BVH Debug View
    std::unique_ptr<VkRtEmissivePool> rt_emissive_pool;               ///< Stage PT-2B (v1.3.9) Unified Emissive Mesh + Fire Light Pool & GPU CDF
    std::unique_ptr<VkRtRestirDiPass> rt_restir_di;                   ///< Stage PT-2C (v1.3.9) Spatiotemporal ReSTIR Direct Illumination
    std::unique_ptr<VkRtRadianceHashGrid> rt_hash_grid;               ///< Stage PT-3A (v1.3.9) World-Space Multi-Scale Radiance Hash Grid
    std::unique_ptr<VkPathTracerPass> rt_path_tracer;                 ///< Stage PT-3B (v1.3.9) Unified Multi-Bounce Path Tracer + ReSTIR GI
    std::unique_ptr<VkRtShadowsPass> rt_shadows;                      ///< Stage 3A (v1.3.9) Hardware RT Moon & Unlimited Local Shadows
    std::unique_ptr<VkRtReflectionsPass> rt_reflections;              ///< Stage 3B (v1.3.9) Hardware RT Reflections (Adaptive RT / Full RT)
    std::unique_ptr<VkRtGiPass> rt_gi;                                ///< Stage 3C+3D (v1.3.9) Hardware RTAO + Hardware RT-GI
    VideoCore::ImageId clustered_ssao_target_id_{};
    u64 clustered_ssao_target_uid_{0u};
    VideoCore::SubresourceRange clustered_ssao_target_range_{};
    bool clustered_ssao_captured_this_frame_{false};
    bool clustered_ssao_prepared_this_frame_{false};
    vk::ImageView clustered_ssao_view_{};
    vk::ImageLayout clustered_ssao_layout_{vk::ImageLayout::eShaderReadOnlyOptimal};
    vk::Format clustered_ssao_fmt_{vk::Format::eUndefined};
    u32 clustered_ssao_w_{0u};
    u32 clustered_ssao_h_{0u};
    /// Submissions (prepared draws) kept alive until stage B reaches the position.
    std::deque<std::pair<u64, std::shared_ptr<const void>>> pipe_keepalive;
    std::unique_ptr<DrawPipe> draw_pipe;
    bool unified_pipe = false;

    /// BB_HONEST_LABELS (SignalAfterGpu). Last: its thread stops before the scheduler goes.
    struct GpuSignal {
        u64 tick;
        std::function<void()> signal;
        VAddr label;
        u64 value;
    };
    void GpuSignalLoop(std::stop_token token);
    /// bbport: GpuSignalLoop has waited 10 s for `tick`: prints whether the GPU or the port is stuck.
    void GpuWatchdog(u64 tick);
    std::mutex gpu_signals_mutex;
    std::condition_variable_any gpu_signals_cv;
    std::deque<GpuSignal> gpu_signals;
    /// bbport: signals registered on the draw recording thread since it last handed them over
    /// (PublishSignals: at the end of each guest submission and at every flush), one lock per
    /// batch instead of per fence (~450 fences a frame).
    std::vector<GpuSignal> local_signals;
    std::atomic<u32> local_signal_count{0};
    void PublishSignals();
    /// Draw pipe position up to which the recording thread's signals are handed over: fences
    /// handed to it before are in gpu_signals (or written).
    std::atomic<u64> signals_published_upto{0};
    std::atomic<bool> signal_flush_requested{false};
    std::jthread gpu_signal_thread;
    void SubmitForSignalsNow();
    /// steady_clock nanoseconds of the last submission (written by both pipeline stages).
    std::atomic<s64> last_flush_ns{0};
    mutable std::atomic<VAddr> mt_scene_depth_addr{0};
    VideoCore::ImageId last_scene_depth_id{};
    u64 last_scene_depth_uid{0};
    std::mutex fused_gamma_mutex;
    FusedGammaDisplay fused_gamma_display{};

    struct LocalShadowStaticState {
        bool build_active = false;
        u32 build_slot = 0u;
        u32 build_dim = 0u;
        u64 build_cam_hash = 0ull;
        VideoCore::ImageId build_color_id{};
        u32 build_color_layer = 0u;
        VideoCore::ImageId build_depth_id{};
        u32 build_depth_layer = 0u;
        bool load_active = false;
        bool load_full = false;
        u32 load_slot = 0u;
        u32 load_dim = 0u;
        u64 load_cam_hash = 0ull;
        bool load_has_dyn = false;
        bool load_color_done = false;
        VideoCore::ImageId face_color_id{};
        u32 face_color_layer = 0u;
        u32 face_color_dim = 0u;
    };
    LocalShadowStaticState local_shadow_static_state{};
    struct ShadowMdiLastTarget {
        VideoCore::ImageId id{};
        u64 uid = 0u;
        u32 layer = 0u;
        u32 dim = 0u;
        bool valid = false;
    };
    ShadowMdiLastTarget shadow_mdi_last_color_{};
    ShadowMdiLastTarget shadow_mdi_last_depth_{};
    ShadowMdiLastTarget skin_shadow_last_color_{};
    ShadowMdiLastTarget skin_shadow_last_depth_{};
    VideoCore::ImageId shadow_mdi_csm_atlas_id_{};
    u64 shadow_mdi_csm_atlas_uid_{0u};
    bool target_unregistered_mid_pass{false};
    bool pending_gbuf_mdi_active_{false};
    bool pending_skin_gbuf_target_audit_{false};
    bool pending_skin_gbuf_mdi_active_{false};
    u32 pending_gbuf_mdi_frame_id_{0u};
    u32 pending_gbuf_mdi_flags_{0u};
    u64 pending_skin_gbuf_mdi_seq_{0u};
    u32 pending_skin_gbuf_mdi_flags_{0u};
    u64 gbuf_mdi_armed_window_{0u};
    u64 gbuf_mdi_exec_window_{0u};
    u64 gbuf_mdi_warn_last_ns_{0u};
    bool TryHandleLocalShadowStaticClearColor(VideoCore::ImageId image_id, VideoCore::Image& image,
                                              const VideoCore::SubresourceRange& range);

    struct PendingLightCmbAlbedo {
        bool active = false;
        bool consumed_by_composite = false;
        bool use_proxy = false;
        VideoCore::ImageId dst_id{};
        VideoCore::ImageId irrad_id{};
        VideoCore::ImageId albedo_id{};
        u64 dst_uid = 0u;
        u64 irrad_uid = 0u;
        u64 albedo_uid = 0u;
        vk::ImageView dst_view{};
        vk::ImageView irrad_view{};
        vk::ImageView albedo_view{};
        u32 width = 0u;
        u32 height = 0u;
    };
    PendingLightCmbAlbedo pending_cmb_albedo{};
    vk::UniqueDescriptorSetLayout cmb_albedo_dsl;
    vk::UniquePipelineLayout cmb_albedo_layout;
    vk::UniquePipeline cmb_albedo_pipe;
    bool cmb_albedo_fuse_logged = false;
    bool cmb_albedo_mat_logged = false;
    void OnDirectClearImageForCmbAlbedo(VideoCore::ImageId image_id);

    // Real 1x1x6 zeroed dummy sampled views bound in place of VK_NULL_HANDLE on null T# array/depth
    // descriptors so OpImageQuerySizeLod (`textureSize`) is 100% spec-legal on AMD RDNA 4 LLPC.
    VideoCore::HostImage null_sampled_color_img_;
    vk::UniqueImageView null_sampled_2d_array_view_;
    VideoCore::HostImage null_sampled_depth_img_;
    vk::UniqueImageView null_sampled_depth_2d_view_;
    vk::UniqueImageView null_sampled_depth_2d_array_view_;
    void InitNullSampledViews();
};

/// Step 1 Fire/SFX Remaster diagnostic: records all 1-MRT forward/VFX/blended draws over a short
/// window (both Stage-A and MT workers) and writes a sorted summary to `logs/sfx_fire_dump.txt`.
void StartSfxFireDump(u32 duration_ms = 5000u) noexcept;
[[nodiscard]] bool IsSfxFireDumpActive() noexcept;
[[nodiscard]] u32 GetSfxFireDumpLastCount() noexcept;
void RecordSfxFireDumpDraw(const GraphicsPipeline* pipeline, u32 width, u32 height, u32 num_mrts,
                           bool has_depth, u32 num_indices, u32 num_instances, bool is_mt,
                           bool is_ui_phase) noexcept;

} // namespace Vulkan

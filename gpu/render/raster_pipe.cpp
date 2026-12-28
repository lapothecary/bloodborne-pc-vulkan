// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: Rasterizer, the two-stage draw pipeline: stage A (GPU command thread) packs each draw
// (dirty registers, user data, constants) and stage B (draw recording thread) records it.

#include <algorithm>
#include <cstring>
#include "render/raster_internal.h"
#include "render/cpu2_opt.h"
#include "render/direct_states.h"
#include "render/vk_light_tile_batch.h"
#include "render/vk_vsm_shadow_memo.h"
#include "render/vk_vsm_blur_batcher.h"
#include "render/vk_obj_vel_cull.h"
#include "render/vk_vfx_ui_batch.h"
#include "buffers/direct_buffers.h"
#include "textures/direct_textures.h"
#include "cp/cp_tasks.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

extern "C" bool BbLookupMappedEnd(u64 address, uintptr_t& out_end);

namespace Vulkan {

namespace {
inline bool FastNonCeRamSkip() noexcept {
    static const bool on =
        gx_direct_vk::EnabledV5Sub(gx_direct_vk::kV5Sub_DecommissionLegacyPm4);
    return on;
}

inline bool StageARingBypass() noexcept {
    static const bool on =
        gx_direct_vk::EnabledV6Sub(gx_direct_vk::kV6Sub_StageARingBypass);
    return on;
}

inline bool StageAFastConst() noexcept {
    static const bool on =
        gx_direct_vk::EnabledV7Sub(gx_direct_vk::kV7Sub_StageAFastConstAndPrep);
    return on;
}
} // namespace

// bbport: two-stage draw pipeline (vk_draw_pipe.h). Packet layout, 8-byte aligned parts:
// DrawPacket, u16 block indices, u32 block words (RegDirty::BlockWords each), then per stage a
// PacketStage with its user data and flattened user data, then (verification) the full file.
namespace {
enum class PacketKind : u32 { Draw, Task, Dispatch, Special, Indirect, IndirectDispatch, NativeDraw };
struct TaskPacket {
    PacketKind kind;
    u8 preserves_pass;
    u32 size;
    Rasterizer::OrderedTask task;
};
/// Stage 5 / Step 1: Compact 32-byte wrapper carrying a flat `bb_native_stream` binary draw chunk
/// (`SetPipelineState` -> delta `SetDynamicState` -> `SetVertexBuffers` -> `BindStageResources`* ->
/// `DrawIndexed`/`DrawAuto`) directly from Stage A to Stage B's `NativeStreamConsumer`.
struct NativeDrawPacket {
    PacketKind kind;
    u16 occ_handoff;
    u16 stream_dwords;
    u32 worker; ///< Resolve worker that stamped `kNativeRingPending` CBs (~0u = none)
    u32 subm_seq32; ///< Low 32 bits of `Liverpool::graphics_subm_seq` for zero-XXH3 `cueHeap` memo
    u64 ring_end;
    u64 worker_ring_end;
};
static_assert(sizeof(NativeDrawPacket) == 32u, "NativeDrawPacket must be 32 bytes");
struct DrawPacket {
    static constexpr u8 kHasRtMeta = 0x20u;
    static constexpr u8 kReusePrevVsharps = 0x40u;
    static constexpr u8 kCompactStageBDesc = 0x80u;
    PacketKind kind;
    u16 occ_handoff; ///< Step 5.2: Stage-A occlusion probe entry idx, kOccNoProbe, or kOccStageBFallback
    u8 gbuf_bucket;  ///< Stage-A precomputed 4-bucket Hi-Z reorder index (0..3, or 0xFF fallback)
    u8 pad0;
    const Pipeline* pipeline;
    const PreparedDraw* prepared;
    u32 index_offset;
    u8 is_indexed;
    u8 regs_reset;
    u16 num_blocks;
    u32 num_stages;
    u32 verify;
    u64 stage_b_mask[2];
    u32 num_vsharps; ///< V#s of the vertex streams, after the indirect arguments
    u32 worker; ///< the resolve worker that copied constants for it (~0u: none)
    u64 ring_end; ///< constant ring position after this packet's copies
    u64 worker_ring_end; ///< the same in that worker's ring
    u16 rs_id; ///< Stage 4A: DirectStates RasterStateId (0 = legacy Gcn::Regs fallback)
    u16 bs_id; ///< Stage 4A: DirectStates BlendStateId (0 = legacy Gcn::Regs fallback)
    u16 ds_id; ///< Stage 4A: DirectStates DepthStencilStateId (0 = legacy Gcn::Regs fallback)
    u16 pad_ds;
};
static_assert(sizeof(DrawPacket) % 8u == 0u, "DrawPacket must remain 8-byte aligned");
struct PacketStage {
    static constexpr u32 kSharedUdFlat = 1u;
    static constexpr u32 kReusePrevStageUd = 2u;
    const Shader::Info* info;
    VAddr pgm_base;
    u32 ud_size;
    u32 flat_size;
    u32 num_ring;
    u32 pad;
};
constexpr u32 AlignPacket(u32 size) {
    return (size + 7) & ~7u;
}
u32 VerifyInterval() {
    static const u32 interval = [] {
        const char* env = std::getenv("BB_PIPE_VERIFY");
        return env ? static_cast<u32>(std::strtoul(env, nullptr, 10)) : 0u;
    }();
    return interval;
}
bool DrawDescEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_DRAW_DESC");
        return !(env && env[0] == '0');
    }();
    return enabled;
}
} // namespace

bool Rasterizer::DrawPipeWanted() {
    if (const char* uenv = std::getenv("BB_UNIFIED_PIPE"); uenv && uenv[0] == '1') {
        return false;
    }
    const char* env = std::getenv("BB_DRAW_PIPE");
    if (env && env[0]) {
        return env[0] == '1';
    }
    // Stage 6: With Stage A (`bb:GpuComm`), Stage B (`bb:DrawRec`), `bb:VkRecorder`, and
    // `bb:Resolve0` co-located inside the same L3 cache domain (`CCD1` on Multi-CCD Ryzen, P-cores
    // on Intel Hybrid, or single-CCD L3) on dedicated physical cores, the lock-free two-stage
    // draw pipeline runs PM4 decode + FastPSO in parallel with Vulkan resource binding & command
    // recording (`~10 ns` shared-L3 SPSC handoff, zero cross-CCD Infinity Fabric bounce).
    // Enable from 6 hardware threads upward so 6-core/6-thread CPUs (e.g. i5-8400, i5-9400F,
    // Ryzen 5 3500) do not collapse into single-threaded UnifiedPipe (where CPU 2 becomes a
    // ~9.6 ms serial bottleneck leaving CPU 1 and GPU 40-50% idle).
    return BbThreads::Available() >= 6;
}

bool Rasterizer::UnifiedPipeWanted() {
    if (DrawPipeWanted()) {
        return false;
    }
    if (const char* uenv = std::getenv("BB_UNIFIED_PIPE"); uenv && uenv[0]) {
        return uenv[0] != '0';
    }
    // Automatically upgrade 2-pipeline mode (BB_DRAW_PIPE=0 or < 8 threads / Steam Deck) to the
    // unified zero-serialization Native Vulkan path when `bb_native_stream` is active.
    return bb_native_stream::Enabled();
}

bool Rasterizer::UseDrawPipe() const {
    return draw_pipe && !host_markers_enabled && !BbToggle::Disabled(BbToggle::DrawPipeline);
}

bool Rasterizer::UseUnifiedPipe() const noexcept {
    return unified_pipe && !draw_pipe && !host_markers_enabled;
}

bool Rasterizer::OnStageA() const {
    return BbSections::command_thread ||
           std::this_thread::get_id() == liverpool->GetGpuCommandProcessorThread();
}

namespace {
/// Stage A: cycles waited per drain site (BB_FRAME_STATS), keyed by function name and line.
std::unordered_map<const char*, std::unordered_map<u32, u64>> drain_sites;
} // namespace

void Rasterizer::NoteStageACpuCopyBatch(const u32* raw_regions, u32 count) noexcept {
    if (raw_regions && count > 0u && count <= 32u) {
        const bool cpu2_opt = BbCpu2Opt::Enabled();
        VAddr last_vsm_page = ~VAddr{0};
        for (u32 i = 0; i < count; ++i) {
            DirectCopyRegion reg{};
            std::memcpy(&reg, raw_regions + i * 6u, sizeof(reg));
            if (reg.dst_va && reg.byte_size) {
                VideoCore::DirectBuffers::ClearCpuImmutableRange(reg.dst_va, reg.byte_size);
                if (VideoCore::DirectBuffers::OverlapsTransientCueHeap(reg.dst_va, reg.byte_size))
                    [[unlikely]] {
                    VideoCore::DirectBuffers::NoteTransientCueWrite(reg.dst_va, reg.byte_size);
                }
                const VAddr p0 = reg.dst_va >> 8;
                const VAddr p1 = (reg.dst_va + reg.byte_size - 1u) >> 8;
                if (cpu2_opt && p0 == p1 && p0 == last_vsm_page) {
                    ++BbCpu2Opt::g_counters.vsm_page_skips;
                } else {
                    VsmShadowMemo::NoteBufferWriteGlobal(reg.dst_va, reg.byte_size);
                    last_vsm_page = (p0 == p1) ? p0 : ~VAddr{0};
                }
            }
        }
    }
    if (!OnStageA()) {
        return;
    }
    if (light_tile_batcher) {
        light_tile_batcher->NoteStageACpuCopyBatch(raw_regions, count);
    }
    if (object_vel_culler) {
        const bool delegate_le2k =
            BbCpu2Opt::Enabled() && light_tile_batcher && light_tile_batcher->IsShadowAwake();
        object_vel_culler->NoteStageACpuCopyBatch(raw_regions, count, delegate_le2k);
    }
    if (vfx_ui_batcher) {
        vfx_ui_batcher->NoteStageACpuCopyBatch(raw_regions, count, liverpool->graphics_subm_seq);
    }
    NoteOccCullStageACpuCopyBatch(raw_regions, count);
}

void Rasterizer::InvalidateStageACpuShadow(VAddr addr, u64 size) noexcept {
    if (addr && size != 0u) {
        VideoCore::DirectBuffers::ClearCpuImmutableRange(addr, size);
        if (VideoCore::DirectBuffers::OverlapsTransientCueHeap(addr, size)) [[unlikely]] {
            VideoCore::DirectBuffers::NoteTransientCueWrite(addr, size);
        }
    }
    VsmShadowMemo::NoteBufferWriteGlobal(addr, size);
    if (!OnStageA()) {
        return;
    }
    if (light_tile_batcher) {
        light_tile_batcher->InvalidateCpuShadow(addr, size);
    }
    if (object_vel_culler) {
        object_vel_culler->InvalidateCpuShadow(addr, size);
    }
    if (vfx_ui_batcher) {
        vfx_ui_batcher->InvalidateCpuShadow(addr, size);
    }
    InvalidateOccCullStageACpuShadow(addr, size);
}

bool Rasterizer::HasPendingLightTiles() const noexcept {
    return light_tile_batcher && light_tile_batcher->HasPendingTiles();
}

void Rasterizer::FlushLightTileBatches() {
    if (light_tile_batcher && OnStageA() && light_tile_batcher->HasPendingTiles()) {
        light_tile_batcher->Flush(*this);
    }
}

bool Rasterizer::HasPendingVfxUiBatches() const noexcept {
    return vfx_ui_batcher && vfx_ui_batcher->HasPendingDraws();
}

void Rasterizer::FlushVfxUiBatches() {
    if (vfx_ui_batcher && OnStageA() && vfx_ui_batcher->HasPendingDraws()) {
        vfx_ui_batcher->Flush(*this);
    }
}

bool Rasterizer::HasPendingVsmShadowWork() const noexcept {
    return vsm_shadow_memo && vsm_shadow_memo->HasPendingWork();
}

void Rasterizer::FlushVsmShadowMemo(const char* reason) {
    if (vsm_shadow_memo && OnStageA() && vsm_shadow_memo->HasPendingWork()) {
        vsm_shadow_memo->FlushAll(*this, reason);
    }
}

bool Rasterizer::TryInterceptVsmClearColor(const DirectClearColorArgs& args) {
    if (!vsm_shadow_memo || !(UseDrawPipe() || UseUnifiedPipe()) || !OnStageA()) {
        return false;
    }
    if (HasPendingVfxUiBatches()) {
        FlushVfxUiBatches();
    }
    if (HasPendingLightTiles()) {
        FlushLightTileBatches();
    }
    return vsm_shadow_memo->TryInterceptClearColor(*this, args);
}

bool Rasterizer::TryInterceptVsmClearDepth(const DirectClearDepthStencilArgs& args) {
    // Skip CSM partial-quadrant clears (bits 16..19), dynamic CSM atlas masks (bits 20..23),
    // and zero-copy CSM dynamic redirect begin/end marker packets (bits 24..25).
    if ((args.stencil_and_flags & 0x03FF0000u) != 0u) {
        return false;
    }
    if (!vsm_shadow_memo || !(UseDrawPipe() || UseUnifiedPipe()) || !OnStageA()) {
        return false;
    }
    if (HasPendingVfxUiBatches()) {
        FlushVfxUiBatches();
    }
    if (HasPendingLightTiles()) {
        FlushLightTileBatches();
    }
    return vsm_shadow_memo->TryInterceptClearDepth(*this, args);
}

bool Rasterizer::TryInterceptVsmCopyTextureRegion(const DirectCopyTextureRegionArgs& args) {
    if (!vsm_shadow_memo || !(UseDrawPipe() || UseUnifiedPipe()) || !OnStageA()) {
        return false;
    }
    if (HasPendingVfxUiBatches()) {
        FlushVfxUiBatches();
    }
    if (HasPendingLightTiles()) {
        FlushLightTileBatches();
    }
    return vsm_shadow_memo->TryInterceptCopyTextureRegion(*this, args);
}

void Rasterizer::NotifyVsmBeforeCopyBatch(const u32* raw_regions, u32 count) {
    if (vsm_shadow_memo && OnStageA()) {
        vsm_shadow_memo->NotifyBeforeCopyBatch(*this, raw_regions, count);
    }
}

void Rasterizer::InvalidateVsmTargetRange(VAddr dst_va, u64 byte_size) {
    if (vsm_shadow_memo && OnStageA()) {
        vsm_shadow_memo->InvalidateTargetRangeOnStageA(*this, dst_va, byte_size);
    }
}

void Rasterizer::DrainDrawPipe(u32 reason, u32 line, const char* function) {
    if (!OnStageA()) {
        return;
    }
    if (!draw_pipe) {
        if (unified_pipe) {
            FlushVsmShadowMemo("drain_unified");
            FlushLightTileBatches();
            FlushVfxUiBatches();
            if (vsm_blur_batcher) {
                if (vsm_blur_batcher->HasDeferredCopy()) {
                    FlushDeferredVsmCopy();
                }
                if (vsm_blur_batcher->HasPendingCopyBacks()) {
                    FlushVsmBlurCopyBacks();
                }
            }
            native_stage_a_pass.valid = false;
            native_stage_a_pass.has_dyn = false;
            if (native_consumer) {
                native_consumer->InvalidatePass();
            }
            if (constant_ring) {
                constant_ring->FlushIfTickAdvanced();
            }
        }
        return;
    }
    FlushVsmShadowMemo("drain_pipe");
    FlushLightTileBatches();
    FlushVfxUiBatches();
    FlushStageAReadCoalescer();
    static const bool stats = std::getenv("BB_FRAME_STATS") != nullptr;
    if (!stats) {
        draw_pipe->Drain(reason);
        native_stage_a_pass.valid = false;
        native_stage_a_pass.has_dyn = false;
        if (native_consumer) {
            native_consumer->InvalidatePass();
        }
        return;
    }
    const u64 before = draw_pipe->drain_cycles;
    draw_pipe->Drain(reason);
    native_stage_a_pass.valid = false;
    native_stage_a_pass.has_dyn = false;
    if (native_consumer) {
        native_consumer->InvalidatePass();
    }
    if (const u64 waited = draw_pipe->drain_cycles - before) {
        drain_sites[function][line] += waited;
    }
}

bool Rasterizer::IsGpuSideThread() const {
    return OnStageA() || DrawPipe::OnStageB();
}

bool Rasterizer::IsGpuSideThreadId(u32 tid) const {
    // The userfaultfd thread handles the fault while the faulting thread waits: without locks
    // only if that thread owns the caches. The GPU command thread does not while the draw
    // recording thread may be running, so its faults take the locked path of guest threads.
    if (draw_pipe) {
        return tid == draw_pipe->StageBThreadId();
    }
    return tid == liverpool->GetGpuCommandProcessorThreadId();
}

void Rasterizer::NotePendingGpuWrite(VAddr address, u64 size, bool invalidate_stage_a_shadow) {
    if (!draw_pipe || !size) {
        return;
    }
    if (invalidate_stage_a_shadow) {
        InvalidateStageACpuShadow(address, size);
    }
    VideoCore::DirectBuffers::NoteTransientCueHeapGpuWrite(address, size);
    // Numbered by packet (a position, the packet's start, counted as reached once the packet
    // before it had run, while this one was not recorded yet), in hashed granules: a lookup per
    // constant binding instead of a scan of the writes (a list scan was ~5% of this thread).
    pending_write_table.Note(address, size, draw_pipe->NextPacket(), true,
                             draw_pipe->ConsumedPackets());
}

u64 Rasterizer::AdvanceGpuRetiredPacket() {
    u64 retired = gpu_retired_packet.load(std::memory_order_relaxed);
    if (!draw_pipe) {
        return retired;
    }
    const u64 stage_b_retired = draw_pipe->ConsumedPackets();
    const u64 known_tick = scheduler.GetWorkSemaphore()->KnownGpuTick();
    if (stage_b_retired <= retired || known_tick < gpu_retired_min_tick) {
        return retired;
    }
    auto is_gpu_done = [&](u64 p) -> bool {
        const auto& entry = (*packet_ticks)[p & 0xFFFF];
        return entry.packet.load(std::memory_order_acquire) == p &&
               entry.tick.load(std::memory_order_relaxed) <= known_tick;
    };
    if (stage_b_retired > 65500 && retired < stage_b_retired - 65500) {
        const u64 anchor = stage_b_retired - 65500;
        if (is_gpu_done(anchor)) {
            retired = anchor;
        }
    }
    if (is_gpu_done(stage_b_retired)) {
        retired = stage_b_retired;
    } else {
        for (u64 step : {u64{4096}, u64{512}, u64{64}, u64{8}, u64{1}}) {
            while (retired + step <= stage_b_retired && is_gpu_done(retired + step)) {
                retired += step;
            }
        }
        if (retired < stage_b_retired) {
            const u64 next_p = retired + 1;
            const auto& entry = (*packet_ticks)[next_p & 0xFFFF];
            if (entry.packet.load(std::memory_order_acquire) == next_p) {
                gpu_retired_min_tick =
                    std::max(known_tick + 1, entry.tick.load(std::memory_order_relaxed));
            }
        }
    }
    gpu_retired_packet.store(retired, std::memory_order_relaxed);
    return retired;
}

void Rasterizer::NoteStageACoalescedRead(VAddr address, u64 size, u64 packet, u8 mask) {
    const size_t slot = static_cast<size_t>(
        ((address >> 6) ^ (address >> 15) ^ (size * 0x9E3779B97F4A7C15ULL)) &
        (kStageACoalescerSlots - 1));
    auto& entry = stage_a_read_coalescer[slot];
    if (entry.mask == mask && entry.addr == address && entry.size == size) {
        if (packet > entry.packet) {
            entry.packet = packet;
        }
        return;
    }
    if (entry.mask != 0) {
        const bool single = draw_pipe->ResolverCount() == 0;
        const u64 stage_b_retired = draw_pipe->ConsumedPackets();
        if (entry.mask & kCoalesceResolve) {
            pending_resolve.Note(entry.addr, entry.size, entry.packet, true, stage_b_retired);
        }
        if (entry.mask & kCoalesceStageB) {
            pending_reads.Note(entry.addr, entry.size, entry.packet, single, stage_b_retired);
        }
        if (entry.mask & kCoalesceGpuInPl) {
            if (packet >= stage_a_last_gpu_retired_pkt + 64) {
                stage_a_cached_gpu_retired = AdvanceGpuRetiredPacket();
                stage_a_last_gpu_retired_pkt = packet;
            }
            pending_gpu_reads.Note(entry.addr, entry.size, entry.packet, single,
                                   stage_a_cached_gpu_retired);
        }
    }
    entry.addr = address;
    entry.size = size;
    entry.packet = packet;
    entry.mask = mask;
    stage_a_coalescer_dirty = true;
}

void Rasterizer::FlushStageAReadCoalescer() {
    if (!stage_a_coalescer_dirty || !draw_pipe) {
        return;
    }
    const bool single = draw_pipe->ResolverCount() == 0;
    const u64 stage_b_retired = draw_pipe->ConsumedPackets();
    static const bool guest_in_place = VideoCore::GuestInPlace();
    const u64 gpu_retired = guest_in_place ? AdvanceGpuRetiredPacket() : 0;
    stage_a_cached_gpu_retired = gpu_retired;
    stage_a_last_gpu_retired_pkt = draw_pipe->NextPacket();
    for (auto& entry : stage_a_read_coalescer) {
        const u8 m = entry.mask;
        if (m == 0) {
            continue;
        }
        if (m & kCoalesceResolve) {
            pending_resolve.Note(entry.addr, entry.size, entry.packet, true, stage_b_retired);
        }
        if (m & kCoalesceStageB) {
            pending_reads.Note(entry.addr, entry.size, entry.packet, single, stage_b_retired);
        }
        if (guest_in_place && (m & kCoalesceGpuInPl)) {
            pending_gpu_reads.Note(entry.addr, entry.size, entry.packet, single, gpu_retired);
        }
        entry.mask = 0;
    }
    stage_a_coalescer_dirty = false;
}

void Rasterizer::NotePendingRead(VAddr address, u64 size, bool gpu_in_place) {
    if (draw_pipe && size && OnStageA()) {
        if (FastNonCeRamSkip() && !buffer_cache.IsConstRamRange(address, size)) {
            return;
        }
        static const bool guest_in_place = VideoCore::GuestInPlace();
        const u8 mask = (gpu_in_place && guest_in_place)
                            ? u8(kCoalesceStageB | kCoalesceGpuInPl)
                            : kCoalesceStageB;
        NoteStageACoalescedRead(address, size, draw_pipe->NextPacket(), mask);
    }
}

void Rasterizer::NotePendingCopySrcBatch(const u32* raw_regions, u32 count) noexcept {
    if (!draw_pipe || !raw_regions || count == 0u || count > 32u || !OnStageA()) {
        return;
    }
    const bool skip_non_ce = FastNonCeRamSkip();
    if (skip_non_ce && !buffer_cache.HasAnyConstRam()) [[likely]] {
        return;
    }
    static const bool guest_in_place = VideoCore::GuestInPlace();
    const u8 mask = guest_in_place ? u8(kCoalesceStageB | kCoalesceGpuInPl) : kCoalesceStageB;
    const u64 pkt = draw_pipe->NextPacket();
    for (u32 i = 0; i < count; ++i) {
        DirectCopyRegion reg{};
        std::memcpy(&reg, raw_regions + i * 6u, sizeof(reg));
        if (reg.src_va && reg.byte_size) {
            if (skip_non_ce && !buffer_cache.IsConstRamRange(reg.src_va, reg.byte_size)) {
                continue;
            }
            NoteStageACoalescedRead(reg.src_va, reg.byte_size, pkt, mask);
        }
    }
}

namespace {
/// BB_CONSTRAM_PIPE=0: a DumpConstRam waits for all queued draws, not only for those reading its
/// bytes.
bool ConstRamPipe() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_CONSTRAM_PIPE");
        return !env || env[0] != '0';
    }();
    return enabled;
}
} // namespace

void Rasterizer::WaitForPendingReads(VAddr address, u64 size) {
    if (!draw_pipe || !OnStageA()) {
        return;
    }
    FlushVsmShadowMemo("wait_pending_reads");
    FlushLightTileBatches();
    FlushStageAReadCoalescer();
    // BB_EXP_CONSTRAM_FINISH=1 (experiment): every dump waits until the GPU has run all earlier work.
    // 2: stage B catches up and submits, no GPU wait; 3: waits for the GPU only (work submitted).
    static const int finish_all = [] {
        const char* env = std::getenv("BB_EXP_CONSTRAM_FINISH");
        return env ? std::atoi(env) : 0;
    }();
    if (finish_all == 1) {
        DrainDrawPipe(DrawPipe::ReasonConstRam);
        RunInOrder([](Rasterizer& self, const u8*) { self.Finish(); }, nullptr, 0,
                   BbToggle::PipelinedTasks, false);
        DrainDrawPipe(DrawPipe::ReasonConstRam);
        return;
    }
    if (finish_all == 2) {
        DrainDrawPipe(DrawPipe::ReasonConstRam);
        RunInOrder([](Rasterizer& self, const u8*) { self.scheduler.Flush(); }, nullptr, 0,
                   BbToggle::PipelinedTasks, false);
        DrainDrawPipe(DrawPipe::ReasonConstRam);
        return;
    }
    if (finish_all == 3) {
        auto* semaphore = scheduler.GetWorkSemaphore();
        semaphore->Refresh();
        const u64 submitted = semaphore->CurrentTick() - 1; // the last tick sent
        semaphore->Wait(submitted);
    }
    // Stage 2: the resolve workers copy (or note as read in place) the constants of the packets
    // reading these bytes before the dump replaces them.
    const u64 stage_b_retired = draw_pipe->ConsumedPackets();
    if (size != 0 && draw_pipe->ResolverCount() != 0) {
        if (const u64 resolving = pending_resolve.Newest(address, size, stage_b_retired + 1);
            resolving != 0) {
            draw_pipe->WaitResolved(resolving);
        }
    }
    const u64 active_untracked_sb =
        untracked_reads_packet > stage_b_retired ? untracked_reads_packet : 0;
    const u64 min_stage_b = std::max(untracked_reads_packet, stage_b_retired) + 1;
    const u64 packet =
        size == 0
            ? 0
            : std::max(active_untracked_sb,
                       pending_reads.Newest(address, size, min_stage_b));
    static const bool guest_in_place = VideoCore::GuestInPlace();
    const u64 gpu_packet = [&]() -> u64 {
        if (!guest_in_place || size == 0) {
            return 0;
        }
        const u64 gpu_retired = AdvanceGpuRetiredPacket();
        const u64 active_untracked_gpu =
            untracked_reads_packet > gpu_retired ? untracked_reads_packet : 0;
        const u64 min_gpu = std::max(untracked_reads_packet, gpu_retired) + 1;
        return std::max(active_untracked_gpu,
                        pending_gpu_reads.Newest(address, size, min_gpu));
    }();
    if (!ConstRamPipe() || !UseDrawPipe() || size == 0) {
        DrainDrawPipe(DrawPipe::ReasonConstRam);
    } else if (draw_pipe->ReachedPacket(packet)) {
        ++constram_waits_skipped;
    } else {
        draw_pipe->WaitForPacket(packet, DrawPipe::ReasonConstRam);
    }
    WaitForInPlaceReads(gpu_packet);
    if (InPlaceReads::Enabled() && size != 0) {
        auto* semaphore = scheduler.GetWorkSemaphore();
        semaphore->Refresh();
        InPlaceReads::CheckDump(address, size, [semaphore](u64 tick) { return semaphore->IsFree(tick); });
        // Images whose memory this dump writes (read by the GPU when it uploads them).
        {
            static std::atomic<u32> image_reports{0};
            texture_cache.ForEachImageInRegionLocked(address, size, [&](VideoCore::ImageId, VideoCore::Image& image) {
                if (image_reports.fetch_add(1) < 300) {
                    std::printf("In-place read check: frame %llu dump %#llx+%llu over image %#llx+%#llx %ux%u fmt %u flags %#x\n",
                                (unsigned long long)BbStats::frame_number.load(std::memory_order_relaxed),
                                (unsigned long long)address, (unsigned long long)size,
                                (unsigned long long)image.info.guest_address,
                                (unsigned long long)image.info.guest_size, image.info.size.width,
                                image.info.size.height, u32(image.info.pixel_format), u32(image.flags));
                }
            });
        }
        static std::atomic<u32> write_reports{0};
        const u64 write_packet = pending_write_table.Newest(address, size);
        if (buffer_cache.IsRegionGpuModified(address, size) && write_reports.fetch_add(1) < 400) {
            std::printf("In-place read check: frame %llu dump %#llx+%llu over a pending GPU write "
                        "(write packet %llu reached %d)\n",
                        (unsigned long long)BbStats::frame_number.load(std::memory_order_relaxed),
                        (unsigned long long)address, (unsigned long long)size,
                        (unsigned long long)write_packet, int(draw_pipe->ReachedPacket(write_packet)));
        }
    }
}

void Rasterizer::WaitForInPlaceReads(u64 packet) {
    // With the game's memory in place the draw reads these bytes when the GPU runs it, not when
    // the recording thread binds them (a copy then, with the old model): a dump while it is still
    // queued on the GPU gave it the next draw's data. Single frames showed another pass's quad:
    // the finished picture in the top-left quarter, black around it, or the scene shifted by half
    // the frame, bright around it (docs/Flicker_video_2026-10-17.ru.md). Rare: ~1 of 1000 dumps.
    // BB_CONSTRAM_GPU_WAIT=0: not waited.
    static const bool enabled = [] {
        const char* env = std::getenv("BB_CONSTRAM_GPU_WAIT");
        return VideoCore::GuestInPlace() && !(env && env[0] == '0');
    }();
    if (!enabled || packet == 0) {
        return;
    }
    const auto& entry = (*packet_ticks)[packet & 0xFFFF];
    if (entry.packet.load(std::memory_order_acquire) != packet) {
        return; // older than the table: long run
    }
    const u64 tick = entry.tick.load(std::memory_order_relaxed);
    auto* semaphore = scheduler.GetWorkSemaphore();
    if (semaphore->IsFree(tick)) {
        return;
    }
    semaphore->Refresh();
    if (semaphore->IsFree(tick)) {
        return;
    }
    // The recording thread submits the tick if it still records into it, then the GPU runs it.
    struct Data {
        u64 tick;
    };
    const Data data{tick};
    RunInOrder(
        [](Rasterizer& self, const u8* bytes) {
            Data d;
            std::memcpy(&d, bytes, sizeof(d));
            if (self.scheduler.CurrentTick() <= d.tick) {
                self.scheduler.Flush();
            }
        },
        &data, sizeof(data), BbToggle::PipelinedTasks, false);
    DrainDrawPipe(DrawPipe::ReasonConstRam);
    BbSections::PauseADecodeScope pause_decode;
    const u64 start = __rdtsc();
    semaphore->Wait(tick);
    ++constram_gpu_waits;
    constram_gpu_wait_cycles += __rdtsc() - start;
}

namespace {
struct CmdWriteTaskHeader {
    VAddr addr;
    u64 size;
};
} // namespace

void Rasterizer::NoteCommandWriteTask(Rasterizer& self, const u8* bytes) {
    CmdWriteTaskHeader write{};
    std::memcpy(&write, bytes, sizeof(write));
    self.NoteCommandWrite(write.addr, bytes + sizeof(write), write.size, true);
}

void Rasterizer::NoteCommandWriteInOrder(VAddr addr, const void* data, u64 size) {
    InvalidateStageACpuShadow(addr, size);
    const bool enabled = ConstRamPipe();
    if (VideoCore::WriteTracking() || !IsMapped(addr, size)) {
        return;
    }
    if (!enabled || !UseDrawPipe() || !OnStageA() || size > 1_MB) {
        NoteCommandWrite(addr, data, size, false);
        return;
    }
    // The caches belong to the recording thread while it has packets: it updates them in order
    // (later packets see the new bytes there; the memory already holds them for this thread).
    thread_local std::vector<u8> payload;
    payload.resize(sizeof(CmdWriteTaskHeader) + size);
    const CmdWriteTaskHeader header{addr, size};
    std::memcpy(payload.data(), &header, sizeof(header));
    std::memcpy(payload.data() + sizeof(header), data, size);
    RunInOrder(&Rasterizer::NoteCommandWriteTask, payload.data(), static_cast<u32>(payload.size()),
               BbToggle::PipelinedTasks, false);
}

bool Rasterizer::PendingWriteOverlaps(VAddr address, u64 size) {
    if (!draw_pipe || size == 0) {
        return false;
    }
    const u64 min_needed = draw_pipe->ConsumedPackets() + 1;
    const u64 packet = pending_write_table.Newest(address, size, min_needed);
    return packet >= min_needed && !draw_pipe->ReachedPacket(packet);
}

void Rasterizer::CollectRingBindings(const Shader::Info& stage, const PreparedDraw* prepared,
                           boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS>& out,
                           const Gcn::ComputeProgram* cs,
                           const BatchedLightStageOverride* st_ovr,
                           Gcn::Buffer* out_vsharps,
                           u64* out_motion_hashes,
                           u64* out_motion_hash_mask) {
    if (stage.buffers.empty()) {
        return;
    }
    BB_SECTION(ARing);
    const PreparedStage* prepared_stage = nullptr;
    if (prepared && !st_ovr && !BbToggle::Disabled(BbToggle::PreparedResources)) {
        for (u32 i = 0; i < prepared->num_stages; ++i) {
            const auto& candidate = prepared->stages[i];
            if (&candidate.program->info == &stage &&
                candidate.num_buffers == stage.buffers.size()) {
                prepared_stage = &candidate;
                break;
            }
        }
    }
    const u64 alignment = std::max<u64>(instance.StorageMinAlignment(),
                                        instance.UniformMinAlignment());
    static const bool precise_readbacks =
        EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise;
    VAddr cue_base = 0;
    VAddr cue_end = 0;
    VideoCore::DirectBuffers::GetTransientCueHeapBounds(cue_base, cue_end);
    const u64 cur_subm_seq = liverpool->graphics_subm_seq;
    const u64 cur_inv_gen = buffer_cache.TransientInvalidateGen();
    const u64 cue_subm_epoch =
        cur_subm_seq ^ (cur_inv_gen * 0xBF58476D1CE4E5B9ULL);
    const u64 max_memo_age = ConstantRing::GetMemoGuardBytes();

    const auto copy = [&](u32 index, const void* source, VAddr address, u64 size,
                          bool is_cue = false) {
        const bool want_mhash =
            out_motion_hashes != nullptr && out_motion_hash_mask != nullptr &&
            index < Shader::NUM_BUFFERS && index < 64u &&
            Motion::ClassifyBuffer(static_cast<u32>(size)) == Motion::BufferRole::SmallSkeleton;
        if (!source && !precise_readbacks && size >= 16 && size <= 4096) {
            struct RingMemo {
                VAddr addr = 0;
                u32 size = 0;
                u32 offset = 0;
                u64 hash = 0;
                u64 frame = ~0ull;
                u64 cue_epoch = 0;
                u64 cue_stamp = 0;
                u64 start_pos = 0;
                bool hash_valid = false;
            };
            static constexpr size_t kRingMemoSize = 4096;
            using RingMemoArray = std::array<RingMemo, kRingMemoSize>;
            thread_local std::unique_ptr<RingMemoArray> tls_ring_memo_ptr;
            if (!tls_ring_memo_ptr) [[unlikely]] {
                tls_ring_memo_ptr = std::make_unique<RingMemoArray>();
            }
            auto& tls_ring_memo = *tls_ring_memo_ptr;
            const size_t slot =
                ((address >> 5) ^ (size << 3) ^ (address >> 16)) & (kRingMemoSize - 1);
            auto& memo = tls_ring_memo[slot];
            const u64 cur_pos = constant_ring->Position();
            const u64 stamp =
                is_cue ? VideoCore::DirectBuffers::ComputeTransientCueStampFast(
                             address, size, cue_base, cue_end)
                       : 0ULL;
            if (stamp != 0ULL && memo.addr == address && memo.size == size &&
                memo.cue_epoch == cue_subm_epoch && memo.cue_stamp == stamp &&
                cur_pos >= memo.start_pos && (cur_pos - memo.start_pos) < max_memo_age) [[likely]] {
                if (want_mhash) {
                    out_motion_hashes[index] =
                        XXH3_64bits(reinterpret_cast<const void*>(address), size);
                    *out_motion_hash_mask |= (1ull << index);
                }
                out.push_back({index, static_cast<u32>(size), memo.offset, address, 0, 0});
                return true;
            }
            const u64 cur_frame = BbStats::frame_number.load(std::memory_order_relaxed);
            u64 h = 0;
            bool h_valid = false;
            if (stamp == 0ULL) {
                // Hash strictly from cached DDR5 guest RAM (`address`) — NEVER read back from
                // `constant_ring->Data(...)`, which is Write-Combined uncached PCIe ReBAR VRAM!
                h = XXH3_64bits(reinterpret_cast<const void*>(address), size);
                h_valid = true;
                if (memo.hash_valid && memo.frame == cur_frame && memo.addr == address &&
                    memo.size == size && memo.hash == h && cur_pos >= memo.start_pos &&
                    (cur_pos - memo.start_pos) < max_memo_age) {
                    memo.cue_epoch = cue_subm_epoch;
                    memo.cue_stamp = stamp;
                    if (want_mhash) {
                        out_motion_hashes[index] = h;
                        *out_motion_hash_mask |= (1ull << index);
                    }
                    out.push_back({index, static_cast<u32>(size), memo.offset, address, 0, 0});
                    return true;
                }
            }
            const auto offset = constant_ring->Allocate(size, alignment);
            if (!offset) {
                return false;
            }
            u8* dst = constant_ring->Data(*offset);
            std::memcpy(dst, reinterpret_cast<const void*>(address), size);
            constant_ring->Flush(*offset, size);
            if (want_mhash) {
                out_motion_hashes[index] =
                    h_valid ? h : XXH3_64bits(reinterpret_cast<const void*>(address), size);
                *out_motion_hash_mask |= (1ull << index);
            }
            memo.addr = address;
            memo.size = static_cast<u32>(size);
            memo.offset = static_cast<u32>(*offset);
            memo.hash = h;
            memo.frame = cur_frame;
            memo.cue_epoch = cue_subm_epoch;
            memo.cue_stamp = stamp;
            memo.start_pos = constant_ring->Position() - size;
            memo.hash_valid = h_valid;
            out.push_back({index, static_cast<u32>(size), *offset, address, 0, 0});
            return true;
        }
        const auto offset = constant_ring->Allocate(size, alignment);
        if (!offset) {
            return false;
        }
        u8* dst = constant_ring->Data(*offset);
        if (source) {
            std::memcpy(dst, source, size);
            if (want_mhash) {
                out_motion_hashes[index] = XXH3_64bits(source, size);
                *out_motion_hash_mask |= (1ull << index);
            }
        } else if (!precise_readbacks) {
            // `size` was already clamped to the mapped region by ClampRangeSize.
            std::memcpy(dst, reinterpret_cast<const void*>(address), size);
            if (want_mhash) {
                out_motion_hashes[index] =
                    XXH3_64bits(reinterpret_cast<const void*>(address), size);
                *out_motion_hash_mask |= (1ull << index);
            }
        } else if (want_mhash && size <= 640u) {
            alignas(16) u8 sparse_tmp[640];
            memory->CopySparseMemory(address, sparse_tmp, size);
            std::memcpy(dst, sparse_tmp, size);
            out_motion_hashes[index] = XXH3_64bits(sparse_tmp, size);
            *out_motion_hash_mask |= (1ull << index);
        } else {
            memory->CopySparseMemory(address, dst, size);
        }
        constant_ring->Flush(*offset, size);
        out.push_back({index, static_cast<u32>(size), *offset, address, 0, 0});
        return true;
    };
    // Stage 2: the checks and copies of small read-only buffers go to the resolve workers; a
    // constant RAM dump over them waits for those first (pending_resolve).
    const bool resolvers = draw_pipe && draw_pipe->ResolverCount() != 0;
    // Compute stages may run as HLE copy shaders, which read their buffers on the recording
    // thread whether or not they were copied here.
    const bool hle_candidate = stage.sw_stage == Shader::SwStage::Compute;
    // BB_CONSTANTS_IN_PLACE: nothing is copied here; the recording thread binds the game's memory
    // (or copies what is not in place, a read noted below).
    const bool constants_in_place = VideoCore::ConstantsInPlace();
    const bool stage_a_bypass =
        StageARingBypass() && !BbCeStats::Enabled() && !VideoCore::BufferCache::LayerPagedActive();
    static const bool no_stream_constram_flag = std::getenv("BB_EXP_NO_STREAM") != nullptr;
    static const bool any_cb_traced =
        std::getenv("BB_TRACE_CB") != nullptr || std::getenv("BB_TRACE_CB_LIST") != nullptr;
    const bool v7_fast_const = stage_a_bypass && StageAFastConst() && !precise_readbacks &&
                               !no_stream_constram_flag && !VideoCore::BufferCache::LayerActive() &&
                               !any_cb_traced;
    const bool is_copy_shader = (stage.pgm_hash == Game::BufferCopyShader());
    static const bool n1_native_buf =
        gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN1_NativeBuffers);
    const std::span<const u32> active_flat =
        st_ovr ? st_ovr->flattened_ud_buf : std::span<const u32>{stage.flattened_ud_buf};
    const u32* const stage_flat = active_flat.data();
    const VAddr stage_pgm_base = st_ovr ? st_ovr->pgm_base : stage.ProgramBase();
    const bool cue_gpu_modified = VideoCore::DirectBuffers::IsCueHeapEverGpuModified();
    const bool has_const_ram = buffer_cache.HasAnyConstRam();
    const bool cue_has_const_ram =
        has_const_ram && cue_end > cue_base &&
        buffer_cache.IsConstRamRange(cue_base, cue_end - cue_base);
    for (u32 index = 0; index < stage.buffers.size(); ++index) {
        const auto& desc = stage.buffers[index];
        if (desc.IsSpecial()) {
            if (desc.buffer_type == Shader::BufferType::Flatbuf &&
                !active_flat.empty()) {
                const u64 flat_bytes = active_flat.size() * sizeof(u32);
                if (resolvers) {
                    out.push_back({index, static_cast<u32>(flat_bytes), RingPending, 0, 0, 0});
                } else {
                    copy(index, active_flat.data(), 0, flat_bytes);
                }
            }
            continue;
        }
        const Gcn::Buffer vsharp = prepared_stage
                                       ? prepared_stage->buffer_sharps[index]
                                       : desc.GetSharpDirect(stage_flat, stage_pgm_base);
        if (out_vsharps) {
            out_vsharps[index] = vsharp;
        }
        const VAddr address = vsharp.base_address;
        if (address == 0) {
            continue;
        }
        const u64 unclamped_size = vsharp.GetSize();
        if (unclamped_size == 0) {
            continue;
        }
        // Fast path for transient `cueHeap` constant/storage buffers: `cueHeap` is never in
        // `NativeOwnedBitmap` or `ExactBufferTable`, so check `cueHeap` bounds first before
        // probing native buffer tables or bitmaps.
        if (!desc.is_written && stage_a_bypass && !constants_in_place && v7_fast_const &&
            !is_copy_shader && !cue_gpu_modified && !cue_has_const_ram &&
            address >= cue_base && address < cue_end) {
            const u64 cue_size =
                (unclamped_size > VideoCore::BufferCache::STREAM_THRESHOLD)
                    ? VideoCore::DirectBuffers::ClampTransientCueReadSize(address, unclamped_size)
                    : std::min<u64>(unclamped_size, cue_end - address);
            if (cue_size > 0 && cue_size <= VideoCore::BufferCache::STREAM_THRESHOLD) {
                if (resolvers) {
                    out.push_back({index, static_cast<u32>(cue_size), RingPending, address, 0,
                                   u32(hle_candidate)});
                    continue;
                }
                if (copy(index, nullptr, address, cue_size, /*is_cue=*/true)) {
                    if (hle_candidate) {
                        NotePendingRead(address, cue_size, true);
                    }
                    continue;
                }
            }
            continue;
        }
        // N1.2 / N1.2c / N3.1: Native-owned GXGnmBuffers (DEFAULT / IMMUTABLE / DYNAMIC) live in
        // dedicated VMA DEVICE_LOCAL VkBuffers (or renamed stream_buffer slices) and their guest
        // RAM at `address` is never CPU-updated after CreateAndInitialize. Short-circuit via the
        // lossless 4-byte NativeOwnedBitmap BEFORE probing the 4 MiB Murmur3 ExactBufferTable
        // (`ClampNativeGpuReadSize`), eliminating ~50,000 L2/L3 cache misses per frame.
        if (!desc.is_written && n1_native_buf &&
            VideoCore::DirectBuffers::IsNativeOwnedAddress(address)) {
            continue;
        }
        const u64 raw_size =
            (!desc.is_written && n1_native_buf &&
             unclamped_size > VideoCore::BufferCache::STREAM_THRESHOLD)
                ? VideoCore::DirectBuffers::ClampNativeGpuReadSize(address, unclamped_size)
                : unclamped_size;
        if (raw_size == 0) {
            continue;
        }
        if (!desc.is_written && n1_native_buf &&
            VideoCore::DirectBuffers::OverlapsNativeOwnedRange(address, raw_size)) {
            continue;
        }
        if (!desc.is_written && stage_a_bypass) {
            if (raw_size <= VideoCore::BufferCache::STREAM_THRESHOLD) {
                if (constants_in_place) {
                    if (!buffer_cache.IsConstRamRange(address, raw_size)) {
                        continue;
                    }
                } else if (v7_fast_const && !is_copy_shader &&
                           !buffer_cache.IsConstRamRange(address, raw_size)) {
                    if (VideoCore::DirectBuffers::IsTransientCueHeap(address, raw_size) &&
                        !VideoCore::DirectBuffers::IsCueHeapEverGpuModified()) {
                        if (resolvers) {
                            out.push_back({index, static_cast<u32>(raw_size), RingPending, address,
                                           0, u32(hle_candidate)});
                            continue;
                        }
                        if (copy(index, nullptr, address, raw_size, /*is_cue=*/true)) {
                            if (hle_candidate) {
                                NotePendingRead(address, raw_size, true);
                            }
                            continue;
                        }
                    } else {
                        uintptr_t mapped_end = 0;
                        if (BbLookupMappedEnd(address, mapped_end) &&
                            raw_size <= (mapped_end - address)) {
                            if (resolvers) {
                                out.push_back({index, static_cast<u32>(raw_size), RingPending,
                                               address, 0, u32(hle_candidate)});
                                continue;
                            }
                            if (!buffer_cache.IsRegionGpuModified(address, raw_size) &&
                                !PendingWriteOverlaps(address, raw_size) &&
                                copy(index, nullptr, address, raw_size)) {
                                if (hle_candidate) {
                                    NotePendingRead(address, raw_size, true);
                                }
                                continue;
                            }
                            NotePendingRead(address, raw_size, true);
                            continue;
                        }
                    }
                } else if (resolvers &&
                           VideoCore::DirectBuffers::IsTransientCueHeap(address, raw_size) &&
                           !buffer_cache.IsConstRamRange(address, raw_size)) {
                    out.push_back({index, static_cast<u32>(raw_size), RingPending, address, 0,
                                   u32(hle_candidate)});
                    continue;
                }
            } else {
                const u64 ce_check_len = std::min<u64>(raw_size, 16_MB);
                if (!buffer_cache.IsConstRamRange(address, ce_check_len)) {
                    if (VideoCore::DirectBuffers::IsTransientCueHeap(
                            address, VideoCore::BufferCache::STREAM_THRESHOLD + 1)) {
                        continue;
                    }
                    uintptr_t mapped_end = 0;
                    if (v7_fast_const && BbLookupMappedEnd(address, mapped_end)) {
                        if (std::min<u64>(raw_size, mapped_end - address) >
                            VideoCore::BufferCache::STREAM_THRESHOLD) {
                            continue;
                        }
                    } else if (memory->ClampRangeSize(
                                   address, VideoCore::BufferCache::STREAM_THRESHOLD + 1) >
                               VideoCore::BufferCache::STREAM_THRESHOLD) {
                        continue;
                    }
                }
            }
        }
        if (!desc.is_written && constants_in_place && FastNonCeRamSkip() &&
            !BbCeStats::Enabled() && !buffer_cache.IsConstRamRange(address, raw_size)) {
            continue;
        }
        const u64 size = memory->ClampRangeSize(address, raw_size);
        if (desc.is_written) {
            // The game's copy shader: what its control list names, not the tens of MiB bound (they
            // kept every constant around them from the ring: bound in place, a later constant RAM
            // dump changed them before the GPU read them, single frames drew another draw's quad).
            thread_local std::vector<std::pair<unsigned long long, unsigned long long>> dests;
            dests.clear();
            if (cs && CopyDestinationsPrecise() &&
                CopyShaderDestinations(stage, cs->dim_x, CopyDestinationGap(), dests)) {
                for (const auto& [dest, dest_size] : dests) {
                    NotePendingGpuWrite(dest, dest_size);
                }
            } else {
                NotePendingGpuWrite(address, size);
            }
            continue;
        }
        if (Shader::IsPagedBuffer(VideoCore::BufferCache::LayerPagedActive(), vsharp,
                                  stage.pgm_hash, Game::BufferCopyShader())) {
            if (size <= 16_MB) {
                NotePendingRead(address, size);
            }
            continue;
        }
        if (BbCeStats::Enabled()) {
            BbCeStats::Check(size <= VideoCore::BufferCache::STREAM_THRESHOLD
                                 ? BbCeStats::RingConstants
                                 : BbCeStats::LargeBuffer,
                             address, size);
        }
        // The stream path of BufferCache::ObtainBuffer, taken here: small, read-only, not
        // written by the GPU (now or by work still queued for the recording thread). What is not
        // copied is read on the recording thread: a CPU write over these bytes on this thread
        // waits for the packet (WaitForPendingReads).
        static const bool no_stream_constram = std::getenv("BB_EXP_NO_STREAM") != nullptr;
        const bool constram_sync = !no_stream_constram && !desc.is_formatted && size != 0 &&
                                   size <= VideoCore::BufferCache::CONSTRAM_STREAM_THRESHOLD &&
                                   !constants_in_place &&
                                   buffer_cache.IsConstRamRange(address, size) &&
                                   !buffer_cache.IsRegionGpuModified(address, size) &&
                                   !PendingWriteOverlaps(address, size);
        if (!constram_sync && resolvers && size != 0 &&
            size <= VideoCore::BufferCache::STREAM_THRESHOLD && !constants_in_place) {
            out.push_back({index, static_cast<u32>(size), RingPending, address, 0,
                           u32(hle_candidate)});
            if (!FastNonCeRamSkip() || buffer_cache.IsConstRamRange(address, size)) {
                NoteStageACoalescedRead(address, size, draw_pipe->NextPacket(), kCoalesceResolve);
            }
            continue;
        }
        const bool copyable = constram_sync ||
                              (size != 0 && size <= VideoCore::BufferCache::STREAM_THRESHOLD &&
                               !constants_in_place &&
                               !buffer_cache.IsRegionGpuModified(address, size) &&
                               !PendingWriteOverlaps(address, size) &&
                               !VideoCore::BufferCache::LayerMirrored(address, size));
        bool copied = false;
        if (!copyable || !(copied = copy(index, nullptr, address, size)) || hle_candidate) {
            NotePendingRead(address, size, !constram_sync);
        }
        // BB_TRACE_CB=hash (diagnostics): how that shader's constant buffers were bound.
        static const u64 traced_cb = [] {
            const char* env = std::getenv("BB_TRACE_CB");
            return env ? (std::strcmp(env, "all") == 0 ? ~0ull : std::strtoull(env, nullptr, 16)) : 0ull;
        }();
        if (traced_cb == ~0ull && !copied && size <= VideoCore::BufferCache::STREAM_THRESHOLD) {
            static std::mutex trace_mutex;
            static std::map<std::pair<u64, u32>, u64> in_place;
            static u64 last_frame = 0;
            std::scoped_lock lock{trace_mutex};
            const u32 why = buffer_cache.IsRegionGpuModified(address, size) ? 1
                            : PendingWriteOverlaps(address, size)          ? 2
                            : VideoCore::BufferCache::LayerMirrored(address, size) ? 3
                                                                             : 4;
            ++in_place[{stage.pgm_hash, why}];
            const u64 frame = BbStats::frame_number.load(std::memory_order_relaxed);
            if (frame >= last_frame + 600) {
                last_frame = frame;
                std::printf("Trace cb: frame %llu small constants in place (hash why count):", (unsigned long long)frame);
                for (const auto& [key, count] : in_place) {
                    std::printf(" %llx/%u/%llu", (unsigned long long)key.first, key.second, (unsigned long long)count);
                }
                std::printf("\n");
                in_place.clear();
            }
        }
        // BB_TRACE_CB_LIST=hash,hash (diagnostics): their constants against the same draw's last frame.
        static const std::vector<u64> traced_list = [] {
            std::vector<u64> hashes;
            if (const char* env = std::getenv("BB_TRACE_CB_LIST")) {
                for (const char* at = env; *at;) {
                    char* end = nullptr;
                    hashes.push_back(std::strtoull(at, &end, 16));
                    at = *end ? end + 1 : end;
                }
            }
            return hashes;
        }();
        const bool listed = std::ranges::find(traced_list, stage.pgm_hash) != traced_list.end();
        if ((traced_cb && stage.pgm_hash == traced_cb) || listed) {
            static std::map<std::tuple<u64, u32, u32>, std::vector<u32>> history;
            static std::map<std::pair<u64, u32>, u32> nth;
            static u64 nth_frame = 0;
            const u64 gpu_frame = BbStats::gpu_frames.load(std::memory_order_relaxed);
            if (gpu_frame != nth_frame) {
                nth_frame = gpu_frame;
                nth.clear();
            }
            const u32 ordinal = nth[{stage.pgm_hash, index}]++;
            auto& previous = history[{stage.pgm_hash, index, ordinal}];
            std::vector<u32> now(size / 4);
            std::memcpy(now.data(), reinterpret_cast<const void*>(address), now.size() * 4);
            std::string changes;
            u32 changed = 0;
            for (size_t i = 0; i < now.size() && i < previous.size(); ++i) {
                if (now[i] != previous[i] && changed++ < 24) {
                    changes += fmt::format(" [{}] {:x}({:g})->{:x}({:g})", i, previous[i], std::bit_cast<float>(previous[i]), now[i], std::bit_cast<float>(now[i]));
                }
            }
            std::printf("Trace cb values: gpu frame %llu %llx#%u slot %u %#llx %s changed %u:%s\n",
                        (unsigned long long)gpu_frame, (unsigned long long)stage.pgm_hash, ordinal,
                        index, (unsigned long long)address, copied ? "copied" : "in place", changed, changes.c_str());
            previous = std::move(now);
            std::printf("Trace cb: frame %llu %016llx slot %u %#llx+%llu %s gpu-mod %d pending-write %d "
                        "mirrored %d packet %llu\n",
                        (unsigned long long)BbStats::frame_number.load(std::memory_order_relaxed),
                        (unsigned long long)stage.pgm_hash, index, (unsigned long long)address,
                        (unsigned long long)size, copied ? "copied" : "IN PLACE",
                        int(buffer_cache.IsRegionGpuModified(address, size)),
                        int(PendingWriteOverlaps(address, size)),
                        int(VideoCore::BufferCache::LayerMirrored(address, size)),
                        (unsigned long long)(draw_pipe ? draw_pipe->NextPacket() : 0));
        }
        // BB_RING_REASONS=1 (diagnostics): why small read-only bindings were not copied, per 5 s.
        static const bool reasons = std::getenv("BB_RING_REASONS") != nullptr;
        if (reasons && !copyable && size != 0 && size <= VideoCore::BufferCache::STREAM_THRESHOLD) {
            static std::array<std::atomic<u64>, 5> counts{};
            static u32 samples = 0;
            static std::atomic<u64> total{0};
            static auto last = std::chrono::steady_clock::now();
            ++counts[constants_in_place                          ? 0
                     : buffer_cache.IsRegionGpuModified(address, size) ? (samples++ < 300 && std::printf("Ring GPU-modified sample %#llx+%llu\n", (unsigned long long)address, (unsigned long long)size), 1)
                     : PendingWriteOverlaps(address, size)         ? 2
                     : VideoCore::BufferCache::LayerMirrored(address, size) ? 3 : 4];
            ++total;
            if (std::chrono::steady_clock::now() - last > std::chrono::seconds(5)) {
                last = std::chrono::steady_clock::now();
                std::printf("Ring reasons (5 s): in place %llu, GPU-modified %llu, pending GPU write %llu, "
                            "mirrored %llu, other %llu\n",
                            (unsigned long long)counts[0].exchange(0), (unsigned long long)counts[1].exchange(0),
                            (unsigned long long)counts[2].exchange(0), (unsigned long long)counts[3].exchange(0),
                            (unsigned long long)counts[4].exchange(0));
            }
        }
    }
}

void Rasterizer::ExecuteUnifiedDraw(const Pipeline* pipeline, const PreparedDraw* used_prepared,
                                    bool is_indexed, u32 index_offset,
                                    const Gcn::ComputeProgram* cs, const IndirectDraw* indirect,
                                    const BatchedLightDrawOverride* batch_override, u16 occ_handoff,
                                    u8 gbuf_bucket) {
    BbSections::PauseACullScope pause_cull;
    if (!batch_override) {
        if (HasPendingVsmShadowWork()) {
            FlushVsmShadowMemo("exec_unified_draw");
        }
        if (HasPendingLightTiles()) {
            FlushLightTileBatches();
        }
        if (HasPendingVfxUiBatches()) {
            FlushVfxUiBatches();
        }
    }
    if (constant_ring) {
        constant_ring->FlushIfTickAdvanced();
    }
    if (!cs && !indirect && pipeline != nullptr && native_consumer != nullptr) [[likely]] {
        const auto* gpipe = static_cast<const GraphicsPipeline*>(pipeline);
        if (native_consumer->ExecuteDirectDraw(*this, gpipe, used_prepared, is_indexed,
                                               index_offset, batch_override, occ_handoff))
            [[likely]] {
            if (constant_ring) {
                constant_ring->Stamp(constant_ring->Position());
            }
            return;
        }
    }

    // Seamless same-thread fallback (~0.5% DisplayPass / SpecialPs / DrawIndirect / Compute /
    // Clear / FilterDraw) — zero `DrainDrawPipe()`, zero `DrawPipe` packet copy.
    if (pipeline == nullptr) {
        FrameCapture::Poll();
        scheduler.PopPendingOperations();
        FilterDraw();
    } else if (cs != nullptr) {
        const auto* cpipe = static_cast<const ComputePipeline*>(pipeline);
        if (indirect != nullptr) {
            DispatchIndirectRecord(cpipe, indirect->args, indirect->stride);
        } else {
            DispatchRecord(cpipe);
        }
    } else if (indirect != nullptr) {
        DrawIndirectRecord(static_cast<const GraphicsPipeline*>(pipeline), is_indexed, *indirect);
    } else {
        const auto* gpipe = static_cast<const GraphicsPipeline*>(pipeline);
        std::array<boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS>,
                   Shader::Info::MaxUdSnapshots>
            ovr_rings{};
        if (batch_override != nullptr) {
            u32 s_idx = 0u;
            for (const auto* stage : gpipe->GetStages()) {
                if (!stage || s_idx >= Shader::Info::MaxUdSnapshots) {
                    continue;
                }
                const auto* st_ovr = (s_idx < batch_override->stages.size())
                                         ? &batch_override->stages[s_idx]
                                         : nullptr;
                if (st_ovr) {
                    Shader::Info::ud_snapshots[s_idx] = {
                        stage,
                        st_ovr->user_data.data(),
                        static_cast<u32>(st_ovr->user_data.size()),
                        st_ovr->flattened_ud_buf.data(),
                        static_cast<u32>(st_ovr->flattened_ud_buf.size()),
                        st_ovr->pgm_base,
                    };
                    if (!st_ovr->collect_ring_bindings) {
                        ring_stages[s_idx] = {stage, st_ovr->ring_bindings.data(),
                                              static_cast<u32>(st_ovr->ring_bindings.size())};
                    } else if (constant_ring && !BbToggle::Disabled(BbToggle::ConstantRing)) {
                        CollectRingBindings(*stage, used_prepared, ovr_rings[s_idx], nullptr,
                                            st_ovr);
                        ring_stages[s_idx] = {stage, ovr_rings[s_idx].data(),
                                              static_cast<u32>(ovr_rings[s_idx].size())};
                    } else {
                        ring_stages[s_idx] = {stage, nullptr, 0u};
                    }
                } else {
                    const auto ud = stage->UserData();
                    Shader::Info::ud_snapshots[s_idx] = {
                        stage,
                        ud.data(),
                        static_cast<u32>(ud.size()),
                        stage->flattened_ud_buf.data(),
                        static_cast<u32>(stage->flattened_ud_buf.size()),
                        stage->pgm_base,
                    };
                    ring_stages[s_idx] = {stage, nullptr, 0u};
                }
                ++s_idx;
            }
            Shader::Info::num_ud_snapshots = s_idx;
            num_ring_stages = s_idx;
            packet_vsharps = batch_override->vsharps;
        } else {
            const auto* fast_vs = pipeline_cache.PeekFastVsharps(gpipe);
            packet_vsharps = fast_vs ? std::span<const Gcn::Buffer>{fast_vs->data(), fast_vs->size()}
                                     : std::span<const Gcn::Buffer>{};
        }
        DrawRecord(gpipe, used_prepared, is_indexed, index_offset, occ_handoff, gbuf_bucket);
        Shader::Info::num_ud_snapshots = 0u;
        num_ring_stages = 0u;
        packet_vsharps = {};
    }
    native_stage_a_pass.valid = false;
    native_stage_a_pass.has_dyn = false;
    if (native_consumer) {
        native_consumer->OnLegacyDraw(pipeline != nullptr && cs == nullptr && indirect == nullptr);
    }
    if (constant_ring) {
        constant_ring->Stamp(constant_ring->Position());
    }
}

void Rasterizer::PostDraw(const Pipeline* pipeline, const PreparedDraw* used_prepared,
                          bool is_indexed, u32 index_offset, const Gcn::ComputeProgram* cs,
                          const IndirectDraw* indirect,
                          const BatchedLightDrawOverride* batch_override, u16 occ_handoff,
                          u8 gbuf_bucket) {
    if (!draw_pipe && unified_pipe) {
        ExecuteUnifiedDraw(pipeline, used_prepared, is_indexed, index_offset, cs, indirect,
                           batch_override, occ_handoff, gbuf_bucket);
        return;
    }
    if (!batch_override) {
        if (HasPendingVsmShadowWork()) {
            FlushVsmShadowMemo("post_draw");
        }
        if (HasPendingLightTiles()) {
            FlushLightTileBatches();
        }
        if (HasPendingVfxUiBatches()) {
            FlushVfxUiBatches();
        }
    }
    BB_SECTION(APostDraw);
    auto& dirty = liverpool->pipe_dirty;
    if (!pipe_synced) {
        // Stage B has not run yet: its register and RT metadata copies start as this one.
        pipe_regs = liverpool->regs;
        pipe_cb_extent = liverpool->last_cb_extent;
        pipe_db_extent = liverpool->last_db_extent;
        pipe_cb_uid = liverpool->last_cb_uid;
        pipe_db_uid = liverpool->last_db_uid;
        for (auto& memo : stage_a_ud_memo) {
            memo.info = nullptr;
        }
        stage_a_last_num_vsharps = ~0u;
        stage_a_last_vsharps_gen = 0u;
        stage_a_rt_meta_valid = false;
        native_stage_a_pass.valid = false;
        native_stage_a_pass.has_dyn = false;
        dirty.rs_chunks_deferred = false;
        dirty.ds_chunks_deferred = false;
        dirty.Clear();
        pipe_synced = true;
    }
    const u32 interval = VerifyInterval();
    const bool verify = interval && (draw_pipe->packets % interval) == 0;
    const bool compact_desc = DrawDescEnabled() && interval == 0u;
    const bool use_direct_state_ids = !batch_override && !cs && !dirty.reset;
    const u16 pkt_rs_id = use_direct_state_ids ? liverpool->direct_state.rs_id : 0u;
    const u16 pkt_bs_id = use_direct_state_ids ? liverpool->direct_state.bs_id : 0u;
    const u16 pkt_ds_id = use_direct_state_ids ? liverpool->direct_state.ds_id : 0u;

    // Stage 5 / Steps P1+P2 (99.5%+ NativeStream): Emit compact `PacketKind::NativeDraw`
    // (`bb_native_stream`) directly for ALL 3D draws, pass transitions (`CmdOp::BeginRenderPass`),
    // `LightTileBatcher`/`VfxUiBatcher` flushes (`batch_override`), and Scaleform UI Raw PM4
    // (via lock-free `DirectStates::Intern*Desc` + on-demand T#/S# interning) — leaving only the
    // ~0.3% PC-port HLE intercept shaders and rare `DrawIndirect` on the legacy `DrawPacket` bridge!
    if (bb_native_stream::Enabled() && !cs) [[likely]] {
        const bool log_rej = BbCp::Diagnostics::DcbStatsEnabled() && native_consumer != nullptr;
        auto note_rej = [&](NativeStageAReject reason) noexcept {
            if (log_rej) [[unlikely]] {
                native_consumer->NoteStageAReject(reason);
            }
        };
        if (verify || indirect || pipeline == nullptr || FrameCapture::Active() ||
            Breadcrumbs::Enabled() || DynCheck::Enabled() || BbCeStats::Enabled() ||
            (occlusion && occlusion->Events() != 0) ||
            (batch_override != nullptr &&
             !bb_native_stream::SubEnabled(bb_native_stream::kNsBit_BatchOverride))) {
            note_rej(NativeStageAReject::PreGate);
        } else {
            const auto* gpipe = static_cast<const GraphicsPipeline*>(pipeline);
            const u16 pso_id = gpipe->GetNativePsoId();
            const auto& regs = liverpool->regs;
            const auto& gkey = gpipe->GetGraphicsKey();
            const auto& ns = gpipe->GetNativeStreamMeta();
            const u64 ps_hash = ns.ps_hash;
            (void)ps_hash;
            const bool allow_raw_intern =
                bb_native_stream::SubEnabled(bb_native_stream::kNsBit_RawPm4Intern);
            u16 n_rs_id = pkt_rs_id;
            u16 n_bs_id = pkt_bs_id;
            u16 n_ds_id = pkt_ds_id;
            if ((n_rs_id == 0u || n_bs_id == 0u || n_ds_id == 0u) && allow_raw_intern)
                [[unlikely]] {
                InternStateIdsFromRegs(regs, n_rs_id, n_bs_id, n_ds_id);
            }
            const auto cur_cmode = regs.color_control.mode;
            bool pass_ok = true;
            if (pso_id == 0u || n_rs_id == 0u || n_bs_id == 0u || n_ds_id == 0u) {
                note_rej(NativeStageAReject::PreGate);
                pass_ok = false;
            } else if ((ns.flags & GraphicsPipeline::NativeStreamMeta::kSpecialPs) != 0u) {
                note_rej(NativeStageAReject::SpecialPs);
                pass_ok = false;
            } else if ((ns.flags & GraphicsPipeline::NativeStreamMeta::kEligible) == 0u)
                [[unlikely]] {
                note_rej(static_cast<NativeStageAReject>(ns.reject_reason));
                pass_ok = false;
            } else if (!allow_raw_intern &&
                       (ns.flags & GraphicsPipeline::NativeStreamMeta::kRawSmpOk) == 0u) {
                note_rej(NativeStageAReject::SmpTag);
                pass_ok = false;
            } else if ((!regs.IsClipDisabled() && regs.viewports[0].xscale == 0.0f) ||
                       regs.viewports[1].xscale != 0.0f ||
                       regs.clipper_control.user_clip_plane_enable != 0u) {
                note_rej(NativeStageAReject::ViewportClip);
                pass_ok = false;
            } else if (cur_cmode != Gcn::ColorControl::OperationMode::Normal &&
                       cur_cmode != Gcn::ColorControl::OperationMode::Disable) {
                note_rej(NativeStageAReject::PassChange);
                pass_ok = false;
            }

            if (pass_ok) [[likely]] {
                const bool cpu2_opt = BbCpu2Opt::Enabled();
                const bool is_clear_draw =
                    regs.depth_render_control.depth_clear_enable ||
                    regs.depth_render_control.stencil_clear_enable;
                const u64 cur_ns_epoch = liverpool->pso_non_shader_epoch;
                u8 active_cb_mask = 0u;
                bool want_depth = false;
                bool want_cb0_hint = false;
                u64 cur_targets_sig = 0u;
                u32 cur_cb_mask = 0u;
                u32 cur_msaa = 0u;
                bool cur_dwrite = false;
                bool cur_wsten = false;
                bool cur_dvalid = false;
                bool cur_svalid = false;
                bool need_begin_pass = true;

                ++BbCpu2Opt::g_counters.pass_skip_total;
                const bool steady_memo_on =
                    bb_native_stream::SubEnabled(bb_native_stream::kNsBit_SteadyPassMemo);
                if (cpu2_opt && steady_memo_on && !batch_override && !is_clear_draw &&
                    native_stage_a_pass.valid &&
                    native_stage_a_pass.last_non_shader_epoch == cur_ns_epoch &&
                    gkey.mrt_mask == native_stage_a_pass.mrt_mask &&
                    liverpool->last_db_uid == native_stage_a_pass.db_uid &&
                    liverpool->last_db_extent.raw == native_stage_a_pass.db_extent_raw &&
                    liverpool->last_cb_uid == native_stage_a_pass.cb_uid &&
                    std::memcmp(liverpool->last_cb_extent.data(),
                                native_stage_a_pass.cb_extent_raw.data(),
                                sizeof(native_stage_a_pass.cb_extent_raw)) == 0) [[likely]] {
                    active_cb_mask = native_stage_a_pass.active_cb_mask;
                    want_depth = native_stage_a_pass.want_depth;
                    want_cb0_hint = native_stage_a_pass.want_cb0_hint;
                    cur_targets_sig = native_stage_a_pass.targets_sig;
                    cur_cb_mask = native_stage_a_pass.cb_mask;
                    cur_msaa = native_stage_a_pass.msaa_samples;
                    cur_dwrite = native_stage_a_pass.depth_write;
                    cur_wsten = native_stage_a_pass.writes_stencil;
                    cur_dvalid = native_stage_a_pass.depth_valid;
                    cur_svalid = native_stage_a_pass.stencil_valid;
                    need_begin_pass = false;
                    ++BbCpu2Opt::g_counters.pass_skip_hits;
                } else {
                    const bool skip_cb_bind = (cur_cmode == Gcn::ColorControl::OperationMode::Disable);
                    const s32 num_cb_slots = std::bit_width(gkey.mrt_mask);
                    if (!skip_cb_bind) {
                        for (s32 cb = 0; cb < num_cb_slots; ++cb) {
                            if ((gkey.mrt_mask & (1u << cb)) != 0u && regs.color_buffers[cb] &&
                                regs.color_target_mask.GetMask(cb) != 0u) {
                                active_cb_mask |= static_cast<u8>(1u << cb);
                            }
                        }
                    }
                    want_depth =
                        (regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
                        (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid());
                    want_cb0_hint =
                        (active_cb_mask == 0u) && want_depth && bool(regs.color_buffers[0]);
                    cur_targets_sig = ComputeNativeTargetsSig(
                        regs, liverpool->last_cb_extent.data(), liverpool->last_cb_uid.data(),
                        liverpool->last_db_extent, liverpool->last_db_uid, active_cb_mask, want_depth,
                        want_cb0_hint);
                    cur_cb_mask = regs.color_target_mask.raw & regs.color_shader_mask.raw;
                    cur_msaa = u32(regs.aa_config.msaa_num_samples);
                    cur_dwrite = bool(regs.depth_control.depth_write_enable);
                    cur_wsten = regs.WritesStencil();
                    cur_dvalid = regs.depth_buffer.DepthValid();
                    cur_svalid = regs.depth_buffer.StencilValid();
                    need_begin_pass =
                        !steady_memo_on ||
                        !native_stage_a_pass.valid || is_clear_draw ||
                        cur_cb_mask != native_stage_a_pass.cb_mask ||
                        gkey.mrt_mask != native_stage_a_pass.mrt_mask ||
                        u32(cur_cmode) != native_stage_a_pass.color_mode ||
                        cur_msaa != native_stage_a_pass.msaa_samples ||
                        cur_dwrite != native_stage_a_pass.depth_write ||
                        cur_wsten != native_stage_a_pass.writes_stencil ||
                        cur_dvalid != native_stage_a_pass.depth_valid ||
                        cur_svalid != native_stage_a_pass.stencil_valid ||
                        liverpool->last_cb_uid != native_stage_a_pass.cb_uid ||
                        liverpool->last_db_uid != native_stage_a_pass.db_uid ||
                        cur_targets_sig != native_stage_a_pass.targets_sig;
                }

                const auto n_stages = gpipe->GetStages();
                const BatchedLightStageOverride* vs_ovr =
                    (batch_override && ns.vs_slot < batch_override->stages.size())
                        ? &batch_override->stages[ns.vs_slot]
                        : nullptr;
                bool stages_native_ok = true;
                if (need_begin_pass &&
                    !bb_native_stream::SubEnabled(bb_native_stream::kNsBit_BeginRenderPass)) {
                    note_rej(NativeStageAReject::PassChange);
                    stages_native_ok = false;
                } else {
                    for (u32 si = 0; si < ns.num_active_stages; ++si) {
                        if (((ns.need_flat_mask >> si) & 1u) != 0u) {
                            const auto* st_ovr =
                                (batch_override && si < batch_override->stages.size())
                                    ? &batch_override->stages[si]
                                    : nullptr;
                            const bool flat_empty = st_ovr
                                                        ? st_ovr->flattened_ud_buf.empty()
                                                        : ns.active_stages[si]->flattened_ud_buf.empty();
                            if (flat_empty) [[unlikely]] {
                                note_rej(NativeStageAReject::StageMeta);
                                stages_native_ok = false;
                                break;
                            }
                        }
                    }
                }

                if (stages_native_ok) [[likely]] {
                bb_native_stream::NativeStreamWriter nw(native_stream_scratch_.data(),
                                                        u32(native_stream_scratch_.size()));
                bool n_ok = true;

                // 1. SetPipelineState
                // Guest CB 0..5 are always 0x3fu; ObjectMotion attaches synthetic MRT 7 (0xBFu).
                constexpr u32 kMotionMrtMask = 0x3fu | (1u << Shader::MotionVectors::Output);
                const u32 occ_exp_mrt = gkey.motion_vectors ? kMotionMrtMask : 0x3fu;
                const bool occ_gbuf_cand =
                    is_indexed && regs.num_indices >= 72u && active_cb_mask == 0x3fu &&
                    IsSafeOpaqueGBufferDrawForOcc(regs, gkey.mrt_mask, occ_exp_mrt);
                bb_native_stream::SetPipelineStatePayload pp{};
                pp.raster_id = n_rs_id;
                pp.blend_id = n_bs_id;
                pp.ds_id = n_ds_id;
                pp.pso_id = pso_id;
                pp.prim_type = static_cast<u8>(regs.primitive_type);
                pp.stage_enable = static_cast<u8>(regs.stage_enable.raw);
                pp.pad = static_cast<u8>((cur_dvalid ? 1u : 0u) | (cur_svalid ? 2u : 0u) |
                                         (occ_gbuf_cand ? 4u : 0u));
                n_ok &= nw.Emit(bb_native_stream::CmdOp::SetPipelineState, 0u, pp);

                // 2. Delta SetDynamicState (1-cycle epoch fast-skip when regs & rs_id unchanged)
                const bool allow_dyn_delta =
                    bb_native_stream::SubEnabled(bb_native_stream::kNsBit_DynDeltaSkip);
                const u64 cur_dyn_epoch = liverpool->dyn_reg_epoch;
                const bool dyn_fast_skip =
                    allow_dyn_delta && !need_begin_pass && !batch_override &&
                    native_stage_a_pass.has_dyn &&
                    native_stage_a_pass.last_dyn_epoch == cur_dyn_epoch &&
                    native_stage_a_pass.last_rs_id == n_rs_id;
                bb_native_stream::SetDynamicStatePayload cur_dyn{};
                u8 dflags = 0u;
                if (!dyn_fast_skip) {
                    cur_dyn = ExtractNativeDynamicState(regs, n_rs_id);
                    if (!allow_dyn_delta || need_begin_pass || !native_stage_a_pass.has_dyn) {
                        dflags = 0xFFu;
                    } else {
                        const auto& prev = native_stage_a_pass.last_dyn;
                        if (std::memcmp(&cur_dyn.vp_xscale, &prev.vp_xscale, 6u * sizeof(float)) !=
                            0) {
                            dflags |= bb_native_stream::kDynFlagViewport;
                        }
                        if (cur_dyn.sc_left != prev.sc_left || cur_dyn.sc_top != prev.sc_top ||
                            cur_dyn.sc_right != prev.sc_right ||
                            cur_dyn.sc_bottom != prev.sc_bottom) {
                            dflags |= bb_native_stream::kDynFlagScissor;
                        }
                        if (std::memcmp(cur_dyn.blend_rgba, prev.blend_rgba,
                                        sizeof(cur_dyn.blend_rgba)) != 0) {
                            dflags |= bb_native_stream::kDynFlagBlendColor;
                        }
                        if (cur_dyn.stencil_ref_front != prev.stencil_ref_front ||
                            cur_dyn.stencil_ref_back != prev.stencil_ref_back) {
                            dflags |= bb_native_stream::kDynFlagStencilRef;
                        }
                        if (std::memcmp(&cur_dyn.depth_bias_const, &prev.depth_bias_const,
                                        3u * sizeof(float)) != 0) {
                            dflags |= bb_native_stream::kDynFlagDepthBias;
                        }
                        if (std::memcmp(&cur_dyn.depth_bounds_min, &prev.depth_bounds_min,
                                        2u * sizeof(float)) != 0) {
                            dflags |= bb_native_stream::kDynFlagDepthBounds;
                        }
                        if (cur_dyn.line_width != prev.line_width) {
                            dflags |= bb_native_stream::kDynFlagLineWidth;
                        }
                        if (cur_dyn.ta_bc_base != prev.ta_bc_base) {
                            dflags |= bb_native_stream::kDynFlagBorderColor;
                        }
                    }
                    if (dflags != 0u) {
                        n_ok &= nw.Emit(bb_native_stream::CmdOp::SetDynamicState, dflags, cur_dyn);
                    }
                }

                // 2b. Optional BeginRenderPass (only ~5% of draws: pass start / target transition)
                if (need_begin_pass) [[unlikely]] {
                    const u32 num_act_cb = static_cast<u32>(std::popcount(active_cb_mask));
                    const u16 rp_pay_dw = static_cast<u16>(
                        (sizeof(bb_native_stream::BeginRenderPassHeader) / sizeof(u32)) +
                        num_act_cb * 16u + (want_cb0_hint ? 16u : 0u) + (want_depth ? 9u : 0u));
                    const u8 rp_flags =
                        static_cast<u8>((want_depth ? bb_native_stream::kPassFlagHasDepth : 0u) |
                                        (want_cb0_hint ? bb_native_stream::kPassFlagHasCb0Hint : 0u));
                    if (u32* rout = nw.Reserve(bb_native_stream::CmdOp::BeginRenderPass, rp_flags,
                                               rp_pay_dw)) {
                        bb_native_stream::BeginRenderPassHeader ph{};
                        for (u32 c = 0; c < Gcn::NUM_COLOR_BUFFERS; ++c) {
                            ph.cb_uid[c] = liverpool->last_cb_uid[c];
                        }
                        ph.db_uid = liverpool->last_db_uid;
                        ph.active_cb_mask = active_cb_mask;
                        ph.pass_flags = static_cast<u8>(
                            (regs.depth_render_control.depth_clear_enable ? 1u : 0u) |
                            (regs.depth_render_control.stencil_clear_enable ? 2u : 0u));
                        std::memcpy(&ph.color_control, &regs.color_control, sizeof(u32));
                        ph.color_target_mask = regs.color_target_mask.raw;
                        ph.color_shader_mask = regs.color_shader_mask.raw;
                        std::memcpy(&ph.blend_control0, &regs.blend_control[0], sizeof(u32));
                        std::memcpy(&ph.depth_control, &regs.depth_control, sizeof(u32));
                        std::memcpy(&ph.stencil_control, &regs.stencil_control, sizeof(u32));
                        ph.stencil_ref_front = regs.reg_array[0xA10C];
                        ph.stencil_ref_back = regs.reg_array[0xA10D];
                        std::memcpy(&ph.depth_render_control, &regs.depth_render_control, sizeof(u32));
                        std::memcpy(&ph.depth_render_override, &regs.depth_render_override, sizeof(u32));
                        std::memcpy(&ph.depth_clear, &regs.depth_clear, sizeof(u32));
                        std::memcpy(&ph.stencil_clear, &regs.stencil_clear, sizeof(u32));
                        std::memcpy(&ph.depth_view, &regs.depth_view, sizeof(u32));
                        std::memcpy(&ph.depth_htile_data_base, &regs.depth_htile_data_base, sizeof(u32));
                        std::memcpy(&ph.aa_config, &regs.aa_config, sizeof(u32));
                        std::memcpy(&ph.clipper_control, &regs.clipper_control, sizeof(u32));
                        std::memcpy(&ph.mode_control, &regs.mode_control, sizeof(u32));
                        std::memcpy(&ph.viewport_control, &regs.viewport_control, sizeof(u32));
                        std::memcpy(ph.screen_scissor, &regs.screen_scissor, sizeof(ph.screen_scissor));
                        std::memcpy(ph.window_scissor, &regs.window_scissor, sizeof(ph.window_scissor));
                        std::memcpy(ph.viewport_scissor0, &regs.viewport_scissors[0],
                                    sizeof(ph.viewport_scissor0));
                        std::memcpy(ph.viewport0, &regs.viewports[0], sizeof(ph.viewport0));
                        ph.num_indices = regs.num_indices;
                        std::memcpy(&ph.num_instances, &regs.num_instances, sizeof(u32));
                        std::memcpy(rout, &ph, sizeof(ph));
                        u32* tp = rout + (sizeof(ph) / sizeof(u32));
                        for (u32 c = 0; c < Gcn::NUM_COLOR_BUFFERS; ++c) {
                            if ((active_cb_mask & (1u << c)) != 0u) {
                                std::memcpy(tp, &regs.color_buffers[c], sizeof(Gcn::ColorBuffer));
                                tp += 15u;
                                *tp++ = liverpool->last_cb_extent[c].raw;
                            }
                        }
                        if (want_cb0_hint) {
                            std::memcpy(tp, &regs.color_buffers[0], sizeof(Gcn::ColorBuffer));
                            tp += 15u;
                            *tp++ = liverpool->last_cb_extent[0].raw;
                        }
                        if (want_depth) {
                            std::memcpy(tp, &regs.depth_buffer, sizeof(Gcn::DepthBuffer));
                            tp += 8u;
                            *tp++ = liverpool->last_db_extent.raw;
                        }
                    } else {
                        n_ok = false;
                    }
                }

                // 3. SetVertexBuffers (+ NotePendingRead when ConstRam active)
                static const bool n1_native_post_n =
                    gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN1_NativeBuffers);
                static const bool no_stream_constram_n = std::getenv("BB_EXP_NO_STREAM") != nullptr;
                const bool fast_native_skip_n = n1_native_post_n && FastNonCeRamSkip();
                const bool has_any_constram_n =
                    buffer_cache.HasAnyConstRam();
                auto note_n_read = [&](VAddr r_addr, u64 r_size) {
                    if (FastNonCeRamSkip() &&
                        (!has_any_constram_n || !buffer_cache.IsConstRamRange(r_addr, r_size))) {
                        return;
                    }
                    const bool sync_stream =
                        !no_stream_constram_n && r_size != 0 &&
                        r_size <= VideoCore::BufferCache::CONSTRAM_STREAM_THRESHOLD &&
                        !VideoCore::ConstantsInPlace() && has_any_constram_n &&
                        buffer_cache.IsConstRamRange(r_addr, r_size) &&
                        !buffer_cache.IsRegionGpuModified(r_addr, r_size) &&
                        !PendingWriteOverlaps(r_addr, r_size);
                    NotePendingRead(r_addr, r_size, !sync_stream);
                };

                boost::container::static_vector<Gcn::Buffer, Shader::NUM_BUFFERS> n_vsharps;
                const boost::container::static_vector<Gcn::Buffer, Shader::NUM_BUFFERS>*
                    active_n_vs = &n_vsharps;
                const auto& fetch = gpipe->GetFetchShader();
                const auto& vs_stage = gpipe->GetStage(Shader::SwStage::Vertex);
                u64 fast_vs_gen = 0u;
                if (batch_override) {
                    n_vsharps.assign(batch_override->vsharps.begin(), batch_override->vsharps.end());
                    if (batch_override->note_guest_vb_ib_reads &&
                        (!fast_native_skip_n || has_any_constram_n)) {
                        for (const auto& buf : n_vsharps) {
                            if (buf.base_address != 0 && buf.GetSize() > 0 &&
                                buf.base_address < kConstRingVertexBase &&
                                !(fast_native_skip_n &&
                                  VideoCore::DirectBuffers::IsNativeOwnedAddress(
                                      buf.base_address))) {
                                note_n_read(buf.base_address,
                                            VideoCore::DirectBuffers::ClampNativeGpuReadSize(
                                                buf.base_address, buf.GetSize()));
                            }
                        }
                    }
                } else if (fetch && fetch->attributes.size() <= n_vsharps.capacity()) {
                    const auto* fast_vs = pipeline_cache.PeekFastVsharps(gpipe, &fast_vs_gen);
                    if (fast_vs && fast_vs->size() == fetch->attributes.size()) {
                        active_n_vs = fast_vs;
                    } else {
                        fast_vs_gen = 0u;
                        const auto vs_ud = vs_stage.UserData();
                        for (const auto& attrib : fetch->attributes) {
                            n_vsharps.push_back(attrib.GetSharpDirect(vs_ud));
                        }
                    }
                    if (!fast_native_skip_n || has_any_constram_n) {
                        for (const auto& buf : *active_n_vs) {
                            if (buf.base_address != 0 && buf.GetSize() > 0 &&
                                !(fast_native_skip_n &&
                                  VideoCore::DirectBuffers::IsNativeOwnedAddress(
                                      buf.base_address))) {
                                note_n_read(buf.base_address,
                                            VideoCore::DirectBuffers::ClampNativeGpuReadSize(
                                                buf.base_address, buf.GetSize()));
                            }
                        }
                    }
                }
                const bool idx16 = regs.index_buffer_type.index_type == Gcn::IndexType::Index16;
                const u32 idx_sz = idx16 ? 2u : 4u;
                const VAddr idx_va =
                    is_indexed
                        ? (regs.index_base_address.Address<VAddr>() + u64(index_offset) * idx_sz)
                        : 0u;
                if (is_indexed && (!batch_override || batch_override->note_guest_vb_ib_reads) &&
                    (!fast_native_skip_n || has_any_constram_n) &&
                    !(fast_native_skip_n &&
                      VideoCore::DirectBuffers::IsNativeOwnedAddress(idx_va))) {
                    note_n_read(idx_va, u64(regs.num_indices) * idx_sz);
                }

                const u32 n_vsc = static_cast<u32>(active_n_vs->size());
                const bool can_cache_n_vs = n_vsc > 0u && n_vsc <= stage_a_last_vsharps.size();
                bool gen_hit_n_vs =
                    can_cache_n_vs && fast_vs_gen != 0u && fast_vs_gen == stage_a_last_vsharps_gen &&
                    stage_a_last_num_vsharps == n_vsc;
                if (gen_hit_n_vs && bb_native_stream::ShadowVerifyEnabled()) [[unlikely]] {
                    if (std::memcmp(active_n_vs->data(), stage_a_last_vsharps.data(),
                                    n_vsc * sizeof(Gcn::Buffer)) != 0) {
                        static u32 s_vs_gen_warn = 0u;
                        if (s_vs_gen_warn < 8u) {
                            ++s_vs_gen_warn;
                            std::printf("[NativeStream-Parity] V# gen mismatch #%u: gen=%llu "
                                        "n_vsc=%u\n",
                                        s_vs_gen_warn,
                                        static_cast<unsigned long long>(fast_vs_gen), n_vsc);
                            std::fflush(stdout);
                        }
                        gen_hit_n_vs = false;
                    }
                }
                const bool reuse_n_vs =
                    bb_native_stream::SubEnabled(bb_native_stream::kNsBit_ReuseVsharps) &&
                    (gen_hit_n_vs ||
                     (can_cache_n_vs && stage_a_last_num_vsharps == n_vsc &&
                      std::memcmp(active_n_vs->data(), stage_a_last_vsharps.data(),
                                  n_vsc * sizeof(Gcn::Buffer)) == 0));

                const u8 vb_flags = static_cast<u8>(
                    (is_indexed ? bb_native_stream::kVbFlagIndexed : 0u) |
                    ((is_indexed && !idx16) ? bb_native_stream::kVbFlagIndex32 : 0u) |
                    (((regs.enable_primitive_restart & 1u) != 0u)
                         ? bb_native_stream::kVbFlagPrimRestart
                         : 0u) |
                    (reuse_n_vs ? bb_native_stream::kVbFlagReuseVsharps : 0u));
                const u16 vb_pay_dw = static_cast<u16>(6u + (reuse_n_vs ? 0u : (n_vsc * 4u)));
                if (u32* vout = nw.Reserve(bb_native_stream::CmdOp::SetVertexBuffers, vb_flags,
                                           vb_pay_dw)) {
                    bb_native_stream::SetVertexBuffersHeader vh{};
                    vh.index_va = idx_va;
                    vh.prim_restart_idx = regs.primitive_restart_index;
                    vh.step_rate_0 = regs.vgt_instance_step_rate_0;
                    vh.step_rate_1 = regs.vgt_instance_step_rate_1;
                    vh.num_vbs = static_cast<u16>(n_vsc);
                    std::memcpy(vout, &vh, sizeof(vh));
                    if (!reuse_n_vs && n_vsc > 0u) {
                        std::memcpy(vout + 6u, active_n_vs->data(), n_vsc * sizeof(Gcn::Buffer));
                    }
                } else {
                    n_ok = false;
                }

                // 4. BindStageResources (one per active stage in exact `GetStages()` order)
                bool n_resolve = false;
                boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS> n_ring;
                std::array<Gcn::Buffer, Shader::NUM_BUFFERS> stage_vsharps;
                auto* const smp_l1 = cpu2_opt ? stage_a_smp_cache.data() : nullptr;
                u32 emit_slot = 0u;
                for (const auto* stage : n_stages) {
                    if (!stage) {
                        continue;
                    }
                    const u32 cur_slot = emit_slot;
                    const auto* st_ovr =
                        (batch_override && cur_slot < batch_override->stages.size())
                            ? &batch_override->stages[cur_slot]
                            : nullptr;
                    ++emit_slot;
                    if (!n_ok) {
                        continue;
                    }
                    n_ring.clear();
                    bool have_stage_vsharps = false;
                    const bool is_vs_motion =
                        (gkey.motion_vectors != 0u && stage->sw_stage == Shader::SwStage::Vertex);
                    std::array<u64, Shader::NUM_BUFFERS> stage_motion_hashes{};
                    u64 stage_motion_hash_mask = 0ull;
                    if (st_ovr && !st_ovr->collect_ring_bindings) {
                        n_ring.assign(st_ovr->ring_bindings.begin(), st_ovr->ring_bindings.end());
                    } else if (constant_ring && !BbToggle::Disabled(BbToggle::ConstantRing)) {
                        CollectRingBindings(*stage, used_prepared, n_ring, nullptr, st_ovr,
                                            stage_vsharps.data(),
                                            is_vs_motion ? stage_motion_hashes.data() : nullptr,
                                            is_vs_motion ? &stage_motion_hash_mask : nullptr);
                        have_stage_vsharps = true;
                    } else {
                        untracked_reads_packet = draw_pipe->NextPacket();
                    }
                    const std::span<const u32> st_flat =
                        st_ovr ? st_ovr->flattened_ud_buf
                               : std::span<const u32>{stage->flattened_ud_buf};
                    const u32* const flat = st_flat.data();
                    const VAddr pgm_base = st_ovr ? st_ovr->pgm_base : stage->pgm_base;
                    const u32 ud_m = stage->ud_mask.mask;
                    const u32 num_ud = static_cast<u32>(std::popcount(ud_m));
                    const u32 num_srvs = static_cast<u32>(stage->images.size());
                    const u32 num_smps = static_cast<u32>(stage->samplers.size());
                    const u32 num_cbs = static_cast<u32>(stage->buffers.size());
                    std::array<s8, Shader::NUM_BUFFERS> ring_idx_by_slot;
                    ring_idx_by_slot.fill(-1);
                    for (u32 ri = 0; ri < static_cast<u32>(n_ring.size()); ++ri) {
                        const u32 slot_i = n_ring[ri].index;
                        if (slot_i < Shader::NUM_BUFFERS && ring_idx_by_slot[slot_i] < 0) {
                            ring_idx_by_slot[slot_i] = static_cast<s8>(ri);
                        }
                    }
                    u64 motion_hash_slot_mask = 0ull;
                    u32 motion_hash_slots = 0u;
                    if (is_vs_motion) {
                        for (u32 b = 0; b < num_cbs && b < 64u; ++b) {
                            const s8 ri = ring_idx_by_slot[b];
                            if (ri < 0) {
                                continue;
                            }
                            const RingBinding& rb = n_ring[static_cast<u32>(ri)];
                            if (rb.offset == RingNotCopied) {
                                continue;
                            }
                            const auto& desc = stage->buffers[b];
                            if (desc.IsSpecial() ||
                                Motion::ClassifyBuffer(rb.size) !=
                                    Motion::BufferRole::SmallSkeleton) {
                                continue;
                            }
                            if (rb.offset != RingPending &&
                                ((stage_motion_hash_mask >> b) & 1ull) == 0ull) {
                                continue;
                            }
                            const auto vsharp = have_stage_vsharps
                                                    ? stage_vsharps[b]
                                                    : desc.GetSharpDirect(flat, pgm_base);
                            if (vsharp.Valid() && vsharp.GetStride() == 16u) {
                                motion_hash_slot_mask |= (1ull << b);
                                ++motion_hash_slots;
                            }
                        }
                    }
                    const u16 b_dw = static_cast<u16>(1u + num_ud + num_srvs * 3u + num_smps +
                                                      num_cbs * 6u + motion_hash_slots * 2u);
                    u32* bout = nw.Reserve(bb_native_stream::CmdOp::BindStageResources,
                                           static_cast<u8>(num_ud), b_dw);
                    if (!bout) {
                        n_ok = false;
                        break;
                    }
                    bb_native_stream::BindStageResourcesHeader bh{
                        static_cast<u8>(stage->hw_stage),
                        static_cast<u8>(num_srvs),
                        static_cast<u8>(num_smps),
                        static_cast<u8>(num_cbs),
                    };
                    std::memcpy(bout, &bh, sizeof(bh));
                    bout += 1u;

                    if (num_ud != 0u) {
                        const auto ud = st_ovr ? st_ovr->user_data : stage->UserData();
                        u32 m = ud_m;
                        while (m) {
                            const u32 bit = static_cast<u32>(std::countr_zero(m));
                            m &= (m - 1u);
                            *bout++ = ud[bit];
                        }
                    }

                    const u32 img_contig =
                        (cur_slot < ns.img_contig_mask.size()) ? ns.img_contig_mask[cur_slot] : 0u;
                    for (u32 i = 0; i < num_srvs; ++i) {
                        const auto& idesc = stage->images[i];
                        const auto& sf = idesc.sharp_fetch;
                        u32 raw_dw[8];
                        if ((img_contig & (1u << i)) != 0u) [[likely]] {
                            std::memcpy(raw_dw, flat + sf.offsets[0], sizeof(raw_dw));
                        } else {
                            for (u32 k = 0; k < 8u; ++k) {
                                raw_dw[k] = flat[sf.offsets[k]];
                            }
                        }
                        u32 dw0 = raw_dw[0];
                        u32 dw1 = raw_dw[1];
                        u32 dw7 = raw_dw[7];
                        bool force_null = (dw0 == 0u && (dw1 & 0x3Fu) == 0u);
                        if (!force_null && idesc.is_depth) {
                            const auto dfmt = Gcn::RemapDataFormat(
                                static_cast<Gcn::DataFormat>((dw1 >> 20) & 0x3Fu));
                            if (dfmt != Gcn::DataFormat::Format16 &&
                                dfmt != Gcn::DataFormat::Format32) {
                                force_null = true;
                            }
                        }
                        if (force_null) [[unlikely]] {
                            dw0 = 0u;
                            dw1 = 0u;
                            dw7 = 0u;
                        } else {
                            // Verify the embedded `dw7` tag against `g_srv_slots[uid]` (`gen8` +
                            // all 7 T# dwords `dw0..dw6`) directly — on x86-64 `ValidateNativeSrvTag`
                            // touches a single cache line with zero barriers (avoiding L1D thrash).
                            u64 qw0 = 0u, qw1 = 0u, qw2 = 0u;
                            std::memcpy(&qw0, &raw_dw[0], sizeof(u64));
                            std::memcpy(&qw1, &raw_dw[2], sizeof(u64));
                            std::memcpy(&qw2, &raw_dw[4], sizeof(u64));
                            const u32 dw6 = raw_dw[6];
                            if (!VideoCore::DirectTextures::ValidateNativeSrvTag(
                                    dw7, qw0, qw1, qw2, dw6)) [[unlikely]] {
                                const bool was_untagged =
                                    (dw7 >> 24) != VideoCore::DirectTextures::kSrvTagMagic ||
                                    (dw7 & 0xFFFFu) == 0u;
                                if (was_untagged && !allow_raw_intern) {
                                    note_rej(NativeStageAReject::SrvTag);
                                    n_ok = false;
                                    break;
                                }
                                Gcn::Image raw_t{};
                                std::memcpy(&raw_t, raw_dw, sizeof(raw_dw));
                                if (raw_t.Address() == 0u || !raw_t.Valid()) {
                                    dw0 = 0u;
                                    dw1 = 0u;
                                    dw7 = 0u;
                                } else {
                                    u32 tmp_t[8];
                                    std::memcpy(tmp_t, raw_dw, sizeof(tmp_t));
                                    if (VideoCore::DirectTextures::RegisterNativeSrv(
                                            tmp_t, 0u, false) != 0u) {
                                        dw7 = tmp_t[7];
                                    } else {
                                        note_rej(NativeStageAReject::SrvTag);
                                        n_ok = false;
                                        break;
                                    }
                                }
                            }
                        }
                        const bb_native_stream::NativeSrvBinding sb{dw7, dw0, dw1};
                        std::memcpy(bout, &sb, sizeof(sb));
                        bout += 3u;
                    }
                    if (!n_ok) {
                        break;
                    }
                    const u16 smp_contig =
                        (cur_slot < ns.smp_contig_mask.size()) ? ns.smp_contig_mask[cur_slot] : 0u;
                    for (u32 s = 0; s < num_smps; ++s) {
                        const auto& sdesc = stage->samplers[s];
                        // Fast contiguous 16-byte load when `post_op == None` and all 4 dwords are
                        // adjacent; Stage-A L1 cache skips `g_sampler_slots` atomic loads since
                        // sampler UIDs are strictly append-only.
                        u64 raw_q[2];
                        if ((smp_contig & static_cast<u16>(1u << s)) != 0u) [[likely]] {
                            std::memcpy(raw_q, flat + sdesc.sharp_fetch.offsets[0], sizeof(raw_q));
                        } else {
                            const Gcn::Sampler raw_s = sdesc.GetSharpDirect(flat);
                            std::memcpy(raw_q, &raw_s, sizeof(raw_q));
                        }
                        const u32 dw3 = static_cast<u32>(raw_q[1] >> 32);
                        const u64 clean_qw0 = raw_q[0];
                        const u64 clean_qw1 =
                            raw_q[1] & ~(u64(VideoCore::DirectTextures::kSamplerTagMask) << 32);
                        u16 uid = 0u;
                        ++BbCpu2Opt::g_counters.smp_l1_total;
                        if (smp_l1 &&
                            ((dw3 >> 24) & 0x3Fu) == VideoCore::DirectTextures::kSamplerTagMagic)
                            [[likely]] {
                            const u16 cand_uid = static_cast<u16>((dw3 >> 12) & 0xFFFu);
                            if (cand_uid != 0u) [[likely]] {
                                const auto& ce = smp_l1[cand_uid & (kStageASmpCacheSize - 1u)];
                                if (ce.uid == cand_uid && ce.clean_qw0 == clean_qw0 &&
                                    ce.clean_qw1 == clean_qw1) [[likely]] {
                                    uid = cand_uid;
                                    ++BbCpu2Opt::g_counters.smp_l1_hits;
                                }
                            }
                        }
                        if (uid == 0u) [[unlikely]] {
                            Gcn::Sampler raw_s{};
                            std::memcpy(&raw_s, raw_q, sizeof(raw_s));
                            uid = VideoCore::DirectTextures::UnpackAndCleanSampler(raw_s);
                            if (uid == 0u) [[unlikely]] {
                                if (!allow_raw_intern) {
                                    note_rej(NativeStageAReject::SmpTag);
                                    n_ok = false;
                                    break;
                                }
                                u32 tmp_s[4];
                                std::memcpy(tmp_s, &raw_s, sizeof(tmp_s));
                                uid = VideoCore::DirectTextures::RegisterNativeSampler(tmp_s);
                                if (uid == 0u) {
                                    note_rej(NativeStageAReject::SmpTag);
                                    n_ok = false;
                                    break;
                                }
                            }
                            if (smp_l1) {
                                smp_l1[uid & (kStageASmpCacheSize - 1u)] =
                                    StageASmpCacheEntry{clean_qw0, clean_qw1, uid, 0u, 0u};
                            }
                        }
                        *bout++ = (s << 16) | u32(uid);
                    }
                    if (!n_ok) {
                        break;
                    }

                    const u64 ring_align = std::max<u64>(instance.StorageMinAlignment(),
                                                         instance.UniformMinAlignment());
                    const bool is_vs_occ =
                        (occ_gbuf_cand && stage->sw_stage == Shader::SwStage::Vertex);
                    std::array<u64, Shader::NUM_BUFFERS> trailer_motion_hashes{};
                    u32 trailer_motion_count = 0u;
                    for (u32 b = 0; b < num_cbs; ++b) {
                        const s8 ri = ring_idx_by_slot[b];
                        const RingBinding* hit_rb =
                            (ri >= 0) ? &n_ring[static_cast<u32>(ri)] : nullptr;
                        const auto& desc = stage->buffers[b];
                        bb_native_stream::NativeConstBinding cb{};
                        cb.slot = static_cast<u16>(b);
                        if (desc.buffer_type == Shader::BufferType::ClipPlanes) {
                            cb.ring_offset = bb_native_stream::kNativeRingNotCopied;
                            cb.ring_id = 0xFFu;
                            cb.flags = bb_native_stream::kNativeCbFlagSpecialNull;
                        } else if (desc.buffer_type == Shader::BufferType::BdaPagetable ||
                                   desc.buffer_type == Shader::BufferType::FaultBuffer) {
                            cb.ring_offset = bb_native_stream::kNativeRingNotCopied;
                            cb.ring_id = 0xFFu;
                            cb.flags = bb_native_stream::kNativeCbFlagSpecialBind;
                        } else if (desc.buffer_type == Shader::BufferType::Flatbuf) {
                            if (hit_rb && hit_rb->offset < RingNotCopied &&
                                hit_rb->offset != RingPending) {
                                cb.gpu_va = 0u;
                                cb.byte_size = hit_rb->size;
                                cb.ring_offset = static_cast<u32>(hit_rb->offset);
                                cb.ring_id = static_cast<u8>(hit_rb->ring);
                                cb.flags = bb_native_stream::kNativeCbFlagRing;
                            } else if (constant_ring) {
                                const u32 flat_bytes =
                                    static_cast<u32>(st_flat.size() * sizeof(u32));
                                u32 flat_off = 0u;
                                bool flat_hit = false;
                                const u64 flat_subm = liverpool->graphics_subm_seq;
                                const VAddr flat_key = reinterpret_cast<VAddr>(stage) | 1ULL;
                                const bool can_flat_memo =
                                    !st_ovr && flat_bytes >= 16u && flat_bytes <= 4096u &&
                                    stage->last_flat_inv_epoch != 0u &&
                                    stage->last_flat_ud_epoch != 0u;
                                u64 flat_epoch_sig = 0u;
                                StageAFlatMemoEntry* flat_memo = nullptr;
                                if (can_flat_memo) [[likely]] {
                                    flat_epoch_sig =
                                        stage->last_flat_ud_epoch ^
                                        (stage->last_flat_inv_epoch * 0x9E3779B97F4A7C15ULL);
                                    const size_t fslot =
                                        ((flat_key >> 5) ^ (u64(flat_bytes) << 3) ^
                                         (flat_key >> 13)) &
                                        (kStageAFlatMemoSize - 1u);
                                    flat_memo = &stage_a_flat_memo_[fslot];
                                    const u64 cur_pos = constant_ring->Position();
                                    const u64 max_age = ConstantRing::GetMemoGuardBytes();
                                    if (flat_memo->subm_seq == flat_subm &&
                                        flat_memo->key == flat_key &&
                                        flat_memo->size == flat_bytes &&
                                        flat_memo->epoch_sig == flat_epoch_sig &&
                                        cur_pos >= flat_memo->start_pos &&
                                        (cur_pos - flat_memo->start_pos) < max_age) [[likely]] {
                                        flat_off = flat_memo->offset;
                                        flat_hit = true;
                                    }
                                }
                                if (!flat_hit) {
                                    const auto off =
                                        constant_ring->Allocate(flat_bytes, ring_align);
                                    if (!off) [[unlikely]] {
                                        n_ok = false;
                                        break;
                                    }
                                    std::memcpy(constant_ring->Data(*off), flat, flat_bytes);
                                    constant_ring->Flush(*off, flat_bytes);
                                    flat_off = static_cast<u32>(*off);
                                    if (flat_memo) {
                                        flat_memo->key = flat_key;
                                        flat_memo->size = flat_bytes;
                                        flat_memo->offset = flat_off;
                                        flat_memo->subm_seq = flat_subm;
                                        flat_memo->epoch_sig = flat_epoch_sig;
                                        flat_memo->start_pos =
                                            constant_ring->Position() - flat_bytes;
                                    }
                                }
                                cb.gpu_va = 0u;
                                cb.byte_size = flat_bytes;
                                cb.ring_offset = flat_off;
                                cb.ring_id = 0u;
                                cb.flags = bb_native_stream::kNativeCbFlagRing;
                            } else {
                                n_ok = false;
                                break;
                            }
                        } else if (hit_rb) {
                            cb.gpu_va = hit_rb->address;
                            cb.byte_size = hit_rb->size;
                            if (hit_rb->offset == RingPending) {
                                cb.ring_offset = bb_native_stream::kNativeRingPending;
                                cb.ring_id = 0u;
                                n_resolve = true;
                            } else if (hit_rb->offset == RingNotCopied) {
                                cb.ring_offset = bb_native_stream::kNativeRingNotCopied;
                                cb.ring_id = 0xFFu;
                            } else {
                                cb.ring_offset = static_cast<u32>(hit_rb->offset);
                                cb.ring_id = static_cast<u8>(hit_rb->ring);
                            }
                            cb.flags = bb_native_stream::kNativeCbFlagRing;
                            if (b < 64u && ((motion_hash_slot_mask >> b) & 1ull) != 0ull) {
                                cb.flags |= bb_native_stream::kNativeCbFlagStride16 |
                                            bb_native_stream::kNativeCbFlagMotionHash;
                                if (hit_rb->offset != RingPending) {
                                    cb.flags |= bb_native_stream::kNativeCbFlagMotionHashValid;
                                    trailer_motion_hashes[trailer_motion_count++] =
                                        stage_motion_hashes[b];
                                } else {
                                    trailer_motion_hashes[trailer_motion_count++] = 0ull;
                                }
                            } else {
                                const bool need_stride16 =
                                    (is_vs_motion &&
                                     Motion::ClassifyBuffer(hit_rb->size) !=
                                         Motion::BufferRole::Other) ||
                                    (is_vs_occ &&
                                     (hit_rb->size == 864u || hit_rb->size == 416u ||
                                      (hit_rb->size >= 48u && hit_rb->size <= 32768u &&
                                       ((hit_rb->size % 48u) == 0u ||
                                        (hit_rb->size % 208u) == 0u))));
                                if (need_stride16) {
                                    const auto vsharp = have_stage_vsharps
                                                            ? stage_vsharps[b]
                                                            : desc.GetSharpDirect(flat, pgm_base);
                                    if (vsharp.Valid() && vsharp.GetStride() == 16u) {
                                        cb.flags |= bb_native_stream::kNativeCbFlagStride16;
                                    }
                                }
                            }
                        } else {
                            const auto vsharp = have_stage_vsharps
                                                    ? stage_vsharps[b]
                                                    : desc.GetSharpDirect(flat, pgm_base);
                            cb.gpu_va = vsharp.base_address;
                            cb.byte_size = vsharp.GetSize();
                            cb.ring_offset = bb_native_stream::kNativeRingNotCopied;
                            cb.ring_id = 0xFFu;
                            cb.flags = desc.is_formatted ? bb_native_stream::kNativeCbFlagFormatted
                                                         : 0u;
                            if ((is_vs_motion || is_vs_occ) && vsharp.Valid() &&
                                vsharp.GetStride() == 16u) {
                                cb.flags |= bb_native_stream::kNativeCbFlagStride16;
                            }
                        }
                        std::memcpy(bout, &cb, sizeof(cb));
                        bout += 6u;
                    }
                    if (n_ok && trailer_motion_count != 0u) {
                        std::memcpy(bout, trailer_motion_hashes.data(),
                                    trailer_motion_count * sizeof(u64));
                        bout += trailer_motion_count * 2u;
                    }
                }

                // 5. DrawIndexed / DrawAuto
                u32 vtx_off = regs.index_offset;
                u32 inst_off = 0u;
                if (fetch) {
                    const auto vs_ud = vs_ovr ? vs_ovr->user_data : vs_stage.UserData();
                    if (vtx_off == 0u && fetch->vertex_offset_sgpr != -1) {
                        vtx_off = vs_ud[fetch->vertex_offset_sgpr];
                    }
                    if (fetch->instance_offset_sgpr != -1) {
                        inst_off = vs_ud[fetch->instance_offset_sgpr];
                    }
                }
                if (is_indexed) {
                    const bb_native_stream::DrawIndexedPayload dp{
                        regs.num_indices,
                        regs.num_instances.NumInstances(),
                        0u,
                        static_cast<int32_t>(vtx_off),
                        inst_off,
                    };
                    n_ok &= nw.Emit(bb_native_stream::CmdOp::DrawIndexed, 0u, dp);
                } else {
                    const bb_native_stream::DrawAutoPayload dp{
                        regs.num_indices,
                        regs.num_instances.NumInstances(),
                        vtx_off,
                        inst_off,
                    };
                    n_ok &= nw.Emit(bb_native_stream::CmdOp::DrawAuto, 0u, dp);
                }

                if (n_ok) [[likely]] {
                    if (can_cache_n_vs && !reuse_n_vs) {
                        std::memcpy(stage_a_last_vsharps.data(), active_n_vs->data(),
                                    n_vsc * sizeof(Gcn::Buffer));
                        stage_a_last_num_vsharps = n_vsc;
                        stage_a_last_vsharps_gen = fast_vs_gen;
                    } else if (can_cache_n_vs && reuse_n_vs && fast_vs_gen != 0u) {
                        stage_a_last_vsharps_gen = fast_vs_gen;
                    } else if (!can_cache_n_vs && n_vsc > 0u) {
                        stage_a_last_num_vsharps = ~0u;
                        stage_a_last_vsharps_gen = 0u;
                    }
                    if (!is_clear_draw) {
                        native_stage_a_pass.valid = true;
                        if (!dyn_fast_skip) {
                            native_stage_a_pass.last_dyn = cur_dyn;
                            native_stage_a_pass.last_dyn_epoch = batch_override ? 0u : cur_dyn_epoch;
                            native_stage_a_pass.last_rs_id = n_rs_id;
                        }
                        native_stage_a_pass.has_dyn = true;
                        native_stage_a_pass.cb_mask = cur_cb_mask;
                        native_stage_a_pass.mrt_mask = gkey.mrt_mask;
                        native_stage_a_pass.color_mode = u32(cur_cmode);
                        native_stage_a_pass.msaa_samples = cur_msaa;
                        native_stage_a_pass.depth_write = cur_dwrite;
                        native_stage_a_pass.writes_stencil = cur_wsten;
                        native_stage_a_pass.depth_valid = cur_dvalid;
                        native_stage_a_pass.stencil_valid = cur_svalid;
                        native_stage_a_pass.cb_uid = liverpool->last_cb_uid;
                        native_stage_a_pass.db_uid = liverpool->last_db_uid;
                        native_stage_a_pass.active_cb_mask = active_cb_mask;
                        native_stage_a_pass.want_depth = want_depth;
                        native_stage_a_pass.want_cb0_hint = want_cb0_hint;
                        native_stage_a_pass.db_extent_raw = liverpool->last_db_extent.raw;
                        std::memcpy(native_stage_a_pass.cb_extent_raw.data(),
                                    liverpool->last_cb_extent.data(),
                                    sizeof(native_stage_a_pass.cb_extent_raw));
                        native_stage_a_pass.last_non_shader_epoch =
                            batch_override ? 0u : cur_ns_epoch;
                        native_stage_a_pass.targets_sig = cur_targets_sig;
                    } else {
                        native_stage_a_pass.valid = false;
                        native_stage_a_pass.has_dyn = false;
                    }
                    const u32 stream_dw = nw.SizeDwords();
                    const u32 total_bytes =
                        sizeof(NativeDrawPacket) + AlignPacket(stream_dw * sizeof(u32));
                    u8* nout = draw_pipe->Begin(total_bytes);
                    *reinterpret_cast<NativeDrawPacket*>(nout) = NativeDrawPacket{
                        .kind = PacketKind::NativeDraw,
                        .occ_handoff = occ_handoff,
                        .stream_dwords = static_cast<u16>(stream_dw),
                        .worker = ~0u,
                        .subm_seq32 = static_cast<u32>(liverpool->graphics_subm_seq),
                        .ring_end = constant_ring ? constant_ring->Position() : 0u,
                        .worker_ring_end = 0u,
                    };
                    std::memcpy(nout + sizeof(NativeDrawPacket), nw.Data(),
                                stream_dw * sizeof(u32));
                    draw_pipe->Commit(total_bytes, n_resolve);
                    PrintPipeStats();
                    return;
                }
                note_rej(NativeStageAReject::StreamFail);
            }
            }
        }
    }
    if (dirty.reset) {
        dirty.rs_chunks_deferred = false;
        dirty.ds_chunks_deferred = false;
    }
    std::array<u16, Gcn::RegDirty::NumBlocks> blocks;
    u32 num_blocks = 0;
    u64 sb_mask0 = 0ULL;
    u64 sb_mask1 = 0ULL;
    if (compact_desc) {
        sb_mask0 = dirty.stage_b_mask[0];
        sb_mask1 = dirty.stage_b_mask[1];
        // Stage 4B: Auto-flush deferred RS/DS Gcn::Regs chunks before any fallback draw (`id == 0`)
        // so Scaleform Raw PM4 and batched flushes always see exact `pipe_regs`.
        if (pkt_rs_id == 0u && dirty.rs_chunks_deferred) [[unlikely]] {
            sb_mask1 |= (1ULL << (82u - 64u)) | (1ULL << (91u - 64u)) | (1ULL << (92u - 64u));
            dirty.rs_chunks_deferred = false;
        }
        if (pkt_ds_id == 0u && dirty.ds_chunks_deferred) [[unlikely]] {
            sb_mask0 |= (1ULL << 33u);
            dirty.ds_chunks_deferred = false;
        }
        num_blocks = static_cast<u32>(std::popcount(sb_mask0) + std::popcount(sb_mask1));
    } else {
        dirty.ForEachBlock([&](size_t block) { blocks[num_blocks++] = static_cast<u16>(block); });
    }
    const auto stages =
        pipeline ? pipeline->GetStages() : std::span<const Shader::Info* const>{};
    // Constants: copied here into the ring, the recording thread only binds them.
    using RingsArray = std::array<boost::container::static_vector<RingBinding, Shader::NUM_BUFFERS>,
                                  Shader::MaxStageTypes>;
    thread_local std::unique_ptr<RingsArray> rings_ptr;
    if (!rings_ptr) [[unlikely]] {
        rings_ptr = std::make_unique<RingsArray>();
    }
    auto& rings = *rings_ptr;
    std::array<u8, Shader::MaxStageTypes> stage_ud_flags{};
    u32 num_stages = 0;
    bool resolve = false; // constants left to a resolve worker
    u32 size = sizeof(DrawPacket) +
               (compact_desc ? (num_blocks * Gcn::RegDirty::StageBChunkWords * sizeof(u32))
                             : (AlignPacket(num_blocks * sizeof(u16)) +
                                num_blocks * Gcn::RegDirty::BlockWords * sizeof(u32)));
    for (const auto* stage : stages) {
        if (stage) {
            auto& ring = rings[num_stages];
            if (BbCeStats::Enabled()) {
                const auto ud = stage->UserData();
                for (size_t i = 0; i + 1 < ud.size(); ++i) {
                    const u64 value = u64(ud[i]) | u64(ud[i + 1]) << 32;
                    if (value >= 0x100000000ull && value < (1ull << 40)) {
                        BbCeStats::Check(BbCeStats::UserDataPointer, value, 64);
                    }
                }
                BbCeStats::Get().checks[BbCeStats::DmaStage]++;
                BbCeStats::Get().hits[0][BbCeStats::DmaStage] += stage->uses_dma ? 1 : 0;
            }
            // bbport BB_WATCH=addr,size (diagnostics): what the translator reads from that range on
            // the CPU: user data pointing into it, constants copied from it; printed every 2 s.
            static const std::pair<u64, u64> watch = [] {
                const char* env = std::getenv("BB_WATCH");
                if (!env) {
                    return std::pair<u64, u64>{0, 0};
                }
                char* end = nullptr;
                const u64 addr = std::strtoull(env, &end, 0);
                const u64 len = end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : 0;
                return std::pair<u64, u64>{addr, len};
            }();
            if (watch.second) {
                static u64 ud_hits = 0, ud_checks = 0, ring_hits = 0, vs_hits = 0;
                static u64 code_hits = 0;
                if (stage->ProgramBase() >= watch.first && stage->ProgramBase() < watch.first + watch.second) {
                    ++code_hits;
                }
                static u64 last_hash = 0;
                static auto report = std::chrono::steady_clock::now();
                const auto ud = stage->UserData();
                ++ud_checks;
                for (size_t i = 0; i + 1 < ud.size(); ++i) {
                    const u64 value = (u64(ud[i]) | u64(ud[i + 1]) << 32) & 0xFFFFFFFFFFFFull;
                    if (value >= watch.first && value < watch.first + watch.second) {
                        ++ud_hits;
                        last_hash = stage->pgm_hash;
                    }
                }
                for (u32 index = 0; index < stage->buffers.size(); ++index) {
                    const auto& desc = stage->buffers[index];
                    if (desc.IsSpecial()) {
                        continue;
                    }
                    const auto vsharp = desc.GetSharp(*stage);
                    if (vsharp.base_address < watch.first + watch.second &&
                        watch.first < vsharp.base_address + vsharp.GetSize()) {
                        ++(vsharp.GetSize() <= VideoCore::BufferCache::STREAM_THRESHOLD ? ring_hits
                                                                                      : vs_hits);
                        last_hash = stage->pgm_hash;
                    }
                }
                if (std::chrono::steady_clock::now() - report > std::chrono::seconds(2)) {
                    report = std::chrono::steady_clock::now();
                    std::printf("Watch %#llx+%#llx: user data pointers into it %llu of %llu stages, "
                                "small buffers over it %llu, large %llu, shader code in it %llu (last shader %016llx)\n",
                                (unsigned long long)watch.first, (unsigned long long)watch.second,
                                (unsigned long long)ud_hits, (unsigned long long)ud_checks,
                                (unsigned long long)ring_hits, (unsigned long long)vs_hits,
                                (unsigned long long)code_hits,
                                (unsigned long long)last_hash);
                    ud_hits = ud_checks = ring_hits = vs_hits = code_hits = 0;
                }
            }
            // BB_EXP_DMA_UNTRACKED=1 (experiment): a stage that reads the game's memory through
            // pointers when the GPU runs it (uses_dma) counts as reading memory it does not list:
            // a constant RAM dump waits for the GPU to have run it.
            static const bool dma_untracked = std::getenv("BB_EXP_DMA_UNTRACKED") != nullptr;
            if (stage->uses_dma) {
                static std::atomic<u64> dma_stages{0};
                if ((dma_stages.fetch_add(1, std::memory_order_relaxed) & 0xFFFF) == 0) {
                    std::printf("Draw pipe: %llu stages reading memory through pointers (uses_dma), "
                                "last %016llx\n",
                                (unsigned long long)dma_stages.load(), (unsigned long long)stage->pgm_hash);
                }
                if (dma_untracked) {
                    untracked_reads_packet = draw_pipe->NextPacket();
                }
            }
            const u32 cur_stage_slot = num_stages++;
            const BatchedLightStageOverride* st_ovr =
                (batch_override && cur_stage_slot < batch_override->stages.size())
                    ? &batch_override->stages[cur_stage_slot]
                    : nullptr;
            const VAddr st_pgm_base = st_ovr ? st_ovr->pgm_base : stage->pgm_base;
            const std::span<const u32> st_ud =
                st_ovr ? st_ovr->user_data : std::span<const u32>{stage->user_data};
            const std::span<const u32> st_flat =
                st_ovr ? st_ovr->flattened_ud_buf : std::span<const u32>{stage->flattened_ud_buf};
            ring.clear();
            bool has_pending_flatbuf = false;
            if (st_ovr && !st_ovr->collect_ring_bindings) {
                ring.assign(st_ovr->ring_bindings.begin(), st_ovr->ring_bindings.end());
            } else if (constant_ring && !BbToggle::Disabled(BbToggle::ConstantRing)) {
                CollectRingBindings(*stage, st_ovr ? nullptr : used_prepared, ring, cs, st_ovr);
                for (const auto& binding : ring) {
                    resolve |= binding.offset == RingPending;
                    if (binding.offset == RingPending && binding.address == 0) {
                        has_pending_flatbuf = true;
                    }
                }
            } else {
                untracked_reads_packet = draw_pipe->NextPacket(); // bindings not listed
            }
            const bool shared_ud_flat =
                !Shader::flat_buf_replay && st_flat.size() >= st_ud.size();
            const u32 flat_words = static_cast<u32>(st_flat.size());
            const u32 ud_words = static_cast<u32>(st_ud.size());
            bool reuse_stage_ud = false;
            if (cur_stage_slot < stage_a_ud_memo.size()) {
                auto& memo = stage_a_ud_memo[cur_stage_slot];
                if (!verify && shared_ud_flat && !has_pending_flatbuf &&
                    flat_words <= kMaxCachedStageWords) {
                    if (memo.info == stage && memo.pgm_base == st_pgm_base &&
                        memo.ud_size == ud_words && memo.flat_size == flat_words &&
                        (flat_words == 0u ||
                         std::memcmp(memo.words.data(), st_flat.data(),
                                     flat_words * sizeof(u32)) == 0)) {
                        reuse_stage_ud = true;
                    } else {
                        memo.info = stage;
                        memo.pgm_base = st_pgm_base;
                        memo.ud_size = ud_words;
                        memo.flat_size = flat_words;
                        if (flat_words > 0u) {
                            std::memcpy(memo.words.data(), st_flat.data(),
                                        flat_words * sizeof(u32));
                        }
                    }
                } else {
                    memo.info = nullptr;
                }
                stage_ud_flags[cur_stage_slot] = static_cast<u8>(
                    (shared_ud_flat ? PacketStage::kSharedUdFlat : 0u) |
                    (reuse_stage_ud ? PacketStage::kReusePrevStageUd : 0u));
            }
            const u32 stage_words = reuse_stage_ud
                                        ? 0u
                                        : (shared_ud_flat ? flat_words : (ud_words + flat_words));
            size += sizeof(PacketStage) +
                    AlignPacket(stage_words * sizeof(u32)) +
                    u32(ring.size() * sizeof(RingBinding));
        }
    }
    if (cs) {
        size += AlignPacket(sizeof(Gcn::ComputeProgram));
    }
    static const bool no_stream_constram = std::getenv("BB_EXP_NO_STREAM") != nullptr;
    const bool has_any_constram = buffer_cache.HasAnyConstRam();
    auto note_stage_b_read = [&](VAddr r_addr, u64 r_size) {
        if (FastNonCeRamSkip() && (!has_any_constram || !buffer_cache.IsConstRamRange(r_addr, r_size))) {
            return;
        }
        const bool sync_stream = !no_stream_constram && r_size != 0 &&
                                 r_size <= VideoCore::BufferCache::CONSTRAM_STREAM_THRESHOLD &&
                                 !VideoCore::ConstantsInPlace() &&
                                 has_any_constram &&
                                 buffer_cache.IsConstRamRange(r_addr, r_size) &&
                                 !buffer_cache.IsRegionGpuModified(r_addr, r_size) &&
                                 !PendingWriteOverlaps(r_addr, r_size);
        NotePendingRead(r_addr, r_size, !sync_stream);
    };
    if (indirect) {
        size += AlignPacket(sizeof(IndirectDraw));
        // The arguments are read on the recording thread.
        const u64 args_size = u64(std::max(indirect->stride, 4u)) * std::max(indirect->max_count, 1u);
        if (args_size <= 16_MB) {
            note_stage_b_read(indirect->args, args_size);
        } else {
            untracked_reads_packet = draw_pipe->NextPacket();
        }
        if (indirect->count) {
            note_stage_b_read(indirect->count, sizeof(u32));
        }
    }
    // bbport: the V#s of the vertex streams, read here from the tables the user data points to:
    // those tables are what the game's constant engine dumps (a ring of ~25 pages rewritten
    // ~14000 times a second). Read on the recording thread instead, a later dump had often
    // replaced them by then: depth of field drew its passes with another draw's vertices (a
    // flipped copy of the scene, streaks and blocks in the sky; issue #44). The streams' data and
    // the index buffer are still read there: a DumpConstRam over them waits for this packet.
    static const bool n1_native_post =
        gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN1_NativeBuffers);
    const bool fast_native_post_skip =
        n1_native_post && FastNonCeRamSkip() && !BbCeStats::Enabled();
    using VSharpVec = boost::container::static_vector<Gcn::Buffer, Shader::NUM_BUFFERS>;
    thread_local std::unique_ptr<VSharpVec> vsharps_ptr;
    if (!vsharps_ptr) [[unlikely]] {
        vsharps_ptr = std::make_unique<VSharpVec>();
    }
    auto& vsharps = *vsharps_ptr;
    vsharps.clear();
    const boost::container::static_vector<Gcn::Buffer, Shader::NUM_BUFFERS>* active_vsharps =
        &vsharps;
    if (batch_override) {
        vsharps.assign(batch_override->vsharps.begin(), batch_override->vsharps.end());
        if (batch_override->note_guest_vb_ib_reads && pipeline && !pipeline->IsCompute()) {
            if (!fast_native_post_skip || has_any_constram || BbCeStats::Enabled()) {
                for (const auto& buffer : vsharps) {
                    if (buffer.base_address != 0 && buffer.GetSize() > 0) {
                        if (fast_native_post_skip &&
                            VideoCore::DirectBuffers::IsNativeOwnedAddress(buffer.base_address)) {
                            continue;
                        }
                        const u64 vb_bytes = VideoCore::DirectBuffers::ClampNativeGpuReadSize(
                            buffer.base_address, buffer.GetSize());
                        if (BbCeStats::Enabled()) {
                            BbCeStats::Check(BbCeStats::Vertex, buffer.base_address, vb_bytes);
                        }
                        note_stage_b_read(buffer.base_address, vb_bytes);
                    }
                }
            }
            if (is_indexed &&
                (!fast_native_post_skip || has_any_constram || BbCeStats::Enabled())) {
                const auto& regs = liverpool->regs;
                const u32 index_size =
                    regs.index_buffer_type.index_type == Gcn::IndexType::Index16 ? 2 : 4;
                const VAddr index_address =
                    regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size;
                const u64 index_bytes = u64(regs.num_indices) * index_size;
                if (BbCeStats::Enabled()) {
                    BbCeStats::Check(BbCeStats::Index, index_address, index_bytes);
                }
                if (!(fast_native_post_skip &&
                      VideoCore::DirectBuffers::IsNativeOwnedAddress(index_address))) {
                    note_stage_b_read(index_address, index_bytes);
                }
            }
        }
    } else if (pipeline && !pipeline->IsCompute()) {
        const auto* graphics = static_cast<const GraphicsPipeline*>(pipeline);
        if (const auto& fetch = graphics->GetFetchShader();
            fetch && fetch->attributes.size() <= vsharps.capacity()) {
            const PreparedVertexInputs* ready =
                used_prepared && used_prepared->vertex.valid &&
                        instance.IsVertexInputDynamicState() &&
                        fetch->attributes.size() == used_prepared->vertex.count &&
                        !FrameCapture::Active() && !BbCeStats::Enabled() &&
                        !BbToggle::Disabled(BbToggle::PreparedResources)
                    ? &used_prepared->vertex
                    : nullptr;
            if (ready) {
                if (!fast_native_post_skip || has_any_constram) {
                    for (u32 i = 0; i < ready->num_ranges; ++i) {
                        const auto& r = ready->ranges[i];
                        if (fast_native_post_skip &&
                            VideoCore::DirectBuffers::IsNativeOwnedAddress(r.base)) {
                            continue;
                        }
                        note_stage_b_read(r.base, r.end - r.base);
                    }
                }
            } else {
                const auto* fast_vs = pipeline_cache.PeekFastVsharps(graphics);
                if (fast_vs && fast_vs->size() == fetch->attributes.size()) {
                    active_vsharps = fast_vs;
                } else {
                    const auto& vs = graphics->GetStage(Shader::SwStage::Vertex);
                    const auto vs_ud = vs.UserData();
                    for (const auto& attrib : fetch->attributes) {
                        vsharps.push_back(attrib.GetSharpDirect(vs_ud));
                    }
                }
                if (!fast_native_post_skip || has_any_constram || BbCeStats::Enabled()) {
                    for (const auto& buffer : *active_vsharps) {
                        if (buffer.base_address != 0 && buffer.GetSize() > 0) {
                            if (fast_native_post_skip &&
                                VideoCore::DirectBuffers::IsNativeOwnedAddress(
                                    buffer.base_address)) {
                                continue;
                            }
                            const u64 vb_bytes = VideoCore::DirectBuffers::ClampNativeGpuReadSize(
                                buffer.base_address, buffer.GetSize());
                            if (BbCeStats::Enabled()) {
                                BbCeStats::Check(BbCeStats::Vertex, buffer.base_address, vb_bytes);
                            }
                            note_stage_b_read(buffer.base_address, vb_bytes);
                        }
                    }
                }
            }
        }
        if (is_indexed && (!fast_native_post_skip || has_any_constram || BbCeStats::Enabled())) {
            const auto& regs = liverpool->regs;
            const u32 index_size =
                regs.index_buffer_type.index_type == Gcn::IndexType::Index16 ? 2 : 4;
            const VAddr index_address =
                regs.index_base_address.Address<VAddr>() + u64(index_offset) * index_size;
            const u64 index_bytes = u64(regs.num_indices) * index_size;
            if (BbCeStats::Enabled()) {
                BbCeStats::Check(BbCeStats::Index, index_address, index_bytes);
            }
            if (!(fast_native_post_skip &&
                  VideoCore::DirectBuffers::IsNativeOwnedAddress(index_address))) {
                note_stage_b_read(index_address, index_bytes);
            }
        }
    }
    const u32 vsc = static_cast<u32>(active_vsharps->size());
    const bool can_cache_vs = !verify && vsc > 0u && vsc <= stage_a_last_vsharps.size();
    const bool reuse_vsharps =
        can_cache_vs && stage_a_last_num_vsharps == vsc &&
        std::memcmp(active_vsharps->data(), stage_a_last_vsharps.data(),
                    vsc * sizeof(Gcn::Buffer)) == 0;
    if (can_cache_vs && !reuse_vsharps) {
        std::memcpy(stage_a_last_vsharps.data(), active_vsharps->data(),
                    vsc * sizeof(Gcn::Buffer));
        stage_a_last_num_vsharps = vsc;
        stage_a_last_vsharps_gen = 0u;
    } else if (!can_cache_vs && vsc > 0u) {
        stage_a_last_num_vsharps = ~0u;
        stage_a_last_vsharps_gen = 0u;
    }
    if (!reuse_vsharps) {
        size += AlignPacket(vsc * u32(sizeof(Gcn::Buffer)));
    }
    const PipeRtMeta cur_rt_meta{
        .cb_extent = liverpool->last_cb_extent,
        .db_extent = liverpool->last_db_extent,
        .cb_uid = liverpool->last_cb_uid,
        .db_uid = liverpool->last_db_uid,
        .uid_pad = 0,
    };
    const bool has_rt_meta =
        verify || !stage_a_rt_meta_valid ||
        std::memcmp(&cur_rt_meta, &stage_a_last_rt_meta, sizeof(PipeRtMeta)) != 0;
    if (has_rt_meta) {
        stage_a_last_rt_meta = cur_rt_meta;
        stage_a_rt_meta_valid = true;
        size += AlignPacket(sizeof(PipeRtMeta));
    }
    if (verify) {
        size += sizeof(Gcn::Regs);
    }

    u8* out = draw_pipe->Begin(size);
    u8* const start = out;
    auto& packet = *reinterpret_cast<DrawPacket*>(out);
    packet.kind = cs         ? (indirect ? PacketKind::IndirectDispatch : PacketKind::Dispatch)
                  : indirect ? PacketKind::Indirect
                  : pipeline ? PacketKind::Draw
                             : PacketKind::Special;
    packet.occ_handoff = occ_handoff;
    packet.gbuf_bucket = gbuf_bucket;
    packet.pad0 = 0u;
    packet.pipeline = pipeline;
    packet.prepared = used_prepared;
    packet.index_offset = index_offset;
    packet.is_indexed = is_indexed;
    packet.regs_reset = static_cast<u8>((dirty.reset ? 1u : 0u) |
                                        (has_rt_meta ? DrawPacket::kHasRtMeta : 0u) |
                                        (reuse_vsharps ? DrawPacket::kReusePrevVsharps : 0u) |
                                        (compact_desc ? DrawPacket::kCompactStageBDesc : 0u));
    packet.num_blocks = static_cast<u16>(num_blocks);
    packet.num_stages = num_stages;
    packet.verify = verify;
    packet.stage_b_mask[0] = sb_mask0;
    packet.stage_b_mask[1] = sb_mask1;
    packet.ring_end = constant_ring ? constant_ring->Position() : 0;
    packet.num_vsharps = vsc;
    packet.worker = ~0u;
    packet.worker_ring_end = 0;
    packet.rs_id = pkt_rs_id;
    packet.bs_id = pkt_bs_id;
    packet.ds_id = pkt_ds_id;
    packet.pad_ds = 0u;
    out += sizeof(DrawPacket);
    if (compact_desc) {
        u64 m0 = sb_mask0;
        while (m0 != 0ULL) {
            const u32 bit = static_cast<u32>(std::countr_zero(m0));
            m0 &= (m0 - 1ULL);
            std::memcpy(out,
                        liverpool->regs.reg_array.data() + Gcn::RegDirty::StageBChunkWordOffset(bit),
                        Gcn::RegDirty::StageBChunkWords * sizeof(u32));
            out += Gcn::RegDirty::StageBChunkWords * sizeof(u32);
        }
        u64 m1 = sb_mask1;
        while (m1 != 0ULL) {
            const u32 bit = 64u + static_cast<u32>(std::countr_zero(m1));
            m1 &= (m1 - 1ULL);
            std::memcpy(out,
                        liverpool->regs.reg_array.data() + Gcn::RegDirty::StageBChunkWordOffset(bit),
                        Gcn::RegDirty::StageBChunkWords * sizeof(u32));
            out += Gcn::RegDirty::StageBChunkWords * sizeof(u32);
        }
    } else {
        std::memcpy(out, blocks.data(), num_blocks * sizeof(u16));
        out += AlignPacket(num_blocks * sizeof(u16));
        for (u32 i = 0; i < num_blocks; ++i) {
            std::memcpy(out,
                        liverpool->regs.reg_array.data() + blocks[i] * Gcn::RegDirty::BlockWords,
                        Gcn::RegDirty::BlockWords * sizeof(u32));
            out += Gcn::RegDirty::BlockWords * sizeof(u32);
        }
    }
    u32 stage_index = 0;
    for (const auto* stage : stages) {
        if (!stage) {
            continue;
        }
        const u32 cur_slot = stage_index++;
        const BatchedLightStageOverride* st_ovr =
            (batch_override && cur_slot < batch_override->stages.size())
                ? &batch_override->stages[cur_slot]
                : nullptr;
        const VAddr st_pgm_base = st_ovr ? st_ovr->pgm_base : stage->pgm_base;
        const std::span<const u32> st_ud =
            st_ovr ? st_ovr->user_data : std::span<const u32>{stage->user_data};
        const std::span<const u32> st_flat =
            st_ovr ? st_ovr->flattened_ud_buf : std::span<const u32>{stage->flattened_ud_buf};
        const auto& ring = rings[cur_slot];
        const u32 pad_flags = cur_slot < stage_ud_flags.size()
                                  ? stage_ud_flags[cur_slot]
                                  : ((!Shader::flat_buf_replay && st_flat.size() >= st_ud.size())
                                         ? PacketStage::kSharedUdFlat
                                         : 0u);
        auto& header = *reinterpret_cast<PacketStage*>(out);
        header = {stage,
                  st_pgm_base,
                  static_cast<u32>(st_ud.size()),
                  static_cast<u32>(st_flat.size()),
                  static_cast<u32>(ring.size()),
                  pad_flags};
        out += sizeof(PacketStage);
        if (!ring.empty()) {
            std::memcpy(out, ring.data(), ring.size() * sizeof(RingBinding));
            out += ring.size() * sizeof(RingBinding);
        }
        if ((pad_flags & PacketStage::kReusePrevStageUd) == 0u) {
            if (pad_flags & PacketStage::kSharedUdFlat) {
                if (!st_flat.empty()) {
                    std::memcpy(out, st_flat.data(), st_flat.size_bytes());
                }
                out += AlignPacket(u32(st_flat.size()) * sizeof(u32));
            } else {
                if (!st_ud.empty()) {
                    std::memcpy(out, st_ud.data(), st_ud.size_bytes());
                }
                if (!st_flat.empty()) {
                    std::memcpy(out + st_ud.size_bytes(), st_flat.data(), st_flat.size_bytes());
                }
                out += AlignPacket(u32(st_ud.size() + st_flat.size()) * sizeof(u32));
            }
        }
    }
    if (cs) {
        std::memcpy(out, cs, sizeof(Gcn::ComputeProgram));
        out += AlignPacket(sizeof(Gcn::ComputeProgram));
    }
    if (indirect) {
        std::memcpy(out, indirect, sizeof(IndirectDraw));
        out += AlignPacket(sizeof(IndirectDraw));
    }
    if (!reuse_vsharps && vsc > 0u) {
        std::memcpy(out, active_vsharps->data(), vsc * sizeof(Gcn::Buffer));
        out += AlignPacket(vsc * u32(sizeof(Gcn::Buffer)));
    }
    if (has_rt_meta) {
        std::memcpy(out, &cur_rt_meta, sizeof(PipeRtMeta));
        out += AlignPacket(sizeof(PipeRtMeta));
    }
    if (verify) {
        std::memcpy(out, &liverpool->regs, sizeof(Gcn::Regs));
        out += sizeof(Gcn::Regs);
    }
    // Stage 5 / Step P1: Normally invalidate `native_stage_a_pass` after any legacy HLE
    // `DrawPacket` (~0.3% of draws) so the next `NativeDraw` cleanly re-syncs pass state via
    // `BeginRenderPass`. When `BB_NATIVE_STREAM_MASK` explicitly disables `kNsBit_BeginRenderPass`
    // (bisecting pass-start vs steady-pass), arm `native_stage_a_pass` from this legacy draw so
    // subsequent draws in the same render pass still execute on `NativeStream`!
    if (bb_native_stream::Enabled() &&
        !bb_native_stream::SubEnabled(bb_native_stream::kNsBit_BeginRenderPass) && !cs &&
        !indirect && !verify && pipeline != nullptr) [[unlikely]] {
        const auto* gpipe = static_cast<const GraphicsPipeline*>(pipeline);
        const auto& regs = liverpool->regs;
        const auto& gkey = gpipe->GetGraphicsKey();
        const auto cur_cmode = regs.color_control.mode;
        const bool is_clear_draw = regs.depth_render_control.depth_clear_enable ||
                                   regs.depth_render_control.stencil_clear_enable;
        if (!is_clear_draw && (cur_cmode == Gcn::ColorControl::OperationMode::Normal ||
                               cur_cmode == Gcn::ColorControl::OperationMode::Disable)) {
            const bool skip_cb_bind = (cur_cmode == Gcn::ColorControl::OperationMode::Disable);
            const s32 num_cb_slots = std::bit_width(gkey.mrt_mask);
            u8 active_cb_mask = 0u;
            if (!skip_cb_bind) {
                for (s32 cb = 0; cb < num_cb_slots; ++cb) {
                    if ((gkey.mrt_mask & (1u << cb)) != 0u && regs.color_buffers[cb] &&
                        regs.color_target_mask.GetMask(cb) != 0u) {
                        active_cb_mask |= static_cast<u8>(1u << cb);
                    }
                }
            }
            const bool want_depth =
                (regs.depth_control.depth_enable && regs.depth_buffer.DepthValid()) ||
                (regs.depth_control.stencil_enable && regs.depth_buffer.StencilValid());
            const bool want_cb0_hint =
                (active_cb_mask == 0u) && want_depth && bool(regs.color_buffers[0]);
            native_stage_a_pass.valid = true;
            native_stage_a_pass.has_dyn = false;
            native_stage_a_pass.cb_mask = regs.color_target_mask.raw & regs.color_shader_mask.raw;
            native_stage_a_pass.mrt_mask = gkey.mrt_mask;
            native_stage_a_pass.color_mode = u32(cur_cmode);
            native_stage_a_pass.msaa_samples = u32(regs.aa_config.msaa_num_samples);
            native_stage_a_pass.depth_write = bool(regs.depth_control.depth_write_enable);
            native_stage_a_pass.writes_stencil = regs.WritesStencil();
            native_stage_a_pass.depth_valid = regs.depth_buffer.DepthValid();
            native_stage_a_pass.stencil_valid = regs.depth_buffer.StencilValid();
            native_stage_a_pass.cb_uid = liverpool->last_cb_uid;
            native_stage_a_pass.db_uid = liverpool->last_db_uid;
            native_stage_a_pass.active_cb_mask = active_cb_mask;
            native_stage_a_pass.want_depth = want_depth;
            native_stage_a_pass.want_cb0_hint = want_cb0_hint;
            native_stage_a_pass.db_extent_raw = liverpool->last_db_extent.raw;
            std::memcpy(native_stage_a_pass.cb_extent_raw.data(),
                        liverpool->last_cb_extent.data(),
                        sizeof(native_stage_a_pass.cb_extent_raw));
            native_stage_a_pass.last_non_shader_epoch =
                batch_override ? 0u : liverpool->pso_non_shader_epoch;
            native_stage_a_pass.targets_sig = ComputeNativeTargetsSig(
                regs, liverpool->last_cb_extent.data(), liverpool->last_cb_uid.data(),
                liverpool->last_db_extent, liverpool->last_db_uid, active_cb_mask, want_depth,
                want_cb0_hint);
        } else {
            native_stage_a_pass.valid = false;
            native_stage_a_pass.has_dyn = false;
        }
    } else {
        native_stage_a_pass.valid = false;
        native_stage_a_pass.has_dyn = false;
    }
    dirty.Clear();
    draw_pipe->Commit(static_cast<u32>(out - start), resolve);
    PrintPipeStats();
}

void Rasterizer::RetireSubmission() {
    if (!OnStageA()) {
        return;
    }
    // Note: Do NOT flush `VsmShadowMemo` on per-DCB `RetireSubmission()`! Bloodborne splits each
    // local VSM shadow face across `[Clear DCB, Worker 0..3 DCBs]` inside a single
    // `GfxContext_ExecuteCommandLists_Batch` submission; `VsmShadowMemo` deep-copies all stage
    // user-data/vsharps/regs and holds zero pointers into `work.dcb` or `PreparedDraw`, and is
    // always flushed atomically on face end, non-VSM draws, `Flip`, `DrainDrawPipe`, and
    // `OnGraphicsEmpty` / `SignalDecodedFrames`.
    if (!draw_pipe) {
        if (unified_pipe) {
            FlushLightTileBatches();
            FlushVfxUiBatches();
            if (constant_ring) {
                constant_ring->FlushIfTickAdvanced();
            }
        }
        return;
    }
    FlushLightTileBatches();
    FlushVfxUiBatches();
    FlushStageAReadCoalescer();
    while (!pipe_keepalive.empty() && draw_pipe->Reached(pipe_keepalive.front().first)) {
        pipe_keepalive.pop_front();
    }
    if (!draw_pipe->Idle()) {
        pipe_keepalive.emplace_back(draw_pipe->Head(), draw_prep->KeepCurrent());
    }
}

namespace {
bool IsPassPreservingTask(Rasterizer::OrderedTask task) noexcept {
    return task == &BbCp::Tasks::DirectVkCopyBatchTask ||
           task == &BbCp::Tasks::DirectVkReleaseLabelsBatchTask ||
           task == &BbCp::Tasks::DirectVkReleaseU32LabelsBatchTask ||
           task == &BbCp::Tasks::DirectVkTimestampQueryTask ||
           task == &BbCp::Tasks::EventWriteEopTask ||
           task == &BbCp::Tasks::WriteDataTask ||
           task == &BbCp::Tasks::DirectVkClusteredLightBindTask;
}
} // namespace

bool Rasterizer::RunInOrder(OrderedTask task, const void* data, u32 size, u64 toggle,
                            bool reads_guest_memory) {
    if (!UseDrawPipe() || BbToggle::Disabled(toggle)) {
        if (UseUnifiedPipe() && OnStageA()) {
            if (HasPendingVsmShadowWork() && task != &BbCp::Tasks::DirectVkCopyBatchTask &&
                task != &Rasterizer::ProcessDirectTextureEventsTask) {
                if (vsm_shadow_memo->TryDeferMetaTask(*this, task, data, size)) {
                    return false;
                }
                FlushVsmShadowMemo("run_in_order_u");
            }
            if (HasPendingLightTiles() &&
                !LightTileBatcher::IsBatchSafeCpuConstantCopyTask(task, data, size)) {
                light_tile_batcher->NoteTaskFlush();
                FlushLightTileBatches();
            }
            if (HasPendingVfxUiBatches() && !VfxUiBatcher::IsBatchSafeTask(task, data, size)) {
                vfx_ui_batcher->NoteTaskFlush();
                FlushVfxUiBatches();
            }
            if (vsm_blur_batcher) {
                const bool is_benign_meta_task =
                    task == &BbCp::Tasks::DirectVkCopyBatchTask ||
                    task == &BbCp::Tasks::DirectVkReleaseLabelsBatchTask ||
                    task == &BbCp::Tasks::DirectVkReleaseU32LabelsBatchTask ||
                    task == &BbCp::Tasks::DirectVkTimestampQueryTask ||
                    task == &BbCp::Tasks::EventWriteEopTask ||
                    task == &BbCp::Tasks::EventWriteEosTask ||
                    task == &BbCp::Tasks::WriteDataTask ||
                    task == &BbCp::Tasks::DirectVkFillTask ||
                    task == &BbCp::Tasks::DirectVkOcclusionQueryTask ||
                    task == &BbCp::Tasks::DirectVkClusteredLightBindTask;
                if (vsm_blur_batcher->HasDeferredCopy() && !is_benign_meta_task) [[unlikely]] {
                    FlushDeferredVsmCopy();
                }
                if (vsm_blur_batcher->HasPendingCopyBacks() && !is_benign_meta_task &&
                    task != &BbCp::Tasks::DirectVkCopyTextureRegionTask &&
                    task != &BbCp::Tasks::DirectVkClearColorTask &&
                    task != &BbCp::Tasks::DirectVkClearDepthStencilTask &&
                    task != &BbCp::Tasks::DirectVkDecompressDepthTask &&
                    task != &BbCp::Tasks::DirectVkLocalShadowStaticOpTask &&
                    task != &BbCp::Tasks::DirectVkShadowMdiDrawTask &&
                    task != &BbCp::Tasks::DirectVkGbufMdiDrawTask &&
                    task != &BbCp::Tasks::DirectVkSkinGbufMdiDrawTask &&
                    task != &BbCp::Tasks::DirectVkSkinVelMdiDrawTask) [[unlikely]] {
                    FlushVsmBlurCopyBacks();
                }
            }
            const bool is_pass_preserving_task = IsPassPreservingTask(task);
            const bool was_rendering = scheduler.IsRendering();
            const u64 pre_desc_epoch = scheduler.DescriptorStateEpoch();
            {
                BB_SECTION(Task);
                buffer_cache.NewPacket();
                task(*this, static_cast<const u8*>(data));
            }
            if (!is_pass_preserving_task) {
                native_stage_a_pass.valid = false;
                native_stage_a_pass.has_dyn = false;
                if (native_consumer) {
                    native_consumer->InvalidatePass();
                }
            } else if ((was_rendering && !scheduler.IsRendering()) ||
                       scheduler.DescriptorStateEpoch() != pre_desc_epoch) {
                native_stage_a_pass.valid = false;
                if (native_consumer) {
                    native_consumer->InvalidatePassKeepDyn();
                }
            }
            if (constant_ring) {
                constant_ring->FlushIfTickAdvanced();
            }
            return false;
        }
        DrainDrawPipe(DrawPipe::ReasonRasterizer);
        BB_SECTION(Task);
        task(*this, static_cast<const u8*>(data));
        return false;
    }
    if (HasPendingVsmShadowWork() && OnStageA() &&
        task != &BbCp::Tasks::DirectVkCopyBatchTask &&
        task != &Rasterizer::ProcessDirectTextureEventsTask) {
        if (vsm_shadow_memo->TryDeferMetaTask(*this, task, data, size)) {
            return false;
        }
        const char* flush_reason = "run_in_order_other";
        if (task == &BbCp::Tasks::DirectVkFillTask) flush_reason = "rio_fill";
        else if (task == &BbCp::Tasks::DirectVkClearColorTask) flush_reason = "rio_clr_col";
        else if (task == &BbCp::Tasks::DirectVkClearDepthStencilTask) flush_reason = "rio_clr_dep";
        else if (task == &BbCp::Tasks::DirectVkDecompressDepthTask) flush_reason = "rio_decomp";
        else if (task == &BbCp::Tasks::DirectVkEliminateFastClearTask) flush_reason = "rio_elim_fc";
        else if (task == &BbCp::Tasks::DirectVkResolveColorTask) flush_reason = "rio_resolve";
        else if (task == &BbCp::Tasks::DirectVkUploadTextureTask) flush_reason = "rio_upload";
        else if (task == &BbCp::Tasks::DirectVkOcclusionQueryTask) flush_reason = "rio_occ";
        else if (task == &BbCp::Tasks::WriteDataTask) flush_reason = "rio_writedata";
        else if (task == &BbCp::Tasks::DmaDataTask) flush_reason = "rio_dma";
        else if (task == &BbCp::Tasks::MemSemaphoreSignalTask) flush_reason = "rio_memsem";
        else if (task == &Rasterizer::NoteCommandWriteTask) flush_reason = "rio_cmdwrite";
        FlushVsmShadowMemo(flush_reason);
    }
    if (HasPendingLightTiles() && OnStageA() &&
        !LightTileBatcher::IsBatchSafeCpuConstantCopyTask(task, data, size)) {
        light_tile_batcher->NoteTaskFlush();
        FlushLightTileBatches();
    }
    if (HasPendingVfxUiBatches() && OnStageA() &&
        !VfxUiBatcher::IsBatchSafeTask(task, data, size)) {
        vfx_ui_batcher->NoteTaskFlush();
        FlushVfxUiBatches();
    }
    if (reads_guest_memory) {
        untracked_reads_packet = draw_pipe->NextPacket();
    }
    const bool is_pass_preserving_task = IsPassPreservingTask(task);
    const u32 total = sizeof(TaskPacket) + AlignPacket(size);
    u8* out = draw_pipe->Begin(total);
    *reinterpret_cast<TaskPacket*>(out) = {PacketKind::Task, is_pass_preserving_task ? u8(1) : u8(0),
                                           size, task};
    std::memcpy(out + sizeof(TaskPacket), data, size);
    // Stage 5 / Step 2: Pass-preserving label/timestamp/copy tasks never modify Gcn::Regs dynamic
    // state and almost never break the active render pass; Stage B guards unexpected pass closes
    // via `InvalidatePassKeepDyn()`.
    if (!is_pass_preserving_task) {
        native_stage_a_pass.valid = false;
        native_stage_a_pass.has_dyn = false;
    }
    draw_pipe->Commit(total);
    return true;
}

namespace {
// BB_SECTIONS: ordered tasks by function (cycles, count), stage B only.
constexpr std::size_t TaskKinds = 64;
std::array<void*, TaskKinds> task_kinds{};
std::array<u64, TaskKinds> task_cycles{}, task_counts{};
u64 task_overflow_cycles = 0;
u64 task_overflow_counts = 0;
} // namespace

bool Rasterizer::NextPipePacketIsBufferCopyBatch() const noexcept {
    if (!DrawPipe::OnStageB() || !draw_pipe) {
        return false;
    }
    u32 next_sz = 0;
    const u8* next_pkt = draw_pipe->PeekNext(next_sz);
    if (!next_pkt || next_sz < sizeof(TaskPacket)) {
        return false;
    }
    if (*reinterpret_cast<const PacketKind*>(next_pkt) != PacketKind::Task) {
        return false;
    }
    const auto& task = *reinterpret_cast<const TaskPacket*>(next_pkt);
    return task.task == &BbCp::Tasks::DirectVkCopyBatchTask;
}

bool Rasterizer::NextPipePacketIsTextureRegionCopy() const noexcept {
    if (!DrawPipe::OnStageB() || !draw_pipe) {
        return false;
    }
    u32 next_sz = 0;
    const u8* next_pkt = draw_pipe->PeekNext(next_sz);
    if (!next_pkt || next_sz < sizeof(TaskPacket)) {
        return false;
    }
    if (*reinterpret_cast<const PacketKind*>(next_pkt) != PacketKind::Task) {
        return false;
    }
    const auto& task = *reinterpret_cast<const TaskPacket*>(next_pkt);
    return task.task == &BbCp::Tasks::DirectVkCopyTextureRegionTask;
}

void Rasterizer::RunDrawPacket(void* context, const u8* data, u32 size) {
    BB_SECTION(Packet);
    auto& self = *static_cast<Rasterizer*>(context);
    // The tick the packet ended in (a constant RAM dump over what it reads in place must wait
    // for that tick: WaitForPendingReads -> WaitForInPlaceReads, only active with GuestInPlace).
    static const bool guest_in_place = VideoCore::GuestInPlace();
    struct TickNote {
        Rasterizer& self;
        u64 packet;
        ~TickNote() {
            if (guest_in_place) [[unlikely]] {
                auto& entry = (*self.packet_ticks)[packet & 0xFFFF];
                entry.tick.store(self.scheduler.CurrentTick(), std::memory_order_relaxed);
                entry.packet.store(packet, std::memory_order_release);
            }
        }
    } tick_note{self, guest_in_place ? self.draw_pipe->RunningPacket() : 0};
    if (*reinterpret_cast<const PacketKind*>(data) == PacketKind::Task) {
        BB_SECTION(Task);
        BbSections::pipe_tasks.store(
            BbSections::pipe_tasks.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        self.buffer_cache.NewPacket();
        const auto& task = *reinterpret_cast<const TaskPacket*>(data);
        if (!self.pending_buf_copies.empty() &&
            task.task != &BbCp::Tasks::DirectVkCopyBatchTask) [[unlikely]] {
            self.FlushPendingBufferCopies();
        }
        if (!self.pending_tex_copies.empty() &&
            task.task != &BbCp::Tasks::DirectVkCopyTextureRegionTask) [[unlikely]] {
            self.FlushPendingTextureRegionCopies();
        }
        if (self.vsm_blur_batcher) {
            const bool is_benign_meta_task =
                task.task == &BbCp::Tasks::DirectVkCopyBatchTask ||
                task.task == &BbCp::Tasks::DirectVkReleaseLabelsBatchTask ||
                task.task == &BbCp::Tasks::DirectVkReleaseU32LabelsBatchTask ||
                task.task == &BbCp::Tasks::DirectVkTimestampQueryTask ||
                task.task == &BbCp::Tasks::EventWriteEopTask ||
                task.task == &BbCp::Tasks::EventWriteEosTask ||
                task.task == &BbCp::Tasks::WriteDataTask ||
                task.task == &BbCp::Tasks::DirectVkFillTask ||
                task.task == &BbCp::Tasks::DirectVkOcclusionQueryTask ||
                task.task == &BbCp::Tasks::DirectVkClusteredLightBindTask;
            if (self.vsm_blur_batcher->HasDeferredCopy() && !is_benign_meta_task) [[unlikely]] {
                self.FlushDeferredVsmCopy();
            }
            if (self.vsm_blur_batcher->HasPendingCopyBacks() && !is_benign_meta_task &&
                task.task != &BbCp::Tasks::DirectVkCopyTextureRegionTask &&
                task.task != &BbCp::Tasks::DirectVkClearColorTask &&
                task.task != &BbCp::Tasks::DirectVkClearDepthStencilTask &&
                task.task != &BbCp::Tasks::DirectVkDecompressDepthTask &&
                task.task != &BbCp::Tasks::DirectVkLocalShadowStaticOpTask &&
                task.task != &BbCp::Tasks::DirectVkShadowMdiDrawTask &&
                task.task != &BbCp::Tasks::DirectVkGbufMdiDrawTask &&
                task.task != &BbCp::Tasks::DirectVkSkinGbufMdiDrawTask &&
                task.task != &BbCp::Tasks::DirectVkSkinVelMdiDrawTask) [[unlikely]] {
                self.FlushVsmBlurCopyBacks();
            }
        }
        const bool was_rendering = self.scheduler.IsRendering();
        const u64 pre_desc_epoch = self.scheduler.DescriptorStateEpoch();
        const auto flush_ring_stamps = [&]() {
            if (self.native_consumer) {
                if (!task.preserves_pass) {
                    self.native_consumer->InvalidatePass();
                } else if ((was_rendering && !self.scheduler.IsRendering()) ||
                           self.scheduler.DescriptorStateEpoch() != pre_desc_epoch) [[unlikely]] {
                    self.native_consumer->InvalidatePassKeepDyn();
                }
            }
            if (self.constant_ring) {
                self.constant_ring->FlushIfTickAdvanced();
            }
            for (auto& wr : self.worker_rings) {
                wr->FlushIfTickAdvanced();
            }
        };
        if (BbSections::Enabled()) {
            const u64 t0 = __rdtsc();
            task.task(self, data + sizeof(TaskPacket));
            flush_ring_stamps();
            const u64 dt = __rdtsc() - t0;
            void* fn = reinterpret_cast<void*>(task.task);
            bool recorded = false;
            for (std::size_t k = 0; k < TaskKinds; ++k) {
                if (task_kinds[k] == fn || !task_kinds[k]) {
                    task_kinds[k] = fn;
                    task_cycles[k] += dt;
                    ++task_counts[k];
                    recorded = true;
                    break;
                }
            }
            if (!recorded) {
                task_overflow_cycles += dt;
                ++task_overflow_counts;
            }
            return;
        }
        task.task(self, data + sizeof(TaskPacket));
        flush_ring_stamps();
        return;
    }
    if (!self.pending_buf_copies.empty()) [[unlikely]] {
        self.FlushPendingBufferCopies();
    }
    if (!self.pending_tex_copies.empty()) [[unlikely]] {
        self.FlushPendingTextureRegionCopies();
    }
    if (*reinterpret_cast<const PacketKind*>(data) == PacketKind::NativeDraw) {
        const auto& npkt = *reinterpret_cast<const NativeDrawPacket*>(data);
        const u32* stream = reinterpret_cast<const u32*>(data + sizeof(NativeDrawPacket));
        self.native_consumer->ExecuteDrawStream(self, stream, npkt.stream_dwords,
                                                npkt.occ_handoff);
        self.packet_vsharps = {};
        if (self.constant_ring) {
            self.constant_ring->Stamp(npkt.ring_end);
        }
        for (u32 w = 0; w < self.worker_rings.size(); ++w) {
            if (npkt.worker == w) {
                self.worker_rings[w]->Stamp(npkt.worker_ring_end);
            } else {
                self.worker_rings[w]->FlushIfTickAdvanced();
            }
        }
        return;
    }
    const auto& packet = *reinterpret_cast<const DrawPacket*>(data);
    const u8* in = data + sizeof(DrawPacket);
    auto& regs = self.pipe_regs;
    const bool compact_desc = (packet.regs_reset & DrawPacket::kCompactStageBDesc) != 0u;
    const bool dyn_regs_touched =
        (packet.regs_reset & 1u) != 0u ||
        packet.rs_id != self.pipe_rs_id ||
        packet.ds_id != self.pipe_ds_id ||
        (compact_desc
             ? (((packet.stage_b_mask[0] & ~Gcn::RegDirty::kStageBDynIgnoreMask0) |
                 (packet.stage_b_mask[1] & ~Gcn::RegDirty::kStageBDynIgnoreMask1)) != 0ULL)
             : (packet.num_blocks != 0u));
    if (dyn_regs_touched) {
        ++self.pipe_dyn_reg_epoch;
    }
    bool vp_touched = (packet.regs_reset & 1u) != 0u ||
                      (compact_desc ? ((packet.stage_b_mask[0] &
                                        Gcn::RegDirty::kStageBVpUnaliasedMask0) != 0ULL)
                                    : (packet.num_blocks != 0u));
    const bool check_c33_vp =
        !vp_touched && compact_desc && ((packet.stage_b_mask[0] & (1ULL << 33u)) != 0ULL);
    const bool check_c64_vp =
        !vp_touched && compact_desc && ((packet.stage_b_mask[1] & 1ULL) != 0ULL);
    const u32 prev_vp0_xscale = check_c33_vp ? regs.reg_array[0xA10Fu] : 0u;
    const u32 prev_vte_ctrl = check_c64_vp ? regs.reg_array[0xA206u] : 0u;
    if (packet.regs_reset & 1u) {
        if (compact_desc) {
            regs.SetStageBDefaults();
        } else {
            regs.SetDefaults();
        }
    }
    if (compact_desc) {
        u64 m0 = packet.stage_b_mask[0];
        while (m0 != 0ULL) {
            const u32 bit = static_cast<u32>(std::countr_zero(m0));
            m0 &= (m0 - 1ULL);
            std::memcpy(regs.reg_array.data() + Gcn::RegDirty::StageBChunkWordOffset(bit), in,
                        Gcn::RegDirty::StageBChunkWords * sizeof(u32));
            in += Gcn::RegDirty::StageBChunkWords * sizeof(u32);
        }
        u64 m1 = packet.stage_b_mask[1];
        while (m1 != 0ULL) {
            const u32 bit = 64u + static_cast<u32>(std::countr_zero(m1));
            m1 &= (m1 - 1ULL);
            std::memcpy(regs.reg_array.data() + Gcn::RegDirty::StageBChunkWordOffset(bit), in,
                        Gcn::RegDirty::StageBChunkWords * sizeof(u32));
            in += Gcn::RegDirty::StageBChunkWords * sizeof(u32);
        }
    } else {
        const auto* blocks = reinterpret_cast<const u16*>(in);
        in += AlignPacket(packet.num_blocks * sizeof(u16));
        for (u32 i = 0; i < packet.num_blocks; ++i) {
            std::memcpy(regs.reg_array.data() + blocks[i] * Gcn::RegDirty::BlockWords, in,
                        Gcn::RegDirty::BlockWords * sizeof(u32));
            in += Gcn::RegDirty::BlockWords * sizeof(u32);
        }
    }
    if (vp_touched || (check_c33_vp && regs.reg_array[0xA10Fu] != prev_vp0_xscale) ||
        (check_c64_vp && regs.reg_array[0xA206u] != prev_vte_ctrl)) {
        ++self.pipe_vp_scissor_epoch;
    }
    self.pipe_rs_id = packet.rs_id;
    self.pipe_bs_id = packet.bs_id;
    self.pipe_ds_id = packet.ds_id;
    ASSERT(packet.num_stages <= Shader::Info::MaxUdSnapshots);
    for (u32 i = 0; i < packet.num_stages; ++i) {
        const auto& stage = *reinterpret_cast<const PacketStage*>(in);
        in += sizeof(PacketStage);
        self.ring_stages[i] = {stage.info, reinterpret_cast<const RingBinding*>(in),
                               stage.num_ring};
        in += stage.num_ring * sizeof(RingBinding);
        const bool shared_ud = (stage.pad & PacketStage::kSharedUdFlat) != 0u;
        const bool reuse_ud = (stage.pad & PacketStage::kReusePrevStageUd) != 0u;
        if (reuse_ud) {
            const u32* cached = self.stage_b_ud_cache[i].data();
            Shader::Info::ud_snapshots[i] = {stage.info, cached, stage.ud_size, cached,
                                             stage.flat_size, stage.pgm_base};
        } else {
            const auto* words = reinterpret_cast<const u32*>(in);
            const u32 words_count = shared_ud ? stage.flat_size : (stage.ud_size + stage.flat_size);
            in += AlignPacket(words_count * sizeof(u32));
            if (shared_ud && i < self.stage_b_ud_cache.size() &&
                stage.flat_size <= Rasterizer::kMaxCachedStageWords) {
                u32* cached = self.stage_b_ud_cache[i].data();
                if (stage.flat_size > 0u) {
                    std::memcpy(cached, words, stage.flat_size * sizeof(u32));
                }
                Shader::Info::ud_snapshots[i] = {stage.info, cached, stage.ud_size, cached,
                                                 stage.flat_size, stage.pgm_base};
            } else {
                Shader::Info::ud_snapshots[i] = {stage.info, words, stage.ud_size,
                                                 words + (shared_ud ? 0u : stage.ud_size),
                                                 stage.flat_size, stage.pgm_base};
            }
        }
    }
    Shader::Info::num_ud_snapshots = packet.num_stages;
    self.num_ring_stages = packet.num_stages;
    const Gcn::ComputeProgram* cs = nullptr;
    if (packet.kind == PacketKind::Dispatch || packet.kind == PacketKind::IndirectDispatch) {
        cs = reinterpret_cast<const Gcn::ComputeProgram*>(in);
        in += AlignPacket(sizeof(Gcn::ComputeProgram));
    }
    const IndirectDraw* indirect = nullptr;
    if (packet.kind == PacketKind::Indirect || packet.kind == PacketKind::IndirectDispatch) {
        indirect = reinterpret_cast<const IndirectDraw*>(in);
        in += AlignPacket(sizeof(IndirectDraw));
    }
    if (packet.regs_reset & DrawPacket::kReusePrevVsharps) {
        self.packet_vsharps = {self.stage_b_last_vsharps.data(), packet.num_vsharps};
    } else {
        const auto* vs_in = reinterpret_cast<const Gcn::Buffer*>(in);
        in += AlignPacket(u32(packet.num_vsharps * sizeof(Gcn::Buffer)));
        if (packet.num_vsharps > 0u && packet.num_vsharps <= self.stage_b_last_vsharps.size()) {
            std::memcpy(self.stage_b_last_vsharps.data(), vs_in,
                        packet.num_vsharps * sizeof(Gcn::Buffer));
            self.packet_vsharps = {self.stage_b_last_vsharps.data(), packet.num_vsharps};
        } else {
            self.packet_vsharps = {vs_in, packet.num_vsharps};
        }
    }
    if (packet.regs_reset & DrawPacket::kHasRtMeta) {
        const auto& rt = *reinterpret_cast<const PipeRtMeta*>(in);
        in += AlignPacket(sizeof(PipeRtMeta));
        self.pipe_cb_extent = rt.cb_extent;
        self.pipe_db_extent = rt.db_extent;
        self.pipe_cb_uid = rt.cb_uid;
        self.pipe_db_uid = rt.db_uid;
    }
    if (packet.verify) {
        // The resource tables the GPU thread walked must read the same now: else a write
        // still queued here (WriteData, DMA) changed them after that thread read them.
        static u32 flat_reports = 0;
        for (u32 i = 0; i < packet.num_stages && flat_reports < 32; ++i) {
            const auto& snapshot = Shader::Info::ud_snapshots[i];
            const auto& srt = snapshot.info->srt_info;
            // Stages the pipeline selection did not refresh (no user data) keep their tables.
            if (!srt.walker_func || snapshot.flat_size == 0 || snapshot.user_data_size == 0) {
                continue;
            }
            std::vector<u32> flat(snapshot.flat_size);
            std::memcpy(flat.data(), snapshot.user_data,
                        std::min(snapshot.user_data_size, snapshot.flat_size) * sizeof(u32));
            // Pointers in the tables may be stale by now: a fault only skips the check.
            sigjmp_buf recover;
            if (sigsetjmp(recover, 0)) {
                runtime_fault_recover = nullptr;
                continue;
            }
            runtime_fault_recover = &recover;
            srt.walker_func(snapshot.user_data, flat.data());
            runtime_fault_recover = nullptr;
            if (std::memcmp(flat.data(), snapshot.flat, snapshot.flat_size * sizeof(u32)) != 0) {
                u32 first = 0, count = 0;
                for (u32 w = 0; w < snapshot.flat_size; ++w) {
                    if (flat[w] != snapshot.flat[w]) {
                        first = count++ ? first : w;
                    }
                }
                std::printf("Draw pipe: resource tables of shader %016llx changed after the GPU "
                            "thread read them (%u of %u words, first %u: %#x -> %#x, user data "
                            "%u words)\n",
                            static_cast<unsigned long long>(snapshot.info->pgm_hash), count,
                            snapshot.flat_size, first, snapshot.flat[first], flat[first],
                            snapshot.user_data_size);
                ++flat_reports;
            }
        }
        const auto* live = reinterpret_cast<const Gcn::Regs*>(in);
        in += sizeof(Gcn::Regs);
        static u32 reports = 0;
        for (u32 block = 0; block < Gcn::RegDirty::NumBlocks && reports < 32; ++block) {
            const u32 at = block * Gcn::RegDirty::BlockWords;
            if (std::memcmp(regs.reg_array.data() + at, live->reg_array.data() + at,
                            Gcn::RegDirty::BlockWords * sizeof(u32)) != 0) {
                for (u32 w = at; w < at + Gcn::RegDirty::BlockWords; ++w) {
                    if (regs.reg_array[w] != live->reg_array[w]) {
                        std::printf("Draw pipe: register copy differs at word %#x (%#x vs %#x)\n",
                                    w, regs.reg_array[w], live->reg_array[w]);
                        ++reports;
                        break;
                    }
                }
            }
        }
    }
    ASSERT(static_cast<u32>(in - data) == size);
    stage_regs = &regs;
    if (packet.kind == PacketKind::Special) {
        // A draw FilterDraw handles (fast clear elimination, resolve, depth copy, skip).
        FrameCapture::Poll();
        self.scheduler.PopPendingOperations();
        self.FilterDraw();
    } else if (cs) {
        stage_cs = cs;
        const auto* pipeline = static_cast<const ComputePipeline*>(packet.pipeline);
        if (indirect) {
            self.DispatchIndirectRecord(pipeline, indirect->args, indirect->stride);
        } else {
            self.DispatchRecord(pipeline);
        }
        stage_cs = nullptr;
    } else if (indirect) {
        self.DrawIndirectRecord(static_cast<const GraphicsPipeline*>(packet.pipeline),
                                packet.is_indexed, *indirect);
    } else {
        self.DrawRecord(static_cast<const GraphicsPipeline*>(packet.pipeline), packet.prepared,
                        packet.is_indexed, packet.index_offset, packet.occ_handoff,
                        packet.gbuf_bucket);
    }
    if (self.native_consumer) {
        self.native_consumer->OnLegacyDraw(packet.kind == PacketKind::Draw);
    }
    Shader::Info::num_ud_snapshots = 0;
    self.num_ring_stages = 0;
    self.packet_vsharps = {};
    if (self.constant_ring) {
        self.constant_ring->Stamp(packet.ring_end);
    }
    for (u32 w = 0; w < self.worker_rings.size(); ++w) {
        if (packet.worker == w) {
            self.worker_rings[w]->Stamp(packet.worker_ring_end);
        } else {
            self.worker_rings[w]->FlushIfTickAdvanced();
        }
    }
}

void Rasterizer::ResolvePacket(void* context, u8* data, u32, u64 number, u32 worker) {
    auto& self = *static_cast<Rasterizer*>(context);
    const bool is_native_draw = (*reinterpret_cast<const PacketKind*>(data) == PacketKind::NativeDraw);
    auto& ring = *self.worker_rings[worker];
    const u64 alignment = std::max<u64>(self.instance.StorageMinAlignment(),
                                        self.instance.UniformMinAlignment());
    static const bool precise_readbacks =
        EmulatorSettings.GetReadbacksMode() == GpuReadbacksMode::Precise;
    const bool fast_cue_resolve =
        StageARingBypass() && !precise_readbacks && !VideoCore::BufferCache::LayerActive();

    struct ResolveRingMemo {
        VAddr key_addr = 0;
        u32 size = 0;
        u32 offset = 0;
        u64 hash = 0;
        u64 frame = ~0ull;
        u64 cue_epoch = 0;
        u64 cue_stamp = 0;
        u64 start_pos = 0;
        bool hash_valid = false;
    };
    static constexpr size_t kResolveMemoSize = 4096;
    using ResolveMemoArray = std::array<ResolveRingMemo, kResolveMemoSize>;
    thread_local std::unique_ptr<ResolveMemoArray> tls_resolve_memo_ptr;
    if (!tls_resolve_memo_ptr) [[unlikely]] {
        tls_resolve_memo_ptr = std::make_unique<ResolveMemoArray>();
    }
    auto& tls_memo = *tls_resolve_memo_ptr;
    const u64 cur_frame = BbStats::frame_number.load(std::memory_order_relaxed);
    const u64 max_memo_age = ConstantRing::GetMemoGuardBytes();
    VAddr cue_base = 0;
    VAddr cue_end = 0;
    VideoCore::DirectBuffers::GetTransientCueHeapBounds(cue_base, cue_end);
    const u64 cur_inv_gen = self.buffer_cache.TransientInvalidateGen();
    // Zero-`XXH3` `cueHeap` stamp memo within the same submission + content-exact `XXH3_64bits`
    // memo for persistent guest CBs, bounded strictly by `ConstantRing::MemoGuardBytes`.
    const auto copy_memoized = [&](VAddr key_addr, const void* src_ptr, u64 size,
                                   RingBinding& binding, bool& used_ring_out,
                                   bool is_cue = false, u64 cue_epoch = 0ULL,
                                   u64* out_mhash = nullptr, bool* out_mhash_ok = nullptr) {
        if (!precise_readbacks && size >= 16 && size <= 4096) {
            const size_t slot =
                ((key_addr >> 5) ^ (size << 3) ^ (key_addr >> 16)) & (kResolveMemoSize - 1);
            auto& memo = tls_memo[slot];
            const u64 cur_pos = ring.Position();
            const u64 stamp =
                (is_cue && cue_epoch != 0ULL)
                    ? VideoCore::DirectBuffers::ComputeTransientCueStampFast(key_addr, size,
                                                                             cue_base, cue_end)
                    : 0ULL;
            if (stamp != 0ULL && memo.key_addr == key_addr && memo.size == size &&
                memo.cue_epoch == cue_epoch && memo.cue_stamp == stamp &&
                cur_pos >= memo.start_pos && (cur_pos - memo.start_pos) < max_memo_age) [[likely]] {
                binding.offset = memo.offset;
                binding.ring = 1 + worker;
                used_ring_out = true;
                if (out_mhash && out_mhash_ok) {
                    *out_mhash = XXH3_64bits(src_ptr, size);
                    *out_mhash_ok = true;
                }
                return true;
            }
            u64 h = 0;
            bool h_valid = false;
            if (stamp == 0ULL) {
                h = XXH3_64bits(src_ptr, size);
                h_valid = true;
                if (memo.hash_valid && memo.frame == cur_frame && memo.key_addr == key_addr &&
                    memo.size == size && memo.hash == h && cur_pos >= memo.start_pos &&
                    (cur_pos - memo.start_pos) < max_memo_age) {
                    memo.cue_epoch = cue_epoch;
                    memo.cue_stamp = stamp;
                    binding.offset = memo.offset;
                    binding.ring = 1 + worker;
                    used_ring_out = true;
                    if (out_mhash && out_mhash_ok) {
                        *out_mhash = h;
                        *out_mhash_ok = true;
                    }
                    return true;
                }
            }
            const auto offset = ring.Allocate(size, alignment);
            if (!offset) {
                if (BbCp::Diagnostics::DcbStatsEnabled()) [[unlikely]] {
                    BbCp::Diagnostics::NoteStageBBufAudit(8u, size);
                }
                binding.offset = RingNotCopied;
                return false;
            }
            std::memcpy(ring.Data(*offset), src_ptr, size);
            ring.Flush(*offset, size);
            if (out_mhash && out_mhash_ok) {
                *out_mhash = h_valid ? h : XXH3_64bits(src_ptr, size);
                *out_mhash_ok = true;
            }
            memo.key_addr = key_addr;
            memo.size = static_cast<u32>(size);
            memo.offset = static_cast<u32>(*offset);
            memo.hash = h;
            memo.frame = cur_frame;
            memo.cue_epoch = cue_epoch;
            memo.cue_stamp = stamp;
            memo.start_pos = ring.Position() - size;
            memo.hash_valid = h_valid;
            binding.offset = *offset;
            binding.ring = 1 + worker;
            used_ring_out = true;
            return true;
        }
        if (const auto offset = ring.Allocate(size, alignment)) {
            std::memcpy(ring.Data(*offset), src_ptr, size);
            ring.Flush(*offset, size);
            if (out_mhash && out_mhash_ok) {
                *out_mhash = XXH3_64bits(src_ptr, size);
                *out_mhash_ok = true;
            }
            binding.offset = *offset;
            binding.ring = 1 + worker;
            used_ring_out = true;
            return true;
        }
        if (BbCp::Diagnostics::DcbStatsEnabled()) [[unlikely]] {
            BbCp::Diagnostics::NoteStageBBufAudit(8u, size);
        }
        binding.offset = RingNotCopied;
        return false;
    };

    const bool cue_gpu_modified = VideoCore::DirectBuffers::IsCueHeapEverGpuModified();
    const bool cue_has_const_ram =
        cue_end > cue_base && self.buffer_cache.HasAnyConstRam() &&
        self.buffer_cache.IsConstRamRange(cue_base, cue_end - cue_base);
    bool used_ring = false;

    if (is_native_draw) {
        auto& npkt = *reinterpret_cast<NativeDrawPacket*>(data);
        const u64 pkt_cue_epoch =
            (u64(npkt.subm_seq32) ^ (cur_inv_gen * 0xBF58476D1CE4E5B9ULL)) | 1ULL;
        u32* stream = reinterpret_cast<u32*>(data + sizeof(NativeDrawPacket));
        const u32 total_dw = npkt.stream_dwords;
        u32 pos = 0u;
        while (pos < total_dw) {
            bb_native_stream::CmdHeader hdr{};
            std::memcpy(&hdr, stream + pos, sizeof(hdr));
            if (hdr.size_dwords == 0u || pos + hdr.size_dwords > total_dw) [[unlikely]] {
                break;
            }
            if (static_cast<bb_native_stream::CmdOp>(hdr.op) ==
                bb_native_stream::CmdOp::BindStageResources) {
                bb_native_stream::BindStageResourcesHeader bh{};
                std::memcpy(&bh, stream + pos + 1u, sizeof(bh));
                const u32 cb_off =
                    pos + 2u + u32(hdr.flags) + u32(bh.num_srvs) * 3u + u32(bh.num_samplers);
                u32* const hash_base = stream + cb_off + u32(bh.num_cbs) * 6u;
                u32 mhash_cursor = 0u;
                for (u32 j = 0; j < bh.num_cbs; ++j) {
                    u32* cb_words = stream + cb_off + j * 6u;
                    bb_native_stream::NativeConstBinding cb{};
                    std::memcpy(&cb, cb_words, sizeof(cb));
                    const bool has_mhash_slot =
                        (cb.flags & bb_native_stream::kNativeCbFlagMotionHash) != 0u;
                    const u32 mhash_slot = mhash_cursor;
                    if (has_mhash_slot) {
                        ++mhash_cursor;
                    }
                    if (cb.ring_offset != bb_native_stream::kNativeRingPending) {
                        continue;
                    }
                    const VAddr address = cb.gpu_va;
                    const u64 sz = cb.byte_size;
                    RingBinding tmp{};
                    tmp.address = address;
                    tmp.size = cb.byte_size;
                    tmp.offset = RingPending;
                    u64 mhash = 0ull;
                    bool mhash_ok = false;
                    bool copied_ok = false;
                    if (fast_cue_resolve && !cue_gpu_modified && !cue_has_const_ram &&
                        address >= cue_base && address < cue_end && (cue_end - address) >= sz) {
                        copied_ok = copy_memoized(address, reinterpret_cast<const void*>(address),
                                                  sz, tmp, used_ring, /*is_cue=*/true,
                                                  pkt_cue_epoch,
                                                  has_mhash_slot ? &mhash : nullptr,
                                                  has_mhash_slot ? &mhash_ok : nullptr);
                    } else {
                        static const bool n1_native_buf =
                            gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN1_NativeBuffers);
                        if (n1_native_buf &&
                            (VideoCore::DirectBuffers::IsNativeOwnedAddress(address) ||
                             VideoCore::DirectBuffers::OverlapsNativeOwnedRange(address, sz))) {
                            tmp.offset = RingNotCopied;
                        } else if (!self.buffer_cache.IsRegionGpuModified(address, sz) &&
                                   !self.PendingWriteOverlaps(address, sz) &&
                                   !VideoCore::BufferCache::LayerMirrored(address, sz)) {
                            uintptr_t mapped_end = 0;
                            if (fast_cue_resolve && StageAFastConst() &&
                                BbLookupMappedEnd(address, mapped_end) &&
                                sz <= (mapped_end - address)) {
                                copied_ok = copy_memoized(
                                    address, reinterpret_cast<const void*>(address), sz, tmp,
                                    used_ring, /*is_cue=*/false, 0ULL,
                                    has_mhash_slot ? &mhash : nullptr,
                                    has_mhash_slot ? &mhash_ok : nullptr);
                            } else if (const auto offset = ring.Allocate(sz, alignment)) {
                                if (has_mhash_slot && sz <= 640u) {
                                    alignas(16) u8 sparse_tmp[640];
                                    self.memory->CopySparseMemory(address, sparse_tmp, sz);
                                    std::memcpy(ring.Data(*offset), sparse_tmp, sz);
                                    mhash = XXH3_64bits(sparse_tmp, sz);
                                    mhash_ok = true;
                                } else {
                                    self.memory->CopySparseMemory(address, ring.Data(*offset), sz);
                                }
                                ring.Flush(*offset, sz);
                                tmp.offset = *offset;
                                tmp.ring = 1 + worker;
                                used_ring = true;
                                copied_ok = true;
                            } else {
                                if (BbCp::Diagnostics::DcbStatsEnabled()) [[unlikely]] {
                                    BbCp::Diagnostics::NoteStageBBufAudit(8u, sz);
                                }
                                tmp.offset = RingNotCopied;
                            }
                        } else {
                            tmp.offset = RingNotCopied;
                        }
                        if (!copied_ok && (!FastNonCeRamSkip() ||
                                           self.buffer_cache.IsConstRamRange(address, sz))) {
                            self.pending_reads.NoteTables(address, sz, number, false,
                                                          self.draw_pipe->ConsumedPackets());
                            static const bool guest_in_place = VideoCore::GuestInPlace();
                            if (guest_in_place) [[unlikely]] {
                                self.pending_gpu_reads.NoteTables(
                                    address, sz, number, false,
                                    self.gpu_retired_packet.load(std::memory_order_relaxed));
                            }
                        }
                    }
                    if (tmp.offset < RingNotCopied) {
                        cb.ring_offset = static_cast<u32>(tmp.offset);
                        cb.ring_id = static_cast<u8>(tmp.ring);
                        if (has_mhash_slot && mhash_ok) {
                            std::memcpy(hash_base + mhash_slot * 2u, &mhash, sizeof(mhash));
                            cb.flags |= bb_native_stream::kNativeCbFlagMotionHashValid;
                        }
                    } else {
                        cb.ring_offset = bb_native_stream::kNativeRingNotCopied;
                        cb.ring_id = 0xFFu;
                    }
                    std::memcpy(cb_words, &cb, sizeof(cb));
                }
            }
            pos += hdr.size_dwords;
        }
        if (used_ring) {
            npkt.worker = worker;
            npkt.worker_ring_end = ring.Position();
        }
        return;
    }

    auto& packet = *reinterpret_cast<DrawPacket*>(data);
    u8* in = data + sizeof(DrawPacket);
    if (packet.regs_reset & DrawPacket::kCompactStageBDesc) {
        in += packet.num_blocks * (Gcn::RegDirty::StageBChunkWords * sizeof(u32));
    } else {
        in += AlignPacket(packet.num_blocks * sizeof(u16));
        in += packet.num_blocks * Gcn::RegDirty::BlockWords * sizeof(u32);
    }
    for (u32 i = 0; i < packet.num_stages; ++i) {
        const auto& stage = *reinterpret_cast<const PacketStage*>(in);
        in += sizeof(PacketStage);
        auto* bindings = reinterpret_cast<RingBinding*>(in);
        in += stage.num_ring * sizeof(RingBinding);
        const bool shared_ud = (stage.pad & PacketStage::kSharedUdFlat) != 0u;
        const bool reuse_ud = (stage.pad & PacketStage::kReusePrevStageUd) != 0u;
        const u32* const stage_flat =
            reinterpret_cast<const u32*>(in) + (shared_ud ? 0u : stage.ud_size);
        const u32 words_count =
            reuse_ud ? 0u : (shared_ud ? stage.flat_size : (stage.ud_size + stage.flat_size));
        in += AlignPacket(words_count * sizeof(u32));
        for (u32 j = 0; j < stage.num_ring; ++j) {
            auto& binding = bindings[j];
            if (binding.offset != RingPending) {
                continue;
            }
            const VAddr address = binding.address;
            const u64 size = binding.size;
            if (address == 0) {
                // Flatbuf snapshot embedded inside PacketStage.
                if (size <= u64(stage.flat_size) * sizeof(u32)) {
                    copy_memoized(reinterpret_cast<VAddr>(stage.info) | 1ULL, stage_flat, size,
                                  binding, used_ring);
                } else {
                    if (BbCp::Diagnostics::DcbStatsEnabled()) [[unlikely]] {
                        BbCp::Diagnostics::NoteStageBBufAudit(8u, size);
                    }
                    binding.offset = RingNotCopied;
                }
                continue;
            }
            if (fast_cue_resolve && !cue_gpu_modified &&
                address >= cue_base && address < cue_end && (cue_end - address) >= size) {
                copy_memoized(address, reinterpret_cast<const void*>(address), size, binding,
                              used_ring);
                continue;
            }
            static const bool n1_native_buf =
                gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN1_NativeBuffers);
            if (n1_native_buf &&
                (VideoCore::DirectBuffers::IsNativeOwnedAddress(address) ||
                 VideoCore::DirectBuffers::OverlapsNativeOwnedRange(address, size))) {
                binding.offset = RingNotCopied;
                continue;
            }
            // The checks stage A made before: the GPU has written or will write these bytes,
            // or the layer keeps a VRAM copy. Writes noted for later packets only make it
            // stay with stage B (bound in place), never the reverse.
            const bool copyable = !self.buffer_cache.IsRegionGpuModified(address, size) &&
                                  !self.PendingWriteOverlaps(address, size) &&
                                  !VideoCore::BufferCache::LayerMirrored(address, size);
            bool copied_ok = false;
            if (copyable) {
                uintptr_t mapped_end = 0;
                if (fast_cue_resolve && StageAFastConst() &&
                    BbLookupMappedEnd(address, mapped_end) && size <= (mapped_end - address)) {
                    copied_ok = copy_memoized(address, reinterpret_cast<const void*>(address), size,
                                              binding, used_ring);
                } else if (const auto offset = ring.Allocate(size, alignment)) {
                    self.memory->CopySparseMemory(address, ring.Data(*offset), size);
                    ring.Flush(*offset, size);
                    binding.offset = *offset;
                    binding.ring = 1 + worker;
                    used_ring = true;
                    copied_ok = true;
                } else {
                    if (BbCp::Diagnostics::DcbStatsEnabled()) [[unlikely]] {
                        BbCp::Diagnostics::NoteStageBBufAudit(8u, size);
                    }
                    binding.offset = RingNotCopied;
                }
            } else {
                binding.offset = RingNotCopied;
            }
            // Read by stage B or the GPU later: a dump over it waits for the packet.
            if ((!copied_ok || binding.always_note) &&
                (!FastNonCeRamSkip() || self.buffer_cache.IsConstRamRange(address, size))) {
                self.pending_reads.NoteTables(address, size, number, false,
                                              self.draw_pipe->ConsumedPackets());
                static const bool guest_in_place = VideoCore::GuestInPlace();
                if (guest_in_place) [[unlikely]] {
                    self.pending_gpu_reads.NoteTables(
                        address, size, number, false,
                        self.gpu_retired_packet.load(std::memory_order_relaxed));
                }
            }
        }
    }
    if (used_ring) {
        packet.worker = worker;
        packet.worker_ring_end = ring.Position();
    }
}

void Rasterizer::PrintPipeStats() {
    static const bool verbose = [] {
        const char* e = std::getenv("BB_VERBOSE_STATS");
        return e && e[0] == '1';
    }();
    if (!verbose || (draw_pipe->packets & 1023) != 0) {
        return;
    }
    static auto window = std::chrono::steady_clock::now();
    static u64 last_packets = 0, last_drains = 0, last_drain_cycles = 0, last_busy = 0;
    static u64 last_tsc = __rdtsc();
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - window).count();
    if (seconds < 5.0) {
        return;
    }
    const u64 tsc = __rdtsc();
    const double cycles = double(tsc - last_tsc);
    const u64 busy = draw_pipe->busy_cycles.load(std::memory_order_relaxed);
    std::printf("Draw pipe: %.0f draws/s pipelined, %.0f drains/s that waited, stage A waited "
                "%.1f%%, stage B busy %.1f%%\n",
                (draw_pipe->packets - last_packets) / seconds,
                (draw_pipe->drains - last_drains) / seconds,
                100.0 * (draw_pipe->drain_cycles - last_drain_cycles) / cycles,
                100.0 * (busy - last_busy) / cycles);
    std::printf("  drains by reason/s:");
    for (u32 r = 0; r < DrawPipe::NumReasons; ++r) {
        if (const u64 n = draw_pipe->drains_by_reason[r]) {
            static constexpr const char* names[] = {"ConstRam", "commands", "compute",
                                                    "submission end", "draw", "rasterizer"};
            const double share = 100.0 * draw_pipe->cycles_by_reason[r] / cycles;
            draw_pipe->cycles_by_reason[r] = 0;
            if (r < 256) {
                std::printf(" %s=%.0f (%.1f%%)",
                            BbCp::Diagnostics::OpName(r).c_str(), n / seconds,
                            share);
            } else {
                std::printf(" %s=%.0f (%.1f%%)", names[r - 256], n / seconds, share);
            }
        }
    }
    if (constram_waits_skipped) {
        std::printf(" ConstRam not waited=%.0f", constram_waits_skipped / seconds);
        constram_waits_skipped = 0;
    }
    if (constram_gpu_waits) {
        std::printf(" ConstRam GPU waits=%.1f (%.2f ms/s)", constram_gpu_waits / seconds,
                    constram_gpu_wait_cycles / (cycles / seconds) * 1000.0 / seconds);
        constram_gpu_waits = constram_gpu_wait_cycles = 0;
    }
    if (BbSections::Enabled()) {
        static std::array<u64, BbSections::Count> last_sections{};
        const double packets = double(draw_pipe->packets - last_packets);
        const double tsc_hz = cycles / seconds;
        std::printf("\n  stage B us per packet:");
        for (u32 s = 0; s < BbSections::Count; ++s) {
            const u64 now_cycles = BbSections::cycles[s].load(std::memory_order_relaxed);
            if (packets > 0) {
                std::printf(" %s %.2f", BbSections::Names[s],
                            1e6 * double(now_cycles - last_sections[s]) / tsc_hz / packets);
            }
            last_sections[s] = now_cycles;
        }
        static u64 last_ring_buffers = 0, last_ring_copies = 0, last_ring_bytes = 0;
        if (packets > 0) {
            const u64 b = BbSections::ring_buffers.load(), c = BbSections::ring_copies.load(),
                      n = BbSections::ring_bytes.load();
            std::printf("\n  stage A ring per packet: %.2f buffers, %.2f copies, %.0f bytes",
                        double(b - last_ring_buffers) / packets,
                        double(c - last_ring_copies) / packets,
                        double(n - last_ring_bytes) / packets);
            last_ring_buffers = b;
            last_ring_copies = c;
            last_ring_bytes = n;
        }
        // Racy reads of stage B's counters: diagnostics only.
        std::printf("\n  stage B tasks (us per frame-second, count/s):");
        static std::array<u64, TaskKinds> last_task_cycles{}, last_task_counts{};
        for (std::size_t k = 0; k < TaskKinds && task_kinds[k]; ++k) {
            Dl_info info{};
            dladdr(task_kinds[k], &info);
            char name[32];
            std::snprintf(name, sizeof(name), "+0x%llx",
                          (unsigned long long)(reinterpret_cast<u64>(task_kinds[k]) -
                                               reinterpret_cast<u64>(info.dli_fbase)));
            const u64 c = task_cycles[k], n = task_counts[k];
            std::printf(" [%s %.0f us/s %.0f/s]", name,
                        1e6 * double(c - last_task_cycles[k]) / tsc_hz / seconds,
                        double(n - last_task_counts[k]) / seconds);
            last_task_cycles[k] = c;
            last_task_counts[k] = n;
        }
        static u64 last_overflow_cycles = 0, last_overflow_counts = 0;
        const u64 oc = task_overflow_counts;
        if (oc > last_overflow_counts) {
            const u64 ocyc = task_overflow_cycles;
            std::printf(" [OVERFLOW %.0f us/s %.0f/s]",
                        1e6 * double(ocyc - last_overflow_cycles) / tsc_hz / seconds,
                        double(oc - last_overflow_counts) / seconds);
            last_overflow_cycles = ocyc;
            last_overflow_counts = oc;
        }
    }
    std::printf("\n  stage A waits over 0.5%%:");
    for (const auto& [function, lines] : drain_sites) {
        for (const auto& [line, waited] : lines) {
            if (waited * 200 > cycles) {
                std::printf(" %s:%u %.1f%%", function, line, 100.0 * waited / cycles);
            }
        }
    }
    std::printf("\n");
    drain_sites.clear();
    draw_pipe->drains_by_reason = {};
    window = now;
    last_tsc = tsc;
    last_packets = draw_pipe->packets;
    last_drains = draw_pipe->drains;
    last_drain_cycles = draw_pipe->drain_cycles;
    last_busy = busy;
}

} // namespace Vulkan

namespace Vulkan::InPlaceReads {
namespace {
struct Entry {
    VAddr address;
    u64 size, tick, hash;
    u32 kind;
};
constexpr u32 Count = 1u << 15;
std::array<Entry, Count> entries{};
std::atomic<u64> head{0};
std::atomic<u32> reported{0};
} // namespace

bool Enabled() {
    static const bool on = [] {
        const char* env = std::getenv("BB_INPLACE_READ_CHECK");
        return env && env[0] == '1';
    }();
    return on;
}

void Note(VAddr address, u64 size, u64 tick, u64 hash, u32 kind) {
    entries[head.fetch_add(1, std::memory_order_relaxed) & (Count - 1)] = {address, size, tick,
                                                                           hash, kind};
}

void CheckDump(VAddr address, u64 size, const std::function<bool(u64)>& tick_done) {
    static constexpr const char* kinds[] = {"buffer", "paged", "vertex", "index"};
    for (const auto& e : entries) {
        if (e.size == 0 || e.address >= address + size || address >= e.address + e.size ||
            tick_done(e.tick)) {
            continue;
        }
        if (reported.fetch_add(1, std::memory_order_relaxed) < 400) {
            std::printf("In-place read check: frame %llu dump %#llx+%llu over a pending %s read "
                        "%#llx+%llu by %016llx (tick %llu)\n",
                        (unsigned long long)BbStats::frame_number.load(std::memory_order_relaxed),
                        (unsigned long long)address, (unsigned long long)size, kinds[e.kind & 3],
                        (unsigned long long)e.address, (unsigned long long)e.size,
                        (unsigned long long)e.hash, (unsigned long long)e.tick);
        }
        return;
    }
}
} // namespace Vulkan::InPlaceReads

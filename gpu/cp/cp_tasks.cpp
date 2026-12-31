// SPDX-License-Identifier: GPL-2.0-or-later
// bbport cp: what packets do on the draw recording thread, in stream order with the draws
// (Rasterizer::RunInOrder; here, after a drain, when the draw pipeline is off): fences, memory
// writes and copies, occlusion results, flips.

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "bbport_copy.h"
#include "bbport_free_check.h"
#include "bbport_toggles.h"
#include "bbport_write_log.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "core/memory.h"
#include "cp/cp_packets.h"
#include "cp/cp_diagnostics.h"
#include "cp/cp_tasks.h"
#include "platform/gnm/gnm.h"
#include "platform/kernel.h"
#include "platform/interrupts.h"
#include "render/vk_draw_pipe.h"
#include "buffers/buffer_cache.h"
#include "render/rasterizer.h"

namespace BbCp {

u64 GpuPerfCounter() {
    // The TSC scaled to the GPU's 800 MHz core clock.
    return u64((static_cast<unsigned __int128>(Libraries::Kernel::sceKernelReadTsc()) *
                BbGnm::GpuCoreClock) /
               Libraries::Kernel::sceKernelGetTscFrequency());
}

bool WaitRegMem::TestValue(u32 value) const {
    const u32 fn = Function();
    ASSERT_MSG(fn <= 6u, "WAIT_REG_MEM function {}", fn);
    return Compare(fn, value, Reference(), Mask());
}

namespace Tasks {

namespace {

/// A label straight into guest memory (no backing view): one store. A memcpy of 4 or 8 bytes is
/// two overlapping stores in glibc; a thread preempted between them wrote the label again after
/// the guest had freed its block.
void StoreLabel(void* address, u64 value, u32 num_bytes) {
    const auto at = reinterpret_cast<uintptr_t>(address);
    if (num_bytes == 8 && (at & 7) == 0) {
        __atomic_store_n(static_cast<u64*>(address), value, __ATOMIC_RELEASE);
    } else if (num_bytes == 4 && (at & 3) == 0) {
        __atomic_store_n(static_cast<u32*>(address), u32(value), __ATOMIC_RELEASE);
    } else {
        auto* bytes = static_cast<u8*>(address);
        for (u32 i = 0; i < num_bytes; ++i) {
            __atomic_store_n(bytes + i, u8(value >> (8 * i)), __ATOMIC_RELEASE);
        }
    }
}

/// A fence label: through the backing mapping when the address is mapped there, and into the
/// GPU side's VRAM copy of it too.
void WriteLabel(void* address, u64 value, u32 num_bytes, BbFreeCheck::Source source, u64 seq) {
    auto* memory = Core::Memory::Instance();
    BbFreeCheck::Check(reinterpret_cast<u64>(address), num_bytes, &value, source, seq);
    BbFreeCheck::NoteFenceWriting(reinterpret_cast<u64>(address));
    BbWriteLog::Note(reinterpret_cast<u64>(address), &value, num_bytes, BbWriteLog::Fence);
    Diagnostics::NoteLabel(Diagnostics::LabelStep::GraphicsWritten, reinterpret_cast<u64>(address),
                           value, num_bytes);
    const bool free_check_on = BbFreeCheck::Enabled();
    const auto start = free_check_on ? std::chrono::steady_clock::now()
                                     : std::chrono::steady_clock::time_point{};
    if (!memory->TryWriteBacking(address, &value, num_bytes)) {
        StoreLabel(address, value, num_bytes);
    }
    if (auto* rasterizer = memory->GetRasterizer()) {
        rasterizer->NoteLateCommandWrite(reinterpret_cast<VAddr>(address), &value, num_bytes);
    }
    if (free_check_on) [[unlikely]] {
        BbFreeCheck::NoteFenceWritten(
            reinterpret_cast<u64>(address),
            u64(std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - start)
                    .count()));
    }
}

/// BB_FENCE_DELAY_TEST=1 (an experiment): every 200th fence comes 80 ms late; if the guest
/// frees label objects after a timeout, late labels corrupt its heap.
void MaybeDelay(u64 seq) {
    static const bool delay = [] {
        const char* env = std::getenv("BB_FENCE_DELAY_TEST");
        return env && env[0] == '1';
    }();
    if (delay && seq != 0 && seq % 200 == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
    }
}

} // namespace

void SignalEop(const EventWriteEop& eop, u64 seq) {
    eop.Signal(
        [seq](void* address, u64 value, u32 num_bytes) {
            MaybeDelay(seq);
            WriteLabel(address, value, num_bytes, BbFreeCheck::Eop, seq);
            BbStats::eop_written.fetch_add(1, std::memory_order_relaxed);
        },
        [] { BbIrq::Raise(BbIrq::Line::GfxEop); });
}

void EventWriteEopTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    EventWriteEop eop;
    std::memcpy(&eop, data, sizeof(eop));
    if (eop.Data() != DataSel::None) {
        BbStats::eop_decoded.fetch_add(1, std::memory_order_relaxed);
        BbStats::legacy_eop_decoded.fetch_add(1, std::memory_order_relaxed);
    }
    const u64 seq = BbFreeCheck::NextFenceSeq(); // their order in the stream (BB_FREE_CHECK)
    rasterizer.ProcessDownloadImages();
    if (Vulkan::Rasterizer::HonestLabels()) {
        // Written once the GPU has finished the work before it, as the hardware does: a timestamp
        // or a label without an interrupt by the GPU itself; the rest after the GPU signals.
        if (eop.Data() == DataSel::GpuClock64 && eop.Int() == IntSel::None &&
            rasterizer.WriteTimestampOnGpu(eop.Address(), true)) {
            BbStats::eop_written.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if ((eop.Data() == DataSel::Data32 || eop.Data() == DataSel::Data64) &&
            eop.Int() == IntSel::None &&
            rasterizer.WriteLabelOnGpu(eop.Address(), eop.Value(),
                                       eop.Data() == DataSel::Data32 ? 4 : 8)) {
            Diagnostics::NoteLabel(Diagnostics::LabelStep::GraphicsOnGpu, eop.Address(),
                                   eop.Value(), eop.Data() == DataSel::Data32 ? 4 : 8);
            BbStats::eop_written.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const bool writes = eop.Data() != DataSel::None;
        rasterizer.SignalAfterGpu([eop, seq] { SignalEop(eop, seq); }, writes ? eop.Address() : 0,
                                  eop.Value());
        return;
    }
    // Copies to guest memory on the copy threads precede the fence the guest sees.
    // BB_ASYNC_FENCES=1 writes it once they are done instead of waiting (measured slower: the
    // guest waits on these fences, and later fences stall it more than the wait costs).
    static const bool async_fences = [] {
        const char* env = std::getenv("BB_ASYNC_FENCES");
        return env && env[0] == '1';
    }();
    if (async_fences && !BbToggle::Disabled(BbToggle::AsyncFences)) {
        BbCopy::AfterCopies([eop, seq] { SignalEop(eop, seq); });
    } else if (Vulkan::DrawPipe::OnStageB() && !BbToggle::Disabled(BbToggle::RecorderFences)) {
        // The Vulkan recording thread signals it after the copies queued before it (or inline on
        // Stage B when zero host copies and zero deferred signals are pending).
        rasterizer.SignalAfterHostCopiesFast([eop, seq] { SignalEop(eop, seq); });
    } else {
        rasterizer.WaitHostCopies();
        rasterizer.WaitDeferredSignals(); // labels in order: not before deferred ones
        SignalEop(eop, seq);
    }
}

namespace {
void WriteEosLabel(void* address, u64 value, u32 num_bytes) {
    WriteLabel(address, value, num_bytes, BbFreeCheck::Eos, 0);
}
} // namespace

void EventWriteEosTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    EventWriteEos eos;
    std::memcpy(&eos, data, sizeof(eos));
    auto* address = reinterpret_cast<void*>(eos.Address());
    if (Vulkan::Rasterizer::HonestLabels() && eos.Command() == EventWriteEos::SignalFence) {
        // End of the shader work: written once the GPU has finished it.
        rasterizer.ProcessDownloadImages();
        if (rasterizer.WriteLabelOnGpu(eos.Address(), eos.Value(), sizeof(u32))) {
            Diagnostics::NoteLabel(Diagnostics::LabelStep::GraphicsOnGpu, eos.Address(),
                                   eos.Value(), sizeof(u32));
            return;
        }
        rasterizer.SignalAfterGpu([address, value = eos.Value()] {
            WriteEosLabel(address, value, sizeof(u32));
        },
                                  eos.Address(), eos.Value());
        return;
    }
    rasterizer.WaitHostCopies();
    rasterizer.WaitDeferredSignals();
    rasterizer.ProcessDownloadImages();
    switch (eos.Command()) {
    case EventWriteEos::SignalFence:
        WriteEosLabel(address, eos.Value(), sizeof(u32));
        break;
    case EventWriteEos::GdsStore: {
        ASSERT(eos.GdsDwords() == 1);
        // BB_GUEST_IN_PLACE: a GPU copy from GDS in stream order, as the CP stores it.
        if (VideoCore::GuestInPlace()) {
            rasterizer.CopyBuffer(eos.Address(), eos.GdsIndex() * sizeof(u32), sizeof(u32), false,
                                  true);
            break;
        }
        rasterizer.Finish();
        const u32 value = rasterizer.ReadDataFromGds(eos.GdsIndex() * sizeof(u32));
        BbFreeCheck::Check(eos.Address(), sizeof(u32), &value, BbFreeCheck::EosGds);
        BbFreeCheck::NoteFenceWriting(eos.Address());
        *static_cast<u32*>(address) = value;
        BbFreeCheck::NoteFenceWritten(eos.Address());
        break;
    }
    default:
        UNREACHABLE_MSG("end-of-shader command {}", eos.Command());
    }
}

void MemSemaphoreSignalTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    MemSemaphore semaphore;
    std::memcpy(&semaphore, data, sizeof(semaphore));
    rasterizer.SignalAfterGpu([semaphore] { semaphore.Signal(); });
}

void DmaDataTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    DmaData dma;
    std::memcpy(&dma, data, sizeof(dma));
    ASSERT(!dma.DstRegister());
    // A DMA into guest memory written by this thread (the GPU has not modified the range) must
    // not overtake the copies and fences deferred to the recording thread: the guest, seeing it,
    // frees objects whose labels an earlier fence still writes. Recorded as a GPU fill or copy it
    // lands after the submission goes out, after those: no wait.
    if (dma.DstIsMemory() && rasterizer.DmaMayWriteOnCpu(dma.DstAddress(), dma.Bytes())) {
        rasterizer.WaitHostCopiesFor(dma.DstAddress(), dma.Bytes());
        rasterizer.WaitDeferredSignals();
    }
    if (dma.Src() == DmaData::Immediate && dma.Dst() == DmaData::Gds) {
        rasterizer.FillBuffer(dma.DstLow(), dma.Bytes(), dma.FillValue(), true);
    } else if (dma.SrcIsMemory() && dma.Dst() == DmaData::Gds) {
        rasterizer.CopyBuffer(dma.DstLow(), dma.SrcAddress(), dma.Bytes(), true, false);
    } else if (dma.Src() == DmaData::Immediate && dma.DstIsMemory()) {
        rasterizer.FillBuffer(dma.DstAddress(), dma.Bytes(), dma.FillValue(), false);
    } else if (dma.Src() == DmaData::Gds && dma.DstIsMemory()) {
        rasterizer.CopyBuffer(dma.DstAddress(), dma.SrcLow(), dma.Bytes(), false, true);
    } else if (dma.SrcIsMemory() && dma.DstIsMemory()) {
        rasterizer.CopyBuffer(dma.DstAddress(), dma.SrcAddress(), dma.Bytes(), false, false);
    } else {
        UNREACHABLE_MSG("DMA_DATA from {} to {}", u32(dma.Src()), u32(dma.Dst()));
    }
}

void ZpassDoneTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    ZpassEvent event;
    std::memcpy(&event, data, sizeof(event));
    rasterizer.OcclusionEvent(event.address, event.pairs);
}

void DirectVkOcclusionQueryTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    DirectOcclusionEvent event;
    std::memcpy(&event, data, sizeof(event));
    rasterizer.DirectOcclusionQuery(event.base_address, event.pairs, event.query_op);
}

void CopyDataTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    CopyTask task;
    std::memcpy(&task, data, sizeof(task));
    if (!task.dst_gds && rasterizer.DmaMayWriteOnCpu(task.dst, task.num_bytes)) {
        rasterizer.WaitHostCopiesFor(task.dst, task.num_bytes);
        rasterizer.WaitDeferredSignals();
    }
    if (task.fill) {
        for (u32 at = 0; at < task.num_bytes; at += sizeof(u32)) {
            rasterizer.FillBuffer(task.dst + at, sizeof(u32), u32(task.value >> (at * 8)),
                                  task.dst_gds);
        }
        return;
    }
    rasterizer.CopyBuffer(task.dst, task.src, task.num_bytes, task.dst_gds, task.src_gds);
}

void FlipTask(Vulkan::Rasterizer& rasterizer, const u8*) {
    rasterizer.GetUpscaler().OnStageBFlipRetiredForMt();
    rasterizer.OnSubmit();
    rasterizer.WaitDeferredSignals();
    // BB_EXP_FLIP_FINISH=1 (experiment): the flip is signalled once the GPU has run the frame.
    static const bool finish = std::getenv("BB_EXP_FLIP_FINISH") != nullptr;
    if (finish) {
        rasterizer.Finish();
    }
    // BB_EXP_FLIP_LAG=1 (experiment): the GPU has finished the frame before this one (one frame in
    // flight at most).
    static const bool lag = std::getenv("BB_EXP_FLIP_LAG") != nullptr;
    if (lag) {
        rasterizer.WaitPreviousFrame();
    }
    BbIrq::Raise(BbIrq::Line::GfxFlip);
}

void GpuClockCopyTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    VAddr target;
    std::memcpy(&target, data, sizeof(target));
    // The GPU's own clock when it gets there (vk_timestamps.h); else the CPU's, now.
    if (rasterizer.WriteTimestampOnGpu(target, false)) {
        return;
    }
    const u64 value = GpuClock64();
    if (!rasterizer.WriteDataOnGpu(target, &value, sizeof(value))) {
        std::memcpy(reinterpret_cast<void*>(target), &value, sizeof(value));
    }
}

void WriteDataTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    const auto* packet = reinterpret_cast<const u32*>(data);
    const u32 body_words = Header{packet[0]}.BodyWords();
    const u32* body = packet + 1;
    const VAddr address = WriteData::Address(body);
    const u32 bytes = WriteData::Bytes(body_words);
    const u32* values = WriteData::Data(body);
    // BB_GUEST_IN_PLACE: the GPU writes it in stream order, as the command processor does. A CPU
    // store now lands before the GPU has run the work before it, which may still read the old
    // value (the game orders such writes after its own fences, taken as met in stream order).
    if (rasterizer.WriteDataOnGpu(address, values, bytes)) {
        return;
    }
    // Copies deferred to the recording thread that read the range precede the write; so do the
    // fences deferred to it (the guest sees this write).
    rasterizer.WaitHostCopiesFor(address, bytes);
    rasterizer.WaitDeferredSignals();
    BbFreeCheck::Check(address, bytes, values, BbFreeCheck::WriteData);
    BbWriteLog::Note(address, values, bytes, BbWriteLog::WriteData);
    std::memcpy(reinterpret_cast<void*>(address), values, bytes);
    rasterizer.NoteCommandWrite(address, values, bytes, true);
}

void DirectVkCopyBatchTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    u32 op_word = 0;
    std::memcpy(&op_word, data, sizeof(op_word));
    const u32 count = op_word >> 16;
    if (count == 0 || count > 32) {
        return;
    }
    std::array<Vulkan::Rasterizer::DirectCopyRegion, 32> regions{};
    std::memcpy(regions.data(), data + sizeof(u32),
                static_cast<size_t>(count) * sizeof(Vulkan::Rasterizer::DirectCopyRegion));
    rasterizer.DirectCopyBuffers(std::span{regions.data(), count});
}

void DirectVkFillTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    DirectVk::FillArgs args{};
    std::memcpy(&args, data, sizeof(args));
    if (args.dst_va != 0 && args.byte_size != 0) {
        rasterizer.DirectFillBuffer(args.dst_va, args.byte_size, args.fill_value);
    }
}

void DirectVkClearColorTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    Vulkan::Rasterizer::DirectClearColorArgs args{};
    std::memcpy(&args, data, sizeof(args));
    if (args.dst_va != 0 && args.byte_size != 0) {
        rasterizer.DirectClearColorImage(args);
    }
}

void DirectVkCopyTextureRegionTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    Vulkan::Rasterizer::DirectCopyTextureRegionArgs args{};
    std::memcpy(&args, data, sizeof(args));
    if (args.copy_w != 0 && args.copy_h != 0 && args.copy_d != 0) {
        rasterizer.DirectCopyTextureRegion(args);
    }
}

void DirectVkDecompressDepthTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    Vulkan::Rasterizer::DirectDecompressDepthArgs args{};
    std::memcpy(&args, data, sizeof(args));
    if (args.slice_count != 0) {
        rasterizer.DirectDecompressDepth(args);
    }
}

void DirectVkEliminateFastClearTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    Vulkan::Rasterizer::DirectEliminateFastClearArgs args{};
    std::memcpy(&args, data, sizeof(args));
    if (args.slice_count != 0) {
        rasterizer.DirectEliminateFastClear(args);
    }
}

void DirectVkResolveColorTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    Vulkan::Rasterizer::DirectResolveColorArgs args{};
    std::memcpy(&args, data, sizeof(args));
    if (args.dst_va != 0 && args.src_va != 0) {
        rasterizer.DirectResolveColor(args);
    }
}

void DirectVkUploadTextureTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    Vulkan::Rasterizer::DirectUploadTextureArgs args{};
    std::memcpy(&args, data, sizeof(args));
    if (args.src_stage_va != 0 && args.src_byte_size != 0 &&
        args.extent_w != 0 && args.extent_h != 0 && args.extent_d != 0) {
        rasterizer.DirectUploadTextureSubresource(args);
    }
}

void DirectVkClearDepthStencilTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    Vulkan::Rasterizer::DirectClearDepthStencilArgs args{};
    std::memcpy(&args, data, sizeof(args));
    if (args.slice_count != 0) {
        rasterizer.DirectClearDepthStencil(args);
    }
}

void DirectVkReleaseLabelsBatchTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    u32 op_word = 0;
    std::memcpy(&op_word, data, sizeof(u32));
    const u32 count = op_word >> 16;
    if (count == 0 || count > 32) {
        return;
    }
    std::array<VAddr, 32> addrs{};
    std::memcpy(addrs.data(), data + sizeof(u32), count * sizeof(VAddr));
    BbStats::eop_decoded.fetch_add(count, std::memory_order_relaxed);
    rasterizer.ProcessDownloadImages();

    const std::span<const VAddr> span{addrs.data(), count};
    if (Vulkan::Rasterizer::HonestLabels()) {
        if (rasterizer.WriteZeroLabelsBatchOnGpu(span)) {
            for (u32 i = 0; i < count; ++i) {
                Diagnostics::NoteLabel(Diagnostics::LabelStep::GraphicsOnGpu, addrs[i], 0ULL, 8u);
            }
            BbStats::eop_written.fetch_add(count, std::memory_order_relaxed);
            return;
        }
        const VAddr tail_addr = addrs[count - 1u];
        rasterizer.SignalAfterGpu(
            [addrs, count] {
                for (u32 i = 0; i < count; ++i) {
                    const u64 seq = BbFreeCheck::NextFenceSeq();
                    MaybeDelay(seq);
                    WriteLabel(reinterpret_cast<void*>(addrs[i]), 0ULL, 8u, BbFreeCheck::Eop, seq);
                }
                BbStats::eop_written.fetch_add(count, std::memory_order_relaxed);
            },
            tail_addr, 0ULL);
        return;
    }

    auto write_all = [addrs, count] {
        for (u32 i = 0; i < count; ++i) {
            const u64 seq = BbFreeCheck::NextFenceSeq();
            MaybeDelay(seq);
            WriteLabel(reinterpret_cast<void*>(addrs[i]), 0ULL, 8u, BbFreeCheck::Eop, seq);
        }
        BbStats::eop_written.fetch_add(count, std::memory_order_relaxed);
    };
    if (Vulkan::DrawPipe::OnStageB() && !BbToggle::Disabled(BbToggle::RecorderFences)) {
        rasterizer.SignalAfterHostCopiesFast(std::move(write_all));
    } else {
        rasterizer.WaitHostCopies();
        rasterizer.WaitDeferredSignals();
        write_all();
    }
}

void DirectVkReleaseU32LabelsBatchTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    u32 op_word = 0;
    u32 value = 0;
    std::memcpy(&op_word, data, sizeof(u32));
    std::memcpy(&value, data + sizeof(u32), sizeof(u32));
    const u32 count = op_word >> 16;
    if (count == 0 || count > 32) {
        return;
    }
    std::array<VAddr, 32> addrs{};
    std::memcpy(addrs.data(), data + 2u * sizeof(u32), count * sizeof(VAddr));
    BbStats::eop_decoded.fetch_add(count, std::memory_order_relaxed);
    rasterizer.ProcessDownloadImages();

    const std::span<const VAddr> span{addrs.data(), count};
    if (Vulkan::Rasterizer::HonestLabels()) {
        if (rasterizer.WriteU32LabelsBatchOnGpu(span, value)) {
            for (u32 i = 0; i < count; ++i) {
                Diagnostics::NoteLabel(Diagnostics::LabelStep::GraphicsOnGpu, addrs[i], value, 4u);
            }
            BbStats::eop_written.fetch_add(count, std::memory_order_relaxed);
            return;
        }
        const VAddr tail_addr = addrs[count - 1u];
        rasterizer.SignalAfterGpu(
            [addrs, count, value] {
                for (u32 i = 0; i < count; ++i) {
                    const u64 seq = BbFreeCheck::NextFenceSeq();
                    MaybeDelay(seq);
                    WriteLabel(reinterpret_cast<void*>(addrs[i]), value, 4u, BbFreeCheck::Eop, seq);
                }
                BbStats::eop_written.fetch_add(count, std::memory_order_relaxed);
            },
            tail_addr, value);
        return;
    }

    auto write_all = [addrs, count, value] {
        for (u32 i = 0; i < count; ++i) {
            const u64 seq = BbFreeCheck::NextFenceSeq();
            MaybeDelay(seq);
            WriteLabel(reinterpret_cast<void*>(addrs[i]), value, 4u, BbFreeCheck::Eop, seq);
        }
        BbStats::eop_written.fetch_add(count, std::memory_order_relaxed);
    };
    if (Vulkan::DrawPipe::OnStageB() && !BbToggle::Disabled(BbToggle::RecorderFences)) {
        rasterizer.SignalAfterHostCopiesFast(std::move(write_all));
    } else {
        rasterizer.WaitHostCopies();
        rasterizer.WaitDeferredSignals();
        write_all();
    }
}

void DirectVkTimestampQueryTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    DirectTimestampEvent ev{};
    std::memcpy(&ev, data, sizeof(ev));
    if (ev.base_address == 0 || ev.query_op > 2u) {
        return;
    }
    if (ev.query_op == 2u) {
        // V7.1: D3D11_QUERY_EVENT (EndQuery case 0, ~375/frame). Preserves strict FIFO ordering
        // after any deferred host staging copies without calling KickRecording(true) mid-submit
        // (WaitDeferredSignals() / Flush() at the end of every batch kicks ordered_chunk).
        BbStats::eop_decoded.fetch_add(1u, std::memory_order_relaxed);
        const VAddr base_addr = ev.base_address;
        if (Vulkan::Rasterizer::HonestLabels()) {
            rasterizer.ProcessDownloadImages();
            if (rasterizer.WriteLabelOnGpu(base_addr, 1ULL, 8u)) {
                Diagnostics::NoteLabel(Diagnostics::LabelStep::GraphicsOnGpu, base_addr, 1ULL, 8u);
                BbStats::eop_written.fetch_add(1u, std::memory_order_relaxed);
                return;
            }
            rasterizer.SignalAfterGpu(
                [base_addr] {
                    const u64 seq = BbFreeCheck::NextFenceSeq();
                    MaybeDelay(seq);
                    WriteLabel(reinterpret_cast<void*>(base_addr), 1ULL, 8u, BbFreeCheck::Eop, seq);
                    BbStats::eop_written.fetch_add(1u, std::memory_order_relaxed);
                },
                base_addr, 1ULL);
            return;
        }
        auto write_ready = [base_addr] {
            const u64 seq = BbFreeCheck::NextFenceSeq();
            MaybeDelay(seq);
            WriteLabel(reinterpret_cast<void*>(base_addr), 1ULL, 8u, BbFreeCheck::Eop, seq);
            BbStats::eop_written.fetch_add(1u, std::memory_order_relaxed);
        };
        if (Vulkan::DrawPipe::OnStageB() && !BbToggle::Disabled(BbToggle::RecorderFences)) {
            rasterizer.SignalAfterHostCopiesFast(std::move(write_ready), /*force_kick=*/false);
        } else {
            rasterizer.WaitHostCopies();
            rasterizer.WaitDeferredSignals();
            write_ready();
        }
        return;
    }
    const VAddr ts_addr = ev.base_address + (ev.query_op == 0u ? 0x10ULL : 0x08ULL);
    const u32 label_count = (ev.query_op == 0u) ? 1u : 2u;
    BbStats::eop_decoded.fetch_add(label_count, std::memory_order_relaxed);

    if (Vulkan::Rasterizer::HonestLabels()) {
        rasterizer.ProcessDownloadImages();
        const bool ts_ok = rasterizer.WriteTimestampOnGpu(ts_addr, true);
        if (ev.query_op == 0u) {
            if (ts_ok) {
                BbStats::eop_written.fetch_add(1u, std::memory_order_relaxed);
                return;
            }
            rasterizer.SignalAfterGpu(
                [ts_addr] {
                    const u64 seq = BbFreeCheck::NextFenceSeq();
                    MaybeDelay(seq);
                    WriteLabel(reinterpret_cast<void*>(ts_addr), GpuClock64(), 8u,
                               BbFreeCheck::Eop, seq);
                    BbStats::eop_written.fetch_add(1u, std::memory_order_relaxed);
                },
                ts_addr, 0ULL);
            return;
        }
        const bool ready_ok = ts_ok && rasterizer.WriteLabelOnGpu(ev.base_address, 1ULL, 8u);
        if (ready_ok) {
            Diagnostics::NoteLabel(Diagnostics::LabelStep::GraphicsOnGpu, ev.base_address, 1ULL,
                                   8u);
            BbStats::eop_written.fetch_add(2u, std::memory_order_relaxed);
            return;
        }
        const VAddr base_addr = ev.base_address;
        rasterizer.SignalAfterGpu(
            [base_addr, ts_addr, ts_ok] {
                if (!ts_ok) {
                    const u64 seq_ts = BbFreeCheck::NextFenceSeq();
                    MaybeDelay(seq_ts);
                    WriteLabel(reinterpret_cast<void*>(ts_addr), GpuClock64(), 8u,
                               BbFreeCheck::Eop, seq_ts);
                }
                const u64 seq_ready = BbFreeCheck::NextFenceSeq();
                MaybeDelay(seq_ready);
                WriteLabel(reinterpret_cast<void*>(base_addr), 1ULL, 8u, BbFreeCheck::Eop,
                           seq_ready);
                BbStats::eop_written.fetch_add(ts_ok ? 1u : 2u, std::memory_order_relaxed);
            },
            base_addr, 1ULL);
        return;
    }

    // V6.2: Profiler D3D11_QUERY_TIMESTAMP / TIMESTAMP_DISJOINT writes never depend on deferred
    // host staging copies; writing directly on Stage B avoids 339/frame SignalAfterHostCopies ->
    // Scheduler::KickRecording(true) RecordChunk splits and recorder_mutex acquisitions.
    const u64 ts = GpuClock64();
    const u64 seq_ts = BbFreeCheck::NextFenceSeq();
    MaybeDelay(seq_ts);
    WriteLabel(reinterpret_cast<void*>(ts_addr), ts, 8u, BbFreeCheck::Eop, seq_ts);
    if (ev.query_op == 1u) {
        const u64 seq_ready = BbFreeCheck::NextFenceSeq();
        MaybeDelay(seq_ready);
        WriteLabel(reinterpret_cast<void*>(ev.base_address), 1ULL, 8u, BbFreeCheck::Eop,
                   seq_ready);
    }
    BbStats::eop_written.fetch_add(label_count, std::memory_order_relaxed);
}

void DirectVkExecuteSecondaryTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    DirectVk::ExecuteSecondaryArgs args{};
    std::memcpy(&args, data, sizeof(args));
    const u32 worker_id = args.worker_and_draws & 0xFFu;
    const u32 recorded_draws = args.worker_and_draws >> 8;
    const u16 occ_block_id = static_cast<u16>(args.occ_and_flags & 0xFFFFu);
    rasterizer.ExecuteSecondaryCmdBuf(worker_id, args.cmd_seq, recorded_draws, occ_block_id);
}

void DirectVkNativePostProcessTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    DirectVk::NativePostProcessArgs args{};
    std::memcpy(&args, data, sizeof(args));
    rasterizer.DirectNativePostProcess(args);
}

void DirectVkGenerateMipsSpdTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    DirectVk::GenerateMipsSpdArgs args{};
    std::memcpy(&args, data, sizeof(args));
    rasterizer.DirectGenerateMipsSpd(args);
}

void DirectVkLocalShadowStaticOpTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    DirectVk::LocalShadowStaticOpArgs args{};
    std::memcpy(&args, data, sizeof(args));
    rasterizer.DirectLocalShadowStaticOp(args);
}

void DirectVkShadowMdiDrawTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    DirectVk::ShadowMdiDrawArgs args{};
    std::memcpy(&args, data, sizeof(args));
    rasterizer.DirectShadowMdiDraw(args);
}

void DirectVkGbufMdiDrawTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    DirectVk::GbufMdiDrawArgs args{};
    std::memcpy(&args, data, sizeof(args));
    rasterizer.DirectGbufMdiDraw(args);
}

void DirectVkClusteredLightBindTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    DirectVk::ClusteredLightBindArgs args{};
    std::memcpy(&args, data, sizeof(args));
    rasterizer.DirectClusteredLightBind(args);
}

void DirectVkGpuSkinningDispatchTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    DirectVk::GpuSkinningDispatchArgs args{};
    std::memcpy(&args, data, sizeof(args));
    rasterizer.DirectGpuSkinningDispatch(args);
}

void DirectVkSkinShadowMdiDrawTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    DirectVk::SkinShadowMdiDrawArgs args{};
    std::memcpy(&args, data, sizeof(args));
    rasterizer.DirectSkinShadowMdiDraw(args);
}

void DirectVkSkinGbufMdiDrawTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    DirectVk::SkinGbufMdiDrawArgs args{};
    std::memcpy(&args, data, sizeof(args));
    rasterizer.DirectSkinGbufMdiDraw(args);
}

void DirectVkSkinVelMdiDrawTask(Vulkan::Rasterizer& rasterizer, const u8* data) {
    DirectVk::SkinVelMdiDrawArgs args{};
    std::memcpy(&args, data, sizeof(args));
    rasterizer.DirectSkinVelMdiDraw(args);
}

} // namespace Tasks

} // namespace BbCp

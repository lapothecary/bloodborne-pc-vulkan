// SPDX-License-Identifier: GPL-2.0-or-later
// bbport render: Rasterizer, DMA (fills, copies, GDS reads) and the guest memory events the
// caches follow: CPU writes, write faults, readbacks, GPU mappings.
//
// DMA into memory the GPU uses in place, or whose newest data is in a VRAM copy, is done by the
// GPU in stream order (BB_GUEST_IN_PLACE): on the CPU now it would land before earlier draws read
// the old data. Elsewhere (unbound memory: shader code, descriptors the command processor reads)
// the CPU does it in decode order.

#include "bbport_settings.h"
#include "bbport_toggles.h"
#include "render/native_stream_consumer.h"
#include "render/raster_internal.h"
#include "render/vk_bilateral_blur.h"
#include "render/vk_bindless_registry.h"
#include "render/vk_gbuf_mdi.h"
#include "render/vk_gpu_skinning.h"
#include "render/vk_clustered_lights.h"
#include "render/vk_native_postfx.h"
#include "render/vk_shadow_mdi.h"
#include "render/vk_ssr_spd.h"
#include "render/vk_vsm_blur_batcher.h"
#include "textures/direct_textures.h"
#include "upscale/vk_object_motion.h"
#include "vulkan/shader_module.h"
#include "bbgpu/shaders/light_cmb_albedo_comp.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

#include <xxhash.h>

namespace Vulkan {

namespace {
using BufferSlice = std::pair<const VideoCore::Buffer*, u64>;

bool GpuBarrierCoalesce() noexcept {
    static const bool on =
        gx_direct_vk::EnabledV6Sub(gx_direct_vk::kV6Sub_GpuBarrierCoalesce);
    return on;
}
} // namespace

/// Whether the GPU's view of [address, address + size) is not the game's memory alone: used in
/// place, written by the GPU, or mirrored in VRAM (BB_LAYER_MEMORY).
static bool GpuHolds(VideoCore::BufferCache& cache, VAddr address, u64 size) {
    return cache.IsAnyInPlace(address, size) || cache.IsRegionGpuModified(address, size) ||
           VideoCore::BufferCache::LayerMirrored(address, size);
}

void Rasterizer::FillBuffer(VAddr address, u32 num_bytes, u32 value, bool is_gds) {
    DrainDrawPipe();
    if (!is_gds && HasPendingHleCopies() && PendingHleCopiesConflict(address, num_bytes, true)) {
        FlushPendingHleCopies(*this);
    }
    if (!is_gds && direct_buffers.NeedsProcessEvents(scheduler.IsRendering())) [[unlikely]] {
        direct_buffers.ProcessEvents(memory);
    }
    ASSERT_MSG(address % 4 == 0 && num_bytes % 4 == 0,
               "FillBuffer address and size must be a multiple of 4 bytes");
    static const bool n1_native_bufs =
        gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN1_NativeBuffers);
    if (!is_gds) {
        if (texture_cache.ClearMeta(address)) {
            begin_memo.valid = false;
        }
        if (n1_native_bufs && !VideoCore::GuestInPlace() &&
            !VideoCore::BufferCache::LayerActive()) {
            const auto [nat_buf, nat_off] =
                direct_buffers.TryResolveWrite(address, num_bytes, /*full_overwrite=*/true,
                                               /*track_access=*/true, &texture_cache);
            if (nat_buf) {
                buffer_cache.NoteExternalGpuModified(address, num_bytes);
                runtime.FillBuffer(nat_buf, nat_off, num_bytes, value);
                return;
            }
        }
        direct_buffers.OnGpuWrite(address, num_bytes);
        if (!GpuHolds(buffer_cache, address, num_bytes)) {
            BbFreeCheck::Check(address, num_bytes, &value, BbFreeCheck::DmaFill);
            u32* words = std::bit_cast<u32*>(address);
            std::fill(words, words + num_bytes / sizeof(u32), value);
            BbWriteLog::Note(address, words, num_bytes, BbWriteLog::Dma);
            if (!VideoCore::WriteTracking()) {
                NoteAssetWrite(address, num_bytes);
            }
            return;
        }
    }
    const auto [buffer, offset] =
        is_gds ? BufferSlice{buffer_cache.GetGdsBuffer(), address}
               : buffer_cache.ObtainBuffer(address, num_bytes, true, false, GpuBarrierCoalesce());
    runtime.FillBuffer(buffer, offset, num_bytes, value);
}

bool Rasterizer::DmaMayWriteOnCpu(VAddr dst, u32 num_bytes) {
    // FillBuffer's and CopyBuffer's test (without the new memory model DMA is always the CPU's).
    return !VideoCore::GuestInPlace() || !GpuHolds(buffer_cache, dst, num_bytes);
}

void Rasterizer::CopyBuffer(VAddr dst, VAddr src, u32 num_bytes, bool dst_gds, bool src_gds) {
    DrainDrawPipe();
    if (HasPendingHleCopies() &&
        ((!dst_gds && PendingHleCopiesConflict(dst, num_bytes, true)) ||
         (!src_gds && PendingHleCopiesConflict(src, num_bytes, false)))) {
        FlushPendingHleCopies(*this);
    }
    if (direct_buffers.NeedsProcessEvents(scheduler.IsRendering())) [[unlikely]] {
        direct_buffers.ProcessEvents(memory);
    }
    static const bool n1_native_bufs =
        gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN1_NativeBuffers);
    if (n1_native_bufs && !dst_gds && !VideoCore::GuestInPlace() &&
        !VideoCore::BufferCache::LayerActive() &&
        (src_gds || num_bytes < 4096 || !texture_cache.FindImageFromRange(src, num_bytes))) {
        const auto [nat_dst, nat_dst_off] =
            direct_buffers.TryResolveWrite(dst, num_bytes, /*full_overwrite=*/true,
                                           /*track_access=*/true, &texture_cache);
        if (nat_dst) {
            const VideoCore::Buffer* src_buffer = nullptr;
            u64 src_offset = 0;
            if (src_gds) {
                src_buffer = buffer_cache.GetGdsBuffer();
                src_offset = src;
            } else {
                u64 src_sz = num_bytes;
                std::tie(src_buffer, src_offset) =
                    direct_buffers.TryResolveReadClamped(src, src_sz);
                if (!src_buffer || src_sz < num_bytes) {
                    std::tie(src_buffer, src_offset) =
                        buffer_cache.ObtainBuffer(src, num_bytes, false, true);
                }
            }
            buffer_cache.NoteExternalGpuModified(dst, num_bytes);
            const vk::BufferCopy copy{
                .srcOffset = src_offset, .dstOffset = nat_dst_off, .size = num_bytes};
            runtime.CopyBuffer(src_buffer, nat_dst, std::span{&copy, 1});
            return;
        }
    }
    if (!dst_gds) {
        direct_buffers.OnGpuWrite(dst, num_bytes);
    }
    // On the CPU when neither side is the GPU's: the source not newer in VRAM (BB_LAYER_MEMORY)
    // nor an image's memory.
    if (!dst_gds && !src_gds && !GpuHolds(buffer_cache, dst, num_bytes) &&
        !buffer_cache.IsRegionGpuModified(src, num_bytes) &&
        !VideoCore::BufferCache::LayerMirrored(src, num_bytes) &&
        !texture_cache.FindImageFromRange(src, num_bytes)) {
        BbFreeCheck::Check(dst, num_bytes, std::bit_cast<const void*>(src), BbFreeCheck::DmaCopy);
        std::memcpy(std::bit_cast<void*>(dst), std::bit_cast<void*>(src), num_bytes);
        BbWriteLog::Note(dst, std::bit_cast<const void*>(dst), num_bytes, BbWriteLog::Dma);
        if (!VideoCore::WriteTracking()) {
            NoteAssetWrite(dst, num_bytes);
        }
        return;
    }
    texture_cache.InvalidateMemoryFromGPU(dst, num_bytes);
    const auto* gds = buffer_cache.GetGdsBuffer();
    const VideoCore::Buffer* src_buffer = nullptr;
    u64 src_offset = 0;
    if (src_gds) {
        src_buffer = gds;
        src_offset = src;
    } else if (n1_native_bufs) {
        u64 src_sz = num_bytes;
        std::tie(src_buffer, src_offset) = direct_buffers.TryResolveReadClamped(src, src_sz);
        if (!src_buffer || src_sz < num_bytes) {
            std::tie(src_buffer, src_offset) =
                buffer_cache.ObtainBuffer(src, num_bytes, false, true);
        }
    } else {
        std::tie(src_buffer, src_offset) = buffer_cache.ObtainBuffer(src, num_bytes, false, true);
    }
    const auto [dst_buffer, dst_offset] =
        dst_gds ? BufferSlice{gds, dst}
                : buffer_cache.ObtainBuffer(dst, num_bytes, true, true, GpuBarrierCoalesce());
    const vk::BufferCopy copy{.srcOffset = src_offset, .dstOffset = dst_offset, .size = num_bytes};
    runtime.CopyBuffer(src_buffer, dst_buffer, std::span{&copy, 1});
}

void Rasterizer::DirectCopyBuffers(std::span<const DirectCopyRegion> regions) {
    if (regions.empty()) {
        return;
    }
    constexpr size_t kMaxCoalescedBufCopies = 256u;
    if (DrawPipe::OnStageB()) {
        if (pending_buf_copies.capacity() < kMaxCoalescedBufCopies) [[unlikely]] {
            pending_buf_copies.reserve(kMaxCoalescedBufCopies);
        }
        if (pending_buf_copies.empty() && !NextPipePacketIsBufferCopyBatch()) {
            ExecuteDirectCopyBuffers(regions);
            return;
        }
        pending_buf_copies.insert(pending_buf_copies.end(), regions.begin(), regions.end());
        if (pending_buf_copies.size() < kMaxCoalescedBufCopies &&
            NextPipePacketIsBufferCopyBatch()) {
            return;
        }
        FlushPendingBufferCopies();
        return;
    }
    if (!pending_buf_copies.empty()) [[unlikely]] {
        FlushPendingBufferCopies();
    }
    ExecuteDirectCopyBuffers(regions);
}

void Rasterizer::FlushPendingBufferCopies() {
    if (pending_buf_copies.empty()) {
        return;
    }
    // Deduplicate superseded full-range destination overwrites across coalesced batches
    // (e.g. dynamic constant buffers overwritten multiple times across culled draws before any
    // surviving draw or intermediate GPU read consumes the earlier version).
    const size_t n = pending_buf_copies.size();
    if (n > 1) {
        const auto overlaps = [](u64 a, u64 a_sz, u64 b, u64 b_sz) noexcept {
            return a < (b + b_sz) && b < (a + a_sz);
        };
        for (size_t i = 0; i + 1 < n; ++i) {
            auto& cur = pending_buf_copies[i];
            if (!cur.dst_va || cur.byte_size == 0u) {
                continue;
            }
            const u64 cur_end = cur.dst_va + cur.byte_size;
            for (size_t j = i + 1; j < n; ++j) {
                const auto& nxt = pending_buf_copies[j];
                if (nxt.byte_size == 0u) {
                    continue;
                }
                if (nxt.src_va && overlaps(cur.dst_va, cur.byte_size, nxt.src_va, nxt.byte_size)) {
                    break; // intermediate copy reads from cur.dst_va: must preserve cur!
                }
                if (nxt.dst_va && nxt.dst_va <= cur.dst_va &&
                    (nxt.dst_va + nxt.byte_size) >= cur_end) {
                    cur.byte_size = 0u;
                    break;
                }
            }
        }
    }
    ExecuteDirectCopyBuffers(
        std::span<const DirectCopyRegion>{pending_buf_copies.data(), pending_buf_copies.size()});
    pending_buf_copies.clear();
}

void Rasterizer::ExecuteDirectCopyBuffers(std::span<const DirectCopyRegion> regions) {
    if (regions.empty()) {
        return;
    }
    if (HasPendingHleCopies()) {
        for (const auto& reg : regions) {
            if (reg.byte_size == 0) {
                continue;
            }
            if (PendingHleCopiesConflict(reg.dst_va, reg.byte_size, true) ||
                PendingHleCopiesConflict(reg.src_va, reg.byte_size, false)) {
                FlushPendingHleCopies(*this);
                break;
            }
        }
    }

    if (direct_buffers.NeedsProcessEvents(scheduler.IsRendering())) [[unlikely]] {
        direct_buffers.ProcessEvents(memory);
    }

    if (regions.size() == 1) {
        const auto& r0 = regions[0];
        if (r0.byte_size >= 4096 && r0.dst_va && r0.src_va &&
            r0.reserved != gx_direct_vk::kCopyFlagKnownCpuSource) {
            const u64 cur_tex_gen = texture_cache.RegistryGeneration() + 1ULL;
            const size_t slot = static_cast<size_t>(
                (((r0.src_va >> 12) * 0x9E3779B97F4A7C15ULL) ^
                 ((r0.dst_va >> 12) * 0xBF58476D1CE4E5B9ULL)) &
                (kDirectBufImgCopyMemoSlots - 1));
            const auto& m = direct_buf_img_copy_memo[slot];
            if (m.tex_gen == cur_tex_gen && m.src_va == r0.src_va && m.dst_va == r0.dst_va &&
                m.byte_size == r0.byte_size && m.src_id && m.dst_id &&
                !VideoCore::DirectBuffers::OverlapsNativeOwnedRange(r0.dst_va, r0.byte_size)) {
                auto& src_img = texture_cache.GetImage(m.src_id);
                auto& dst_img = texture_cache.GetImage(m.dst_id);
                if (VideoCore::True(dst_img.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
                    texture_cache.DemoteDirectImmutable(m.dst_id);
                }
                runtime.CopyColorAndDepth(&src_img, &dst_img);
                dst_img.gpu_write_tick = scheduler.CurrentTick();
                return;
            }
        }
    }

    static const bool v7_inpass_rename =
        gx_direct_vk::EnabledV7Sub(gx_direct_vk::kV7Sub_StageAFastConstAndPrep);
    static const bool n1_native_bufs =
        gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN1_NativeBuffers);

    // N1.2b: Zero-RenderPass-break native VkBuffer renaming for FlushBufferUpdates_A/B
    // (`DEFAULT` ConstantBuffers and `DEFAULT` buffers updated from CPU / cueHeap).
    static thread_local std::vector<u8> native_handled;
    static thread_local std::vector<VideoCore::DirectBuffers::NativeCopyRegion> nat_regs;
    if (n1_native_bufs && !VideoCore::GuestInPlace() && !VideoCore::BufferCache::LayerActive()) {
        native_handled.resize(regions.size());
        nat_regs.resize(regions.size());
        size_t active_count = 0;
        for (size_t idx = 0; idx < regions.size(); ++idx) {
            const auto& reg = regions[idx];
            const u32 sz = (reg.dst_va && reg.src_va) ? reg.byte_size : 0u;
            nat_regs[idx] = {
                .dst_va = reg.dst_va,
                .src_va = reg.src_va,
                .byte_size = sz,
                .flags = reg.reserved,
            };
            if (sz != 0) {
                ++active_count;
            }
        }
        if (active_count == 0) {
            return;
        }
        direct_buffers.StageNativeCpuCopyBatch(
            std::span<const VideoCore::DirectBuffers::NativeCopyRegion>{nat_regs.data(),
                                                                        nat_regs.size()},
            std::span<u8>{native_handled.data(), native_handled.size()}, buffer_cache,
            texture_cache, memory);
        size_t handled_count = 0;
        for (size_t idx = 0; idx < regions.size(); ++idx) {
            if (nat_regs[idx].byte_size != 0 && native_handled[idx] != 0u) {
                ++handled_count;
            }
        }
        if (handled_count == active_count) {
            return;
        }
    } else {
        native_handled.clear();
    }

    const auto is_native_handled = [](size_t idx) noexcept {
        return idx < native_handled.size() && native_handled[idx] != 0u;
    };

    struct ResolvedBufCopy {
        const VideoCore::Buffer* src_buf;
        const VideoCore::Buffer* dst_buf;
        u64 src_off;
        u64 dst_off;
        u32 size;
    };
    static thread_local std::vector<ResolvedBufCopy> resolved_copies;
    resolved_copies.clear();
    if (resolved_copies.capacity() < regions.size()) {
        resolved_copies.reserve(regions.size());
    }

    const auto ranges_overlap = [](u64 a_off, u64 a_sz, u64 b_off, u64 b_sz) noexcept {
        return a_off < (b_off + b_sz) && b_off < (a_off + a_sz);
    };

    // V7.2: While inside an active RenderPass (e.g. 2560x1440 6-MRT G-Buffer or Lighting),
    // rename remaining non-native transient `cueHeap -> dst_va` UpdateSubresource buffer copies into
    // `stream_buffer` without calling `scheduler.EndRendering()`, coalescing the `arena` writeback
    // once when the RenderPass naturally ends.
    if (v7_inpass_rename && scheduler.IsRendering() &&
        !scheduler.GetRenderState().secondary_contents && !VideoCore::GuestInPlace() &&
        !VideoCore::BufferCache::LayerActive()) {
        static thread_local std::vector<VideoCore::BufferCache::InPassCopySlice> inpass_slices;
        inpass_slices.clear();
        const u64 max_slice_bytes = n1_native_bufs ? 512_KB : 64_KB;
        const u64 max_batch_bytes = n1_native_bufs ? 4_MB : 512_KB;
        u64 total_inpass_bytes = 0;
        bool all_eligible = true;
        for (size_t idx = 0; idx < regions.size(); ++idx) {
            if (is_native_handled(idx)) {
                continue;
            }
            const auto& reg = regions[idx];
            if (!reg.dst_va || !reg.src_va || reg.byte_size == 0) {
                continue;
            }
            const bool known_cpu_src =
                (reg.reserved == gx_direct_vk::kCopyFlagKnownCpuSource) &&
                !VideoCore::DirectBuffers::OverlapsNativeOwnedRange(reg.src_va, reg.byte_size) &&
                !direct_buffers.OverlapsLiveEntry(reg.src_va, reg.byte_size);
            const bool valid_cpu_src =
                VideoCore::DirectBuffers::IsTransientCueHeap(reg.src_va, reg.byte_size) ||
                (n1_native_bufs && memory->ClampRangeSize(reg.src_va, reg.byte_size) == reg.byte_size);
            if (reg.byte_size > max_slice_bytes || !valid_cpu_src ||
                (n1_native_bufs &&
                 (VideoCore::DirectBuffers::OverlapsNativeOwnedRange(reg.dst_va, reg.byte_size) ||
                  direct_buffers.OverlapsLiveEntry(reg.dst_va, reg.byte_size))) ||
                (!known_cpu_src &&
                 (buffer_cache.IsRegionGpuModified(reg.src_va, reg.byte_size) ||
                  texture_cache.HasOverlappingImage(reg.src_va, reg.byte_size))) ||
                texture_cache.HasOverlappingImage(reg.dst_va, reg.byte_size) ||
                texture_cache.IsMeta(reg.dst_va)) {
                all_eligible = false;
                break;
            }
            for (size_t prev = 0; prev < idx; ++prev) {
                const auto& pr = regions[prev];
                if (pr.dst_va && pr.byte_size != 0 &&
                    ranges_overlap(reg.src_va, reg.byte_size, pr.dst_va, pr.byte_size)) {
                    all_eligible = false;
                    break;
                }
            }
            if (!all_eligible) {
                break;
            }
            const u64 aligned_off = (total_inpass_bytes + 15ULL) & ~15ULL;
            const u64 padded_slice = (static_cast<u64>(reg.byte_size) + 15ULL) & ~15ULL;
            if (aligned_off + padded_slice > max_batch_bytes) {
                all_eligible = false;
                break;
            }
            inpass_slices.push_back(VideoCore::BufferCache::InPassCopySlice{
                .src_va = reg.src_va,
                .dst_va = reg.dst_va,
                .byte_size = reg.byte_size,
                .rel_offset = static_cast<u32>(aligned_off),
            });
            total_inpass_bytes = aligned_off + padded_slice;
        }
        if (all_eligible && !inpass_slices.empty()) {
            for (const auto& s : inpass_slices) {
                direct_buffers.OnGpuWrite(s.dst_va, s.byte_size);
            }
            if (buffer_cache.StageInPassCueCopies(inpass_slices, total_inpass_bytes)) {
                return;
            }
        }
    }

    static thread_local std::vector<VideoCore::BufferCache::TransientHostSlice> transient_slices;
    static thread_local std::vector<s32> transient_index_by_reg;
    transient_slices.clear();
    transient_index_by_reg.assign(regions.size(), -1);
    const VideoCore::Buffer* transient_buf = nullptr;
    u64 transient_base_off = 0;

    if (!VideoCore::GuestInPlace()) {
        u64 total_transient_bytes = 0;
        for (size_t idx = 0; idx < regions.size(); ++idx) {
            if (is_native_handled(idx)) {
                continue;
            }
            const auto& reg = regions[idx];
            if (!reg.dst_va || !reg.src_va || reg.byte_size == 0) {
                continue;
            }
            const bool known_cpu_src =
                (reg.reserved == gx_direct_vk::kCopyFlagKnownCpuSource) &&
                !VideoCore::DirectBuffers::OverlapsNativeOwnedRange(reg.src_va, reg.byte_size) &&
                !direct_buffers.OverlapsLiveEntry(reg.src_va, reg.byte_size);
            if (!VideoCore::DirectBuffers::IsTransientCueHeap(reg.src_va, reg.byte_size) ||
                (!known_cpu_src && buffer_cache.IsRegionGpuModified(reg.src_va, reg.byte_size)) ||
                buffer_cache.HasCueStreamMemo(reg.src_va, reg.byte_size)) {
                continue;
            }
            bool written_earlier_in_batch = false;
            for (size_t prev = 0; prev < idx; ++prev) {
                const auto& pr = regions[prev];
                if (pr.dst_va && pr.byte_size != 0 &&
                    ranges_overlap(reg.src_va, reg.byte_size, pr.dst_va, pr.byte_size)) {
                    written_earlier_in_batch = true;
                    break;
                }
            }
            if (written_earlier_in_batch) {
                continue;
            }
            const u64 aligned_off = (total_transient_bytes + 15ULL) & ~15ULL;
            if (aligned_off + reg.byte_size > std::numeric_limits<u32>::max()) {
                break;
            }
            transient_index_by_reg[idx] = static_cast<s32>(transient_slices.size());
            transient_slices.push_back(VideoCore::BufferCache::TransientHostSlice{
                .src_va = reg.src_va,
                .byte_size = reg.byte_size,
                .staging_rel_offset = static_cast<u32>(aligned_off),
            });
            total_transient_bytes = aligned_off + reg.byte_size;
        }
        if (!transient_slices.empty()) {
            std::tie(transient_buf, transient_base_off) =
                buffer_cache.StageTransientHostBatch(transient_slices, total_transient_bytes);
        }
    }

    const bool full_ov = GpuBarrierCoalesce();
    bool wrote_native_buf = false;
    const auto flush_resolved = [&] {
        if (resolved_copies.empty()) {
            return;
        }
        const VideoCore::Buffer* batch_src = nullptr;
        const VideoCore::Buffer* batch_dst = nullptr;
        std::array<vk::BufferCopy, 128> batch_copies{};
        u32 batch_count = 0;
        const auto flush_batch = [&] {
            if (batch_count != 0) {
                runtime.CopyBuffer(batch_src, batch_dst,
                                   std::span{batch_copies.data(), batch_count});
                batch_count = 0;
            }
        };
        for (const auto& item : resolved_copies) {
            bool can_coalesce =
                (batch_count > 0 && item.src_buf == batch_src && item.dst_buf == batch_dst);
            if (item.src_buf == item.dst_buf &&
                ranges_overlap(item.src_off, item.size, item.dst_off, item.size)) {
                can_coalesce = false;
            }
            if (can_coalesce) {
                for (u32 i = 0; i < batch_count; ++i) {
                    const auto& prev = batch_copies[i];
                    if (ranges_overlap(item.dst_off, item.size, prev.dstOffset, prev.size) ||
                        (item.src_buf == batch_dst &&
                         ranges_overlap(item.src_off, item.size, prev.dstOffset, prev.size)) ||
                        (item.dst_buf == batch_src &&
                         ranges_overlap(item.dst_off, item.size, prev.srcOffset, prev.size))) {
                        can_coalesce = false;
                        break;
                    }
                }
            }
            if (can_coalesce && full_ov) {
                auto& last = batch_copies[batch_count - 1];
                if (last.srcOffset + last.size == item.src_off &&
                    last.dstOffset + last.size == item.dst_off) {
                    last.size += item.size;
                    continue;
                }
            }
            if (!can_coalesce || batch_count >= batch_copies.size()) {
                flush_batch();
                batch_src = item.src_buf;
                batch_dst = item.dst_buf;
            }
            batch_copies[batch_count++] = vk::BufferCopy{
                .srcOffset = item.src_off,
                .dstOffset = item.dst_off,
                .size = item.size,
            };
        }
        flush_batch();
        resolved_copies.clear();
    };

    for (size_t idx = 0; idx < regions.size(); ++idx) {
        if (is_native_handled(idx)) {
            continue;
        }
        const auto& reg = regions[idx];
        if (!reg.dst_va || !reg.src_va || reg.byte_size == 0) {
            continue;
        }

        const s32 transient_idx = transient_index_by_reg[idx];
        const u64 lookup_max_tail = std::max<u64>(4_MB, reg.byte_size / 3);
        if (n1_native_bufs && !VideoCore::GuestInPlace() &&
            !VideoCore::BufferCache::LayerActive() &&
            (reg.byte_size < 4096 ||
             !texture_cache.FindImageFromRange(reg.src_va, reg.byte_size, true, lookup_max_tail))) {
            const auto [nat_dst, nat_dst_off] =
                direct_buffers.TryResolveWrite(reg.dst_va, reg.byte_size, /*full_overwrite=*/true,
                                               /*track_access=*/true, &texture_cache);
            if (nat_dst) {
                const VideoCore::Buffer* src_buf = nullptr;
                u64 src_off = 0;
                if ( transient_buf && transient_idx >= 0) {
                    const auto& slice = transient_slices[static_cast<size_t>(transient_idx)];
                    src_buf = transient_buf;
                    src_off = transient_base_off + slice.staging_rel_offset;
                } else {
                    u64 src_sz = reg.byte_size;
                    if (reg.reserved != gx_direct_vk::kCopyFlagKnownCpuSource &&
                        VideoCore::DirectBuffers::OverlapsNativeOwnedRange(reg.src_va,
                                                                           reg.byte_size)) {
                        std::tie(src_buf, src_off) =
                            direct_buffers.TryResolveReadClamped(reg.src_va, src_sz);
                    }
                    if (!src_buf || src_sz < reg.byte_size) {
                        std::tie(src_buf, src_off) =
                            buffer_cache.ObtainBuffer(reg.src_va, reg.byte_size, false);
                    }
                }
                if (src_buf) {
                    buffer_cache.NoteExternalGpuModified(reg.dst_va, reg.byte_size);
                    resolved_copies.push_back(ResolvedBufCopy{
                        src_buf, nat_dst, src_off, nat_dst_off, reg.byte_size});
                    wrote_native_buf = true;
                }
                continue;
            }
        }

        direct_buffers.OnGpuWrite(reg.dst_va, reg.byte_size);

        if (transient_buf && transient_idx >= 0) {
            const auto& slice = transient_slices[static_cast<size_t>(transient_idx)];
            texture_cache.InvalidateMemoryFromGPU(reg.dst_va, reg.byte_size);
            buffer_cache.force_writes_in_place = true;
            const auto [dst_buf, dst_off] =
                buffer_cache.ObtainBuffer(reg.dst_va, reg.byte_size, true, false, full_ov);
            buffer_cache.force_writes_in_place = false;
            if (!dst_buf) {
                continue;
            }
            resolved_copies.push_back(ResolvedBufCopy{
                transient_buf,
                dst_buf,
                transient_base_off + slice.staging_rel_offset,
                dst_off,
                reg.byte_size,
            });
            continue;
        }

        // Direct VkImage -> VkImage copy when the game copies render-target / depth / proxy texture
        // memory through its 1D compute buffer copy helpers (0x26b2d30 / 0x26b2670).
        // Scale tail allowance with resource size so 4K/8K D32SfloatS8Uint depth copies (where
        // S8 stencil + HTILE tail is ~8.9 MiB at 3840x2160) stay on the zero-upload VkImage path.
        if (reg.byte_size >= 4096) {
            if (reg.reserved != gx_direct_vk::kCopyFlagKnownCpuSource) {
                const u64 cur_tex_gen = texture_cache.RegistryGeneration() + 1ULL;
                const size_t slot = static_cast<size_t>(
                    (((reg.src_va >> 12) * 0x9E3779B97F4A7C15ULL) ^
                     ((reg.dst_va >> 12) * 0xBF58476D1CE4E5B9ULL)) &
                    (kDirectBufImgCopyMemoSlots - 1));
                const auto& m = direct_buf_img_copy_memo[slot];
                if (m.tex_gen == cur_tex_gen && m.src_va == reg.src_va && m.dst_va == reg.dst_va &&
                    m.byte_size == reg.byte_size && m.src_id && m.dst_id &&
                    !VideoCore::DirectBuffers::OverlapsNativeOwnedRange(reg.dst_va,
                                                                        reg.byte_size)) {
                    flush_resolved();
                    auto& src_img = texture_cache.GetImage(m.src_id);
                    auto& dst_img = texture_cache.GetImage(m.dst_id);
                    if (VideoCore::True(dst_img.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
                        texture_cache.DemoteDirectImmutable(m.dst_id);
                    }
                    runtime.CopyColorAndDepth(&src_img, &dst_img);
                    dst_img.gpu_write_tick = scheduler.CurrentTick();
                    continue;
                }
            }
            auto src_img_id =
                texture_cache.FindImageFromRange(reg.src_va, reg.byte_size, true, lookup_max_tail);
            auto dst_img_id =
                texture_cache.FindImageFromRange(reg.dst_va, reg.byte_size, false, lookup_max_tail);
            if (src_img_id && !dst_img_id) {
                const auto& src_img = texture_cache.GetImage(src_img_id);
                const u64 max_img_tail = std::max<u64>(4_MB, src_img.info.guest_size / 2);
                if (reg.byte_size >= src_img.info.guest_size &&
                    reg.byte_size - src_img.info.guest_size <= max_img_tail) {
                    VideoCore::TextureCache::ImageDesc dst_desc{};
                    dst_desc.info = src_img.info;
                    dst_desc.info.guest_address = reg.dst_va;
                    dst_desc.info.meta_info = {};
                    dst_desc.info.stencil_addr = 0;
                    dst_desc.info.stencil_size = 0;
                    dst_desc.type = src_img.info.props.is_depth
                                        ? VideoCore::TextureCache::BindingType::DepthTarget
                                        : VideoCore::TextureCache::BindingType::RenderTarget;
                    dst_img_id = texture_cache.FindImage(dst_desc, true);
                }
            }
            if (src_img_id && dst_img_id && src_img_id != dst_img_id) {
                auto& src_img = texture_cache.GetImage(src_img_id);
                auto& dst_img = texture_cache.GetImage(dst_img_id);
                const u64 image_size = src_img.info.guest_size;
                const u64 max_img_tail = std::max<u64>(4_MB, image_size / 2);
                if (image_size == dst_img.info.guest_size &&
                    src_img.info.pitch == dst_img.info.pitch && reg.byte_size >= image_size &&
                    reg.byte_size - image_size <= max_img_tail &&
                    src_img.info.num_bits == dst_img.info.num_bits) {
                    flush_resolved();
                    if (VideoCore::True(dst_img.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
                        texture_cache.DemoteDirectImmutable(dst_img_id);
                    }
                    runtime.CopyColorAndDepth(&src_img, &dst_img);
                    dst_img.gpu_write_tick = scheduler.CurrentTick();
                    bool copied_tail_buf = false;
                    if (const u64 tail = reg.byte_size - image_size) {
                        const VAddr src_tail = src_img.info.guest_address + image_size;
                        const VAddr dst_tail = dst_img.info.guest_address + image_size;
                        const auto tail_img_id =
                            texture_cache.FindImageFromRange(dst_tail, tail, false);
                        if (tail_img_id &&
                            texture_cache.GetImage(tail_img_id).info.pixel_format !=
                                vk::Format::eUndefined) {
                            const auto [tail_src_buf, tail_src_off] =
                                buffer_cache.ObtainBuffer(src_tail, u32(tail), false);
                            const auto [tail_dst_buf, tail_dst_off] =
                                buffer_cache.ObtainBuffer(dst_tail, u32(tail), true, false, full_ov);
                            const vk::BufferCopy tcopy{tail_src_off, tail_dst_off, tail};
                            runtime.CopyBuffer(tail_src_buf, tail_dst_buf, std::span{&tcopy, 1});
                            texture_cache.InvalidateMemoryFromGPU(dst_tail, tail);
                            copied_tail_buf = true;
                        }
                    }
                    if (!copied_tail_buf && reg.reserved != gx_direct_vk::kCopyFlagKnownCpuSource &&
                        !VideoCore::DirectBuffers::OverlapsNativeOwnedRange(reg.dst_va,
                                                                            reg.byte_size)) {
                        const size_t slot = static_cast<size_t>(
                            (((reg.src_va >> 12) * 0x9E3779B97F4A7C15ULL) ^
                             ((reg.dst_va >> 12) * 0xBF58476D1CE4E5B9ULL)) &
                            (kDirectBufImgCopyMemoSlots - 1));
                        direct_buf_img_copy_memo[slot] = DirectBufImgCopyMemo{
                            .src_va = reg.src_va,
                            .dst_va = reg.dst_va,
                            .byte_size = reg.byte_size,
                            .src_id = src_img_id,
                            .dst_id = dst_img_id,
                            .tex_gen = texture_cache.RegistryGeneration() + 1ULL,
                        };
                    }
                    continue;
                }
            }
        }

        texture_cache.InvalidateMemoryFromGPU(reg.dst_va, reg.byte_size);
        const VideoCore::Buffer* src_buf = nullptr;
        u64 src_off = 0;
        if (n1_native_bufs && reg.reserved != gx_direct_vk::kCopyFlagKnownCpuSource &&
            VideoCore::DirectBuffers::OverlapsNativeOwnedRange(reg.src_va, reg.byte_size)) {
            u64 src_sz = reg.byte_size;
            std::tie(src_buf, src_off) = direct_buffers.TryResolveReadClamped(reg.src_va, src_sz);
            if (!src_buf || src_sz < reg.byte_size) {
                src_buf = nullptr;
            }
        }
        buffer_cache.force_writes_in_place = true;
        if (!src_buf) {
            std::tie(src_buf, src_off) = buffer_cache.ObtainBuffer(reg.src_va, reg.byte_size, false);
        }
        const auto [dst_buf, dst_off] =
            buffer_cache.ObtainBuffer(reg.dst_va, reg.byte_size, true, false, full_ov);
        buffer_cache.force_writes_in_place = false;
        if (!src_buf || !dst_buf) {
            continue;
        }
        resolved_copies.push_back(
            ResolvedBufCopy{src_buf, dst_buf, src_off, dst_off, reg.byte_size});
    }
    flush_resolved();
    (void)wrote_native_buf;
}

void Rasterizer::DirectFillBuffer(VAddr dst, u32 num_bytes, u32 value) {
    if (!dst || num_bytes == 0 || ((dst | num_bytes) % 4) != 0) {
        return;
    }
    if (HasPendingHleCopies() && PendingHleCopiesConflict(dst, num_bytes, true)) {
        FlushPendingHleCopies(*this);
    }

    // 1. Metadata (CMASK / HTILE) fast clear: updates tracked state without touching buffers.
    if (texture_cache.ClearMeta(dst)) {
        begin_memo.valid = false;
        direct_buffers.OnGpuWrite(dst, num_bytes);
        return;
    }

    // 2. Direct VkImage / slice clear when 0x26b5380 clears a tiled color render target in VRAM.
    if (num_bytes >= 4096) {
        constexpr u64 MaxClearTail = 512_KB;
        constexpr u32 kVec4Bits = 128u;
        const u32 equiv_groups = u32((num_bytes + 2047u) / 2048u);
        using ClearTemplateVec = boost::container::static_vector<VideoCore::ImageInfo, 8>;
        thread_local std::unique_ptr<ClearTemplateVec> clear_templates_ptr;
        if (!clear_templates_ptr) [[unlikely]] {
            clear_templates_ptr = std::make_unique<ClearTemplateVec>();
        }
        auto& clear_templates = *clear_templates_ptr;
        s32 slice_layer = -1;
        auto image_id = texture_cache.FindImageFromRange(dst, num_bytes, false, MaxClearTail);
        if (image_id) {
            const auto& cand = texture_cache.GetImage(image_id);
            if (num_bytes < cand.info.guest_size) {
                image_id = {};
            }
        }
        if (!image_id) {
            std::tie(image_id, slice_layer) =
                texture_cache.FindImageSliceFromRange(dst, num_bytes);
        }
        if (!image_id && equiv_groups >= 4096) {
            for (const auto& tmpl : clear_templates) {
                if (tmpl.guest_size == num_bytes && (value == 0u || tmpl.num_bits == kVec4Bits)) {
                    VideoCore::TextureCache::ImageDesc dst_desc{};
                    dst_desc.info = tmpl;
                    dst_desc.info.guest_address = dst;
                    dst_desc.info.meta_info = {};
                    dst_desc.info.stencil_addr = 0;
                    dst_desc.info.stencil_size = 0;
                    dst_desc.type = VideoCore::TextureCache::BindingType::RenderTarget;
                    image_id = texture_cache.FindImage(dst_desc, true);
                    break;
                }
            }
        }
        if (image_id) {
            auto& image = texture_cache.GetImage(image_id);
            const bool size_ok =
                slice_layer >= 0 ||
                (num_bytes >= image.info.guest_size &&
                 num_bytes - image.info.guest_size <= MaxClearTail);
            const bool fmt_ok =
                !image.info.props.is_depth && (value == 0u || image.info.num_bits == kVec4Bits);
            if (size_ok && fmt_ok) {
                direct_buffers.OnGpuWrite(dst, num_bytes);
                if (slice_layer < 0 && equiv_groups >= 4096 &&
                    image.info.resources.levels == 1 && image.info.resources.layers == 1 &&
                    image.info.guest_size == num_bytes) {
                    bool known = false;
                    for (auto& tmpl : clear_templates) {
                        if (tmpl.guest_size == image.info.guest_size &&
                            tmpl.num_bits == image.info.num_bits) {
                            tmpl = image.info;
                            known = true;
                            break;
                        }
                    }
                    if (!known && clear_templates.size() < clear_templates.capacity()) {
                        clear_templates.push_back(image.info);
                    }
                }
                const float f = std::bit_cast<float>(value);
                const vk::ClearValue clear{
                    .color = {.float32 = std::array<float, 4>{f, f, f, f}},
                };
                const VideoCore::SubresourceRange range =
                    slice_layer >= 0
                        ? VideoCore::SubresourceRange{
                              .base = {.level = 0, .layer = u32(slice_layer)},
                              .extent = {.levels = 1, .layers = 1}}
                        : VideoCore::SubresourceRange{
                              .base = {.level = 0, .layer = 0},
                              .extent = image.info.resources};
                if (VideoCore::True(image.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
                    texture_cache.DemoteDirectImmutable(image_id);
                }
                runtime.ClearImage(&image, range, clear);
                image.gpu_write_tick = scheduler.CurrentTick();
                return;
            }
        }
    }

    if (direct_buffers.NeedsProcessEvents(scheduler.IsRendering())) [[unlikely]] {
        direct_buffers.ProcessEvents(memory);
    }

    static const bool n1_native_bufs =
        gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN1_NativeBuffers);
    if (n1_native_bufs && !VideoCore::GuestInPlace() && !VideoCore::BufferCache::LayerActive()) {
        const auto [nat_dst, nat_off] =
            direct_buffers.TryResolveWrite(dst, num_bytes, /*full_overwrite=*/true,
                                           /*track_access=*/true, &texture_cache);
        if (nat_dst) {
            buffer_cache.NoteExternalGpuModified(dst, num_bytes);
            runtime.FillBuffer(nat_dst, nat_off, num_bytes, value);
            return;
        }
    }

    direct_buffers.OnGpuWrite(dst, num_bytes);

    // 3. Regular GPU buffer clear (marks gpu_modified_ranges via ObtainBuffer(..., true)).
    const auto [dst_buf, dst_off] =
        buffer_cache.ObtainBuffer(dst, num_bytes, true, false, GpuBarrierCoalesce());
    if (dst_buf) {
        runtime.FillBuffer(dst_buf, dst_off, num_bytes, value);
    }
}

void Rasterizer::DirectClearColorImage(const DirectClearColorArgs& args) {
    if (!args.dst_va || args.byte_size == 0 || args.num_bits == 0) {
        return;
    }
    FlushDeferredBilateralCopy();
    if (HasPendingHleCopies() && PendingHleCopiesConflict(args.dst_va, args.byte_size, true)) {
        FlushPendingHleCopies(*this);
    }

    vk::ClearValue clear{};
    std::memcpy(clear.color.uint32.data(), args.clear_rgba, sizeof(args.clear_rgba));

    constexpr u64 MaxClearTail = 512_KB;
    const u32 bytes_per_elem = std::max(args.num_bits / 8u, 1u);
    const u32 equiv_groups = u32((args.byte_size + 128u * bytes_per_elem - 1u) / (128u * bytes_per_elem));
    using ClearTemplateVec = boost::container::static_vector<VideoCore::ImageInfo, 8>;
    thread_local std::unique_ptr<ClearTemplateVec> clear_templates_ptr;
    if (!clear_templates_ptr) [[unlikely]] {
        clear_templates_ptr = std::make_unique<ClearTemplateVec>();
    }
    auto& clear_templates = *clear_templates_ptr;

    s32 slice_layer = -1;
    auto image_id = texture_cache.FindImageFromRange(args.dst_va, args.byte_size, false, MaxClearTail);
    if (image_id) {
        const auto& cand = texture_cache.GetImage(image_id);
        if (args.byte_size < cand.info.guest_size) {
            image_id = {};
        }
    }
    if (!image_id) {
        std::tie(image_id, slice_layer) =
            texture_cache.FindImageSliceFromRange(args.dst_va, args.byte_size);
    }
    if (!image_id && equiv_groups >= 4096) {
        for (const auto& tmpl : clear_templates) {
            if (tmpl.guest_size == args.byte_size && tmpl.num_bits == args.num_bits) {
                VideoCore::TextureCache::ImageDesc dst_desc{};
                dst_desc.info = tmpl;
                dst_desc.info.guest_address = args.dst_va;
                dst_desc.info.meta_info = {};
                dst_desc.info.stencil_addr = 0;
                dst_desc.info.stencil_size = 0;
                dst_desc.type = VideoCore::TextureCache::BindingType::RenderTarget;
                image_id = texture_cache.FindImage(dst_desc, true);
                break;
            }
        }
    }
    if (image_id) {
        auto& image = texture_cache.GetImage(image_id);
        const bool size_ok =
            slice_layer >= 0 ||
            (args.byte_size >= image.info.guest_size &&
             args.byte_size - image.info.guest_size <= MaxClearTail);
        const bool fmt_ok = !image.info.props.is_depth && image.info.num_bits == args.num_bits;
        if (size_ok && fmt_ok) {
            if (slice_layer < 0 && equiv_groups >= 4096 &&
                image.info.resources.levels == 1 && image.info.resources.layers == 1 &&
                image.info.guest_size == args.byte_size) {
                bool known = false;
                for (auto& tmpl : clear_templates) {
                    if (tmpl.guest_size == image.info.guest_size &&
                        tmpl.num_bits == image.info.num_bits) {
                        tmpl = image.info;
                        known = true;
                        break;
                    }
                }
                if (!known && clear_templates.size() < clear_templates.capacity()) {
                    clear_templates.push_back(image.info);
                }
            }
            const VideoCore::SubresourceRange range =
                slice_layer >= 0
                    ? VideoCore::SubresourceRange{
                          .base = {.level = 0, .layer = u32(slice_layer)},
                          .extent = {.levels = 1, .layers = 1}}
                    : VideoCore::SubresourceRange{
                          .base = {.level = 0, .layer = 0},
                          .extent = image.info.resources};
            if (vsm_blur_batcher && vsm_blur_batcher->HasPendingCopyBacks()) {
                if ((slice_layer < 0 && vsm_blur_batcher->ConflictsWithImage(image_id)) ||
                    (slice_layer >= 0 &&
                     vsm_blur_batcher->ConflictsWithCopyBack(image_id, 0u, u32(slice_layer)))) {
                    vsm_blur_batcher->FlushCopyBacks(false);
                }
            }
            if (VideoCore::True(image.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
                texture_cache.DemoteDirectImmutable(image_id);
            }
            if (TryHandleLocalShadowStaticClearColor(image_id, image, range)) {
                return;
            }
            if (pending_cmb_albedo.active) [[unlikely]] {
                OnDirectClearImageForCmbAlbedo(image_id);
            }
            runtime.ClearImage(&image, range, clear);
            image.gpu_write_tick = scheduler.CurrentTick();
            return;
        }
    }

    // Exact Gcn::Image T# fallback when the surface has not been bound as an attachment yet.
    Gcn::Image gcn_img{};
    std::memcpy(&gcn_img, args.tsharp, sizeof(gcn_img));
    if (gcn_img.Valid() && !Gcn::IsBlockCoded(gcn_img.GetDataFmt())) {
        Shader::ImageResource res_desc{};
        res_desc.is_written = true;
        res_desc.needs_native = true;
        VideoCore::TextureCache::ImageDesc img_desc{gcn_img, res_desc};
        const auto resolved_id = texture_cache.FindImage(img_desc);
        if (resolved_id) {
            auto& image = texture_cache.GetImage(resolved_id);
            if (!image.info.props.is_depth) {
                const u32 mip = std::min(img_desc.view_info.range.base.level,
                                         image.info.resources.levels - 1);
                const u32 layer = std::min(img_desc.view_info.range.base.layer,
                                           image.info.resources.layers - 1);
                const VideoCore::SubresourceRange range{
                    .base = {.level = mip, .layer = layer},
                    .extent = {.levels = 1, .layers = 1},
                };
                if (vsm_blur_batcher &&
                    vsm_blur_batcher->ConflictsWithCopyBack(resolved_id, mip, layer)) {
                    vsm_blur_batcher->FlushCopyBacks();
                }
                if (VideoCore::True(image.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
                    texture_cache.DemoteDirectImmutable(resolved_id);
                }
                if (TryHandleLocalShadowStaticClearColor(resolved_id, image, range)) {
                    return;
                }
                if (pending_cmb_albedo.active) [[unlikely]] {
                    OnDirectClearImageForCmbAlbedo(resolved_id);
                }
                runtime.ClearImage(&image, range, clear);
                image.gpu_write_tick = scheduler.CurrentTick();
                return;
            }
        }
    }

    if ((args.clear_rgba[0] | args.clear_rgba[1] | args.clear_rgba[2] | args.clear_rgba[3]) == 0u &&
        ((args.dst_va | args.byte_size) % 4) == 0) {
        DirectFillBuffer(args.dst_va, args.byte_size, 0u);
    }
}

void Rasterizer::FlushDeferredVsmCopy() {
    if (!vsm_blur_batcher) {
        return;
    }
    VsmBlurBatcher::DeferredCopy copy{};
    if (!vsm_blur_batcher->TakeDeferredCopy(copy)) {
        return;
    }
    pending_tex_copies.push_back(copy.args);
    FlushPendingTextureRegionCopies();
}

void Rasterizer::FlushVsmBlurCopyBacks(bool allow_async) {
    if (!vsm_blur_batcher) {
        return;
    }
    if (vsm_blur_batcher->HasPendingCopyBacks()) {
        vsm_blur_batcher->FlushCopyBacks(allow_async);
    }
    if (!allow_async && vsm_blur_batcher->HasInFlightAsync()) {
        vsm_blur_batcher->AcquireAsyncOnGraphics();
    }
}

void Rasterizer::FlushDeferredBilateralCopy() {
    if (bilateral_blur && bilateral_blur->HasDeferredCopy()) [[unlikely]] {
        bilateral_blur->FlushDeferredCopy();
    }
}

void Rasterizer::MaterializePendingCmbAlbedo(bool transit_dst_sampled) {
    if (!pending_cmb_albedo.active) {
        return;
    }
    const PendingLightCmbAlbedo p = pending_cmb_albedo;
    pending_cmb_albedo = {};
    auto* dst_img = texture_cache.TryGetImage(p.dst_id, p.dst_uid);
    auto* irrad_img = texture_cache.TryGetImage(p.irrad_id, p.irrad_uid);
    auto* albedo_img = texture_cache.TryGetImage(p.albedo_id, p.albedo_uid);
    if (!dst_img || !irrad_img || !albedo_img || !p.irrad_view || !p.albedo_view) {
        return;
    }
    if (!cmb_albedo_pipe) {
        const vk::Device dev = instance.GetDevice();
        const std::array<vk::DescriptorSetLayoutBinding, 3> bindings{{
            {0, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
            {1, vk::DescriptorType::eSampledImage, 1, vk::ShaderStageFlagBits::eCompute},
            {2, vk::DescriptorType::eStorageImage, 1, vk::ShaderStageFlagBits::eCompute},
        }};
        cmb_albedo_dsl = Check<"cmb albedo dsl">(dev.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = u32(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange pc_range{
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(u32) * 2u,
        };
        const vk::DescriptorSetLayout dsl = *cmb_albedo_dsl;
        cmb_albedo_layout = Check<"cmb albedo layout">(dev.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &dsl,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &pc_range,
        }));
        const vk::ShaderModule cs = CompileSPV(LIGHT_CMB_ALBEDO_COMP, dev);
        ASSERT(cs);
        cmb_albedo_pipe = Check<"cmb albedo pipe">(dev.createComputePipelineUnique(
            {}, {.stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                           .module = cs,
                           .pName = "main"},
                 .layout = *cmb_albedo_layout}));
        dev.destroyShaderModule(cs);
    }

    scheduler.EndRendering();
    last_begin_memo_hit = false;
    begin_memo.valid = false;

    const VideoCore::SubresourceRange one_range{.base = {0u, 0u}, .extent = {1u, 1u}};
    VideoCore::ImageViewInfo dst_sv_info{};
    dst_sv_info.type = Gcn::ImageType::Color2D;
    dst_sv_info.format = vk::Format::eR16G16B16A16Sfloat;
    dst_sv_info.range = one_range;
    dst_sv_info.is_storage = true;

    vk::ImageLayout irrad_l = vk::ImageLayout::eShaderReadOnlyOptimal;
    vk::ImageLayout albedo_l = vk::ImageLayout::eShaderReadOnlyOptimal;
    vk::ImageView dst_storage_view{};
    const bool irrad_is_proxy =
        scene_targets && scene_targets->OwnsView(irrad_img->image_uid, p.irrad_view);
    const bool albedo_is_proxy =
        scene_targets && scene_targets->OwnsView(albedo_img->image_uid, p.albedo_view);
    const bool dst_is_proxy =
        p.use_proxy && scene_targets && scene_targets->Reduced() && scene_targets->Eligible(*dst_img);
    bool need_raw_barrier = false;
    if (irrad_is_proxy) {
        irrad_l = scene_targets->PrepareSample(*irrad_img, 0u);
    } else if (irrad_img->backing) {
        runtime.Transit(irrad_img, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead, one_range);
        need_raw_barrier = true;
    } else {
        return;
    }
    if (albedo_is_proxy) {
        albedo_l = scene_targets->PrepareSample(*albedo_img, 0u);
    } else if (albedo_img->backing) {
        runtime.Transit(albedo_img, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderRead, one_range);
        need_raw_barrier = true;
    } else {
        return;
    }
    if (dst_is_proxy) {
        const auto dp = scene_targets->StorageWrite(p.dst_id, dst_sv_info);
        dst_storage_view = dp.view;
    } else if (dst_img->backing) {
        runtime.Transit(dst_img, vk::ImageLayout::eGeneral,
                        vk::PipelineStageFlagBits2::eComputeShader,
                        vk::AccessFlagBits2::eShaderWrite, one_range);
        need_raw_barrier = true;
        dst_storage_view = *dst_img->FindView(dst_sv_info).image_view;
    }
    if (need_raw_barrier) {
        runtime.FlushBarriers();
    }
    if (!dst_storage_view) {
        return;
    }
    const vk::Pipeline pipe = *cmb_albedo_pipe;
    const vk::PipelineLayout layout = *cmb_albedo_layout;
    const std::array<u32, 2> dims{p.width, p.height};
    const u32 gx = (p.width + 15u) / 16u;
    const u32 gy = (p.height + 15u) / 16u;
    scheduler.Record([pipe, layout, iv = p.irrad_view, il = irrad_l, av = p.albedo_view,
                      al = albedo_l, dv = dst_storage_view, dims, gx, gy](vk::CommandBuffer cmd) {
        const vk::DescriptorImageInfo ii{VK_NULL_HANDLE, iv, il};
        const vk::DescriptorImageInfo ai{VK_NULL_HANDLE, av, al};
        const vk::DescriptorImageInfo di{VK_NULL_HANDLE, dv, vk::ImageLayout::eGeneral};
        const std::array<vk::WriteDescriptorSet, 3> writes{{
            {.dstBinding = 0,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .pImageInfo = &ii},
            {.dstBinding = 1,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .pImageInfo = &ai},
            {.dstBinding = 2,
             .descriptorCount = 1,
             .descriptorType = vk::DescriptorType::eStorageImage,
             .pImageInfo = &di},
        }};
        cmd.bindPipeline(vk::PipelineBindPoint::eCompute, pipe);
        cmd.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, layout, 0, writes);
        cmd.pushConstants(layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(dims), dims.data());
        cmd.dispatch(gx, gy, 1u);
    });
    scheduler.BumpPushConstantsEpoch();
    dst_img->flags =
        (dst_img->flags | VideoCore::ImageFlagBits::GpuModified) &
        ~VideoCore::ImageFlagBits::CpuUploadedTex;
    dst_img->gpu_write_tick = scheduler.CurrentTick();
    if (transit_dst_sampled) {
        if (dst_is_proxy && scene_targets->ProxyCurrent(*dst_img, 0u, 1u)) {
            scene_targets->PrepareSample(*dst_img, 0u);
        } else if (dst_img->backing) {
            runtime.Transit(dst_img, vk::ImageLayout::eShaderReadOnlyOptimal,
                            vk::PipelineStageFlagBits2::eFragmentShader |
                                vk::PipelineStageFlagBits2::eComputeShader,
                            vk::AccessFlagBits2::eShaderRead, one_range);
            runtime.FlushBarriers();
        }
    }
    if (!cmb_albedo_mat_logged) {
        cmb_albedo_mat_logged = true;
        std::printf("PassFusion: ps_8650418f (GXLightCmbAlbedo) compute HLE materialized "
                    "(%ux%u, post_composite=%d)\n",
                    p.width, p.height, p.consumed_by_composite ? 1 : 0);
    }
}

void Rasterizer::CheckPendingCmbAlbedoForActiveDraw() {
    if (!pending_cmb_albedo.active) {
        return;
    }
    bool writes_dst = false;
    bool writes_src = false;
    for (u32 i = 0; i < 8u; ++i) {
        const auto cid = cb_descs[i].first;
        if (!cid) {
            continue;
        }
        if (cid == pending_cmb_albedo.dst_id) {
            writes_dst = true;
        }
        if (cid == pending_cmb_albedo.irrad_id || cid == pending_cmb_albedo.albedo_id) {
            writes_src = true;
        }
    }
    bool reads_dst = false;
    for (u32 wi = 0u; wi < set_write_index; ++wi) {
        const auto& w = set_writes[wi];
        if ((w.descriptorType == vk::DescriptorType::eSampledImage ||
             w.descriptorType == vk::DescriptorType::eStorageImage) &&
            w.pImageInfo && w.pImageInfo->imageView) {
            const vk::ImageView v = w.pImageInfo->imageView;
            if (v == pending_cmb_albedo.dst_view) {
                reads_dst = true;
                break;
            }
            if (auto* dst_img =
                    texture_cache.TryGetImage(pending_cmb_albedo.dst_id, pending_cmb_albedo.dst_uid);
                dst_img && dst_img->backing) {
                if (scene_targets && scene_targets->OwnsView(dst_img->image_uid, v)) {
                    reads_dst = true;
                    break;
                }
                for (const auto vid : dst_img->backing->image_view_ids) {
                    if (*texture_cache.GetImageView(vid).image_view == v) {
                        reads_dst = true;
                        break;
                    }
                }
                if (reads_dst) {
                    break;
                }
            }
        }
    }
    if (reads_dst) {
        MaterializePendingCmbAlbedo(/*transit_dst_sampled=*/true);
        return;
    }
    if (writes_dst) {
        pending_cmb_albedo = {};
        return;
    }
    if (writes_src) {
        if (pending_cmb_albedo.consumed_by_composite) {
            pending_cmb_albedo = {};
        } else {
            MaterializePendingCmbAlbedo(/*transit_dst_sampled=*/false);
        }
    }
}

void Rasterizer::OnDirectClearImageForCmbAlbedo(VideoCore::ImageId image_id) {
    if (!pending_cmb_albedo.active) {
        return;
    }
    if (image_id == pending_cmb_albedo.dst_id) {
        pending_cmb_albedo = {};
    } else if (image_id == pending_cmb_albedo.irrad_id ||
               image_id == pending_cmb_albedo.albedo_id) {
        if (pending_cmb_albedo.consumed_by_composite) {
            pending_cmb_albedo = {};
        } else {
            MaterializePendingCmbAlbedo(/*transit_dst_sampled=*/false);
        }
    }
}

void Rasterizer::FinalizePendingCmbAlbedoOnBoundary() {
    if (!pending_cmb_albedo.active) {
        return;
    }
    if (pending_cmb_albedo.consumed_by_composite) {
        pending_cmb_albedo = {};
    } else {
        MaterializePendingCmbAlbedo(/*transit_dst_sampled=*/false);
    }
}

void Rasterizer::DirectCopyTextureRegion(const DirectCopyTextureRegionArgs& args) {
    if (args.copy_w == 0 || args.copy_h == 0 || args.copy_d == 0) {
        return;
    }
    FlushDeferredBilateralCopy();
    if (pending_cmb_albedo.active && !pending_cmb_albedo.consumed_by_composite) [[unlikely]] {
        MaterializePendingCmbAlbedo(/*transit_dst_sampled=*/false);
    }
    if (vsm_blur_batcher && vsm_blur_batcher->HasDeferredCopy()) {
        FlushDeferredVsmCopy();
    }
    // Pack #4: Defer a standalone R16G16Sfloat VSM cubemap face copy (`F[slice] -> S`) so the
    // immediately following `ps_0f61fd27` VSM blur draw can cancel the copy and run our native
    // Compute blur directly on `F[slice]` (in-place LDS for 32/64, batched scratch for 128/256).
    const bool depth_pcss_mode = BbSettings::EffectiveDynamicShadowsMode() >= 2;
    const bool dim_ok = VsmBlurBatcher::IsSupportedDim(args.copy_w) ||
                        (depth_pcss_mode && args.copy_w == 512u);
    if (vsm_blur_batcher && (VsmBlurBatcher::Enabled() || depth_pcss_mode) &&
        pending_tex_copies.empty() && !FrameCapture::Active() && args.copy_d == 1u &&
        args.src_x == 0u && args.src_y == 0u && args.dst_x == 0u && args.dst_y == 0u &&
        args.copy_w == args.copy_h && dim_ok && !NextPipePacketIsTextureRegionCopy()) {
        const auto try_resolve_vsm = [&](const u64 raw_words[4], bool is_written,
                                         VideoCore::ImageId& out_id,
                                         VideoCore::SubresourceRange& out_range,
                                         VAddr& out_tsharp_addr) -> bool {
            Gcn::Image sharp{};
            std::memcpy(&sharp, raw_words, sizeof(sharp));
            u8 srv_gen8 = 0u;
            const u16 srv_uid = VideoCore::DirectTextures::UnpackAndCleanSrv(sharp, srv_gen8);
            if (!sharp.Valid()) {
                return false;
            }
            out_tsharp_addr = sharp.Address();
            Shader::ImageResource res{};
            res.is_written = is_written;
            res.needs_native = true;
            ++bind_epoch;
            image_desc_overflow.clear();
            auto& entry = ResolveImageDescEntry(sharp, srv_uid, srv_gen8, res, nullptr);
            const u64 current_gen = texture_cache.RegistryGeneration();
            if ((entry.found_generation == current_gen ||
                 (entry.found_direct_immutable &&
                  texture_cache.IsRegisteredImmutable(entry.found_id, entry.found_uid))) &&
                entry.found_id && !BbToggle::Disabled(BbToggle::TextureBindingMemo)) {
                entry.found_generation = current_gen;
                out_id = entry.found_id;
                out_range = entry.found_desc.view_info.range;
                texture_cache.MarkFound(out_id);
                texture_cache.UpdateImage(out_id);
                return true;
            }
            const u64 gen_before = texture_cache.RegistryGeneration();
            out_id = texture_cache.FindImage(entry.desc);
            if (!out_id) {
                return false;
            }
            out_range = entry.desc.view_info.range;
            if (gen_before == texture_cache.RegistryGeneration()) {
                auto& img = texture_cache.GetImageUntouched(out_id);
                entry.found_generation = gen_before;
                entry.found_id = out_id;
                entry.found_uid = img.image_uid;
                entry.found_direct_immutable =
                    True(img.flags & VideoCore::ImageFlagBits::DirectImmutable) &&
                    !texture_cache.GetAssociatedDepth(img);
                entry.found_desc = entry.desc;
                entry.view_memo = {};
            }
            texture_cache.UpdateImage(out_id);
            return true;
        };
        VideoCore::ImageId src_id{};
        VideoCore::SubresourceRange src_range{};
        VAddr src_tsharp_addr = 0;
        VideoCore::ImageId dst_id{};
        VideoCore::SubresourceRange dst_range{};
        VAddr dst_tsharp_addr = 0;
        if (try_resolve_vsm(args.srv_tsharp, false, src_id, src_range, src_tsharp_addr) &&
            try_resolve_vsm(args.uav_tsharp, true, dst_id, dst_range, dst_tsharp_addr) &&
            src_id != dst_id) {
            const auto& src_img = texture_cache.GetImage(src_id);
            const auto& dst_img = texture_cache.GetImage(dst_id);
            const u32 src_mip =
                std::min(src_range.base.level, src_img.info.resources.levels - 1u);
            const u32 dst_mip =
                std::min(dst_range.base.level, dst_img.info.resources.levels - 1u);
            const u32 src_layer =
                std::min(src_range.base.layer, src_img.info.resources.layers - 1u);
            const u32 dst_layer =
                std::min(dst_range.base.layer, dst_img.info.resources.layers - 1u);
            const u32 src_w = std::max(src_img.info.size.width >> src_mip, 1u);
            const u32 src_h = std::max(src_img.info.size.height >> src_mip, 1u);
            const u32 dst_w = std::max(dst_img.info.size.width >> dst_mip, 1u);
            const u32 dst_h = std::max(dst_img.info.size.height >> dst_mip, 1u);
            if (src_img.info.pixel_format == vk::Format::eR16G16Sfloat &&
                dst_img.info.pixel_format == vk::Format::eR16G16Sfloat &&
                src_img.info.num_samples == 1u && dst_img.info.num_samples == 1u &&
                !src_img.info.props.is_depth && !dst_img.info.props.is_depth &&
                !src_img.info.props.is_block && !dst_img.info.props.is_block &&
                src_img.info.type != Gcn::ImageType::Color3D &&
                dst_img.info.type != Gcn::ImageType::Color3D && src_w == args.copy_w &&
                src_h == args.copy_h && dst_w == args.copy_w && dst_h == args.copy_h &&
                !vsm_blur_batcher->ConflictsWithCopyBack(src_id, src_mip, src_layer) &&
                !vsm_blur_batcher->ConflictsWithCopyBack(dst_id, dst_mip, dst_layer)) {
                const bool is_cubemap = src_img.info.resources.layers >= 6u;
                const bool can_defer =
                    (is_cubemap && depth_pcss_mode) ||
                    (VsmBlurBatcher::Enabled() && VsmBlurBatcher::IsSupportedDim(args.copy_w));
                if (can_defer) {
                    vsm_blur_batcher->SetDeferredCopy({
                        .valid = true,
                        .args = args,
                        .src_id = src_id,
                        .src_mip = src_mip,
                        .src_layer = src_layer,
                        .src_tsharp_addr = src_tsharp_addr,
                        .dst_id = dst_id,
                        .dst_mip = dst_mip,
                        .dst_layer = dst_layer,
                        .dst_tsharp_addr = dst_tsharp_addr,
                        .dim = args.copy_w,
                        .is_cubemap = is_cubemap,
                    });
                    return;
                }
            }
        }
    }
    if (vsm_blur_batcher && vsm_blur_batcher->HasPendingCopyBacks()) {
        vsm_blur_batcher->FlushCopyBacks();
    }
    pending_tex_copies.push_back(args);
    if (pending_tex_copies.size() < 16 && NextPipePacketIsTextureRegionCopy()) {
        return;
    }
    FlushPendingTextureRegionCopies();
}

void Rasterizer::FlushPendingTextureRegionCopies() {
    if (pending_tex_copies.empty()) {
        return;
    }
    if (HasPendingHleCopies()) {
        for (const auto& args : pending_tex_copies) {
            if ((args.dst_va && args.dst_byte_size &&
                 PendingHleCopiesConflict(args.dst_va, args.dst_byte_size, true)) ||
                (args.src_va && args.src_byte_size &&
                 PendingHleCopiesConflict(args.src_va, args.src_byte_size, false))) {
                FlushPendingHleCopies(*this);
                break;
            }
        }
    }

    const auto resolve_copy_image = [&](const u64 raw_words[4], bool is_written,
                                        VideoCore::ImageId& out_id,
                                        VideoCore::SubresourceRange& out_view_range) -> bool {
        Gcn::Image sharp{};
        std::memcpy(&sharp, raw_words, sizeof(sharp));
        u8 srv_gen8 = 0u;
        const u16 srv_uid = VideoCore::DirectTextures::UnpackAndCleanSrv(sharp, srv_gen8);
        if (!sharp.Valid()) {
            return false;
        }
        Shader::ImageResource res{};
        res.is_written = is_written;
        res.needs_native = true;
        ++bind_epoch;
        image_desc_overflow.clear();
        auto& entry = ResolveImageDescEntry(sharp, srv_uid, srv_gen8, res, nullptr);
        const u64 current_gen = texture_cache.RegistryGeneration();
        if ((entry.found_generation == current_gen ||
             (entry.found_direct_immutable &&
              texture_cache.IsRegisteredImmutable(entry.found_id, entry.found_uid))) &&
            entry.found_id && !BbToggle::Disabled(BbToggle::TextureBindingMemo)) {
            entry.found_generation = current_gen;
            out_id = entry.found_id;
            out_view_range = entry.found_desc.view_info.range;
            texture_cache.MarkFound(out_id);
            texture_cache.UpdateImage(out_id);
            return true;
        }
        const u64 gen_before = texture_cache.RegistryGeneration();
        out_id = texture_cache.FindImage(entry.desc);
        if (!out_id) {
            return false;
        }
        out_view_range = entry.desc.view_info.range;
        if (gen_before == texture_cache.RegistryGeneration()) {
            auto& img = texture_cache.GetImageUntouched(out_id);
            entry.found_generation = gen_before;
            entry.found_id = out_id;
            entry.found_uid = img.image_uid;
            entry.found_direct_immutable =
                True(img.flags & VideoCore::ImageFlagBits::DirectImmutable) &&
                !texture_cache.GetAssociatedDepth(img);
            entry.found_desc = entry.desc;
            entry.view_memo = {};
        }
        texture_cache.UpdateImage(out_id);
        return true;
    };

    VideoCore::ImageId group_src_id{};
    VideoCore::ImageId group_dst_id{};
    boost::container::small_vector<VideoCore::SubresourceRange, 16> group_src_ranges;
    boost::container::small_vector<VideoCore::SubresourceRange, 16> group_dst_ranges;
    boost::container::small_vector<vk::ImageCopy, 16> group_regions;

    const auto flush_group = [&]() {
        if (group_regions.empty()) {
            return;
        }
        auto& src_img = texture_cache.GetImage(group_src_id);
        auto& dst_img = texture_cache.GetImage(group_dst_id);
        runtime.CopyImageSubresources(&src_img, &dst_img, group_src_ranges, group_dst_ranges,
                                      group_regions);
        dst_img.gpu_write_tick = scheduler.CurrentTick();
        group_src_ranges.clear();
        group_dst_ranges.clear();
        group_regions.clear();
    };

    for (const auto& args : pending_tex_copies) {
        VideoCore::ImageId src_id{};
        VideoCore::SubresourceRange src_view_range{};
        if (!resolve_copy_image(args.srv_tsharp, false, src_id, src_view_range)) {
            continue;
        }

        VideoCore::ImageId dst_id{};
        VideoCore::SubresourceRange dst_view_range{};
        if (!resolve_copy_image(args.uav_tsharp, true, dst_id, dst_view_range)) {
            continue;
        }

        auto& src_img = texture_cache.GetImage(src_id);
        auto& dst_img = texture_cache.GetImage(dst_id);
        if (pending_cmb_albedo.active) [[unlikely]] {
            if (src_id == pending_cmb_albedo.dst_id) {
                MaterializePendingCmbAlbedo(/*transit_dst_sampled=*/false);
            } else if (dst_id == pending_cmb_albedo.dst_id) {
                pending_cmb_albedo = {};
            } else if (dst_id == pending_cmb_albedo.irrad_id ||
                       dst_id == pending_cmb_albedo.albedo_id) {
                FinalizePendingCmbAlbedoOnBoundary();
            }
        }
        if (src_img.info.props.is_depth || dst_img.info.props.is_depth ||
            src_img.info.props.is_block || dst_img.info.props.is_block ||
            src_img.info.num_samples != dst_img.info.num_samples ||
            src_img.info.num_bits != dst_img.info.num_bits) {
            continue;
        }
        if (VideoCore::True(dst_img.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
            texture_cache.DemoteDirectImmutable(dst_id);
        }

        const u32 src_mip = std::min(src_view_range.base.level, src_img.info.resources.levels - 1);
        const u32 dst_mip = std::min(dst_view_range.base.level, dst_img.info.resources.levels - 1);
        const bool src_3d = src_img.info.type == Gcn::ImageType::Color3D;
        const bool dst_3d = dst_img.info.type == Gcn::ImageType::Color3D;
        const u32 src_layer =
            src_3d ? 0u : std::min(src_view_range.base.layer, src_img.info.resources.layers - 1);
        const u32 dst_layer =
            dst_3d ? 0u : std::min(dst_view_range.base.layer, dst_img.info.resources.layers - 1);

        const u32 src_mip_w = std::max(src_img.info.size.width >> src_mip, 1u);
        const u32 src_mip_h = std::max(src_img.info.size.height >> src_mip, 1u);
        const u32 src_mip_d = src_3d ? std::max(src_img.info.size.depth >> src_mip, 1u) : 1u;

        const u32 dst_mip_w = std::max(dst_img.info.size.width >> dst_mip, 1u);
        const u32 dst_mip_h = std::max(dst_img.info.size.height >> dst_mip, 1u);
        const u32 dst_mip_d = dst_3d ? std::max(dst_img.info.size.depth >> dst_mip, 1u) : 1u;

        const u32 sz_off = src_3d ? args.src_z : 0u;
        const u32 dz_off = dst_3d ? args.dst_z : 0u;
        if (args.src_x >= src_mip_w || args.src_y >= src_mip_h || sz_off >= src_mip_d ||
            args.dst_x >= dst_mip_w || args.dst_y >= dst_mip_h || dz_off >= dst_mip_d) {
            continue;
        }

        const u32 ext_w = std::min({args.copy_w, src_mip_w - args.src_x, dst_mip_w - args.dst_x});
        const u32 ext_h = std::min({args.copy_h, src_mip_h - args.src_y, dst_mip_h - args.dst_y});
        const u32 ext_d =
            (src_3d && dst_3d)
                ? std::min({args.copy_d, src_mip_d - sz_off, dst_mip_d - dz_off})
                : 1u;
        if (ext_w == 0 || ext_h == 0 || ext_d == 0) {
            continue;
        }

        const VideoCore::SubresourceRange src_range{
            .base = {.level = src_mip, .layer = src_layer},
            .extent = {.levels = 1, .layers = 1},
        };
        const VideoCore::SubresourceRange dst_range{
            .base = {.level = dst_mip, .layer = dst_layer},
            .extent = {.levels = 1, .layers = 1},
        };
        const vk::ImageCopy region{
            .srcSubresource = {src_img.aspect_mask & ~vk::ImageAspectFlagBits::eStencil, src_mip,
                               src_layer, 1},
            .srcOffset = {s32(args.src_x), s32(args.src_y), s32(sz_off)},
            .dstSubresource = {dst_img.aspect_mask & ~vk::ImageAspectFlagBits::eStencil, dst_mip,
                               dst_layer, 1},
            .dstOffset = {s32(args.dst_x), s32(args.dst_y), s32(dz_off)},
            .extent = {ext_w, ext_h, ext_d},
        };

        const bool same_subresource =
            (src_id == dst_id && src_mip == dst_mip && src_layer == dst_layer);
        if (same_subresource) {
            flush_group();
            runtime.CopyImageSubresource(&src_img, &dst_img, src_range, dst_range, region);
            dst_img.gpu_write_tick = scheduler.CurrentTick();
            continue;
        }
        if (!group_regions.empty() &&
            (src_id != group_src_id || dst_id != group_dst_id)) {
            flush_group();
        }
        group_src_id = src_id;
        group_dst_id = dst_id;
        group_src_ranges.push_back(src_range);
        group_dst_ranges.push_back(dst_range);
        group_regions.push_back(region);
    }
    flush_group();
    pending_tex_copies.clear();
}

void Rasterizer::DirectDecompressDepth(const DirectDecompressDepthArgs& args) {
    if (args.slice_count == 0) {
        return;
    }
    if (HasPendingHleCopies() && args.dst_va && args.dst_byte_size &&
        PendingHleCopiesConflict(args.dst_va, args.dst_byte_size, true)) {
        FlushPendingHleCopies(*this);
    }

    Gcn::DepthBuffer db{};
    std::memcpy(&db, args.db_regs, sizeof(db));
    if (!db.DepthValid() && !db.StencilValid()) {
        return;
    }
    Gcn::DepthView db_view = std::bit_cast<Gcn::DepthView>(args.db_view);
    db_view.slice_start = args.first_slice;
    db_view.slice_max = args.first_slice + args.slice_count - 1u;

    Gcn::DepthControl db_ctl{};
    db_ctl.depth_enable = db.DepthValid() ? 1u : 0u;
    db_ctl.stencil_enable = db.StencilValid() ? 1u : 0u;

    const VAddr htile_address = VAddr(args.htile_data_base) << 8;
    const Gcn::CbDbExtent hint = std::bit_cast<Gcn::CbDbExtent>(args.cb_db_extent);

    VideoCore::TextureCache::ImageDesc desc{db, db_view, db_ctl, htile_address, hint};
    const auto image_id = texture_cache.FindImage(desc);
    if (!image_id) {
        return;
    }
    (void)texture_cache.FindDepthTarget(image_id, desc);
    auto& image = texture_cache.GetImage(image_id);

    if (htile_address != 0 && (image.aspect_mask & vk::ImageAspectFlagBits::eDepth)) {
        const float clear_z = std::bit_cast<float>(args.reserved);
        const u32 max_layer = std::min(args.first_slice + args.slice_count,
                                       image.info.resources.layers);
        for (u32 slice = args.first_slice; slice < max_layer; ++slice) {
            if (texture_cache.IsMetaCleared(htile_address, slice)) {
                texture_cache.TouchMeta(htile_address, slice, false);
                const VideoCore::SubresourceRange slice_range{
                    .base = {.level = 0, .layer = slice},
                    .extent = {.levels = 1, .layers = 1},
                };
                runtime.ClearDepthStencilImage(&image, slice_range,
                                               vk::ImageAspectFlagBits::eDepth,
                                               vk::ClearDepthStencilValue{clear_z, 0u});
                image.gpu_write_tick = scheduler.CurrentTick();
            }
        }
    }
}

void Rasterizer::DirectEliminateFastClear(const DirectEliminateFastClearArgs& args) {
    if (args.slice_count == 0) {
        return;
    }
    if (HasPendingHleCopies() && args.dst_va && args.dst_byte_size &&
        PendingHleCopiesConflict(args.dst_va, args.dst_byte_size, true)) {
        FlushPendingHleCopies(*this);
    }

    Gcn::ColorBuffer col_buf{};
    std::memcpy(&col_buf, args.cb_regs, sizeof(args.cb_regs));
    if (!col_buf || !col_buf.info.fast_clear) {
        return;
    }
    col_buf.view.slice_start = args.first_slice;
    col_buf.view.slice_max = args.first_slice + args.slice_count - 1u;
    const Gcn::CbDbExtent hint = std::bit_cast<Gcn::CbDbExtent>(args.cb_regs[6]);

    VideoCore::TextureCache::ImageDesc desc{col_buf, hint};
    const auto image_id = texture_cache.FindImage(desc);
    if (!image_id) {
        return;
    }
    (void)texture_cache.FindRenderTarget(image_id, desc);
    auto& image = texture_cache.GetImage(image_id);

    const VAddr cmask = col_buf.CmaskAddress();
    if (!cmask) {
        return;
    }
    const u32 max_layer = std::min(args.first_slice + args.slice_count,
                                   image.info.resources.layers);
    const auto clear_val = GcnToVk::ColorBufferClearValue(col_buf);
    for (u32 slice = args.first_slice; slice < max_layer; ++slice) {
        if (texture_cache.IsMetaCleared(cmask, slice)) {
            texture_cache.TouchMeta(cmask, slice, false);
            const VideoCore::SubresourceRange slice_range{
                .base = {.level = desc.view_info.range.base.level, .layer = slice},
                .extent = {.levels = 1, .layers = 1},
            };
            runtime.ClearImage(&image, slice_range, clear_val);
            image.gpu_write_tick = scheduler.CurrentTick();
        }
    }
}

void Rasterizer::DirectResolveColor(const DirectResolveColorArgs& args) {
    if (!args.dst_va || !args.src_va) {
        return;
    }
    if (HasPendingHleCopies()) {
        if ((args.dst_byte_size &&
             PendingHleCopiesConflict(args.dst_va, args.dst_byte_size, true)) ||
            (args.src_byte_size &&
             PendingHleCopiesConflict(args.src_va, args.src_byte_size, false))) {
            FlushPendingHleCopies(*this);
        }
    }

    Gcn::ColorBuffer src_cb{};
    Gcn::ColorBuffer dst_cb{};
    std::memcpy(&src_cb, args.src_cb_regs, sizeof(args.src_cb_regs));
    std::memcpy(&dst_cb, args.dst_cb_regs, sizeof(args.dst_cb_regs));
    if (!src_cb || !dst_cb) {
        return;
    }
    const Gcn::CbDbExtent src_hint = std::bit_cast<Gcn::CbDbExtent>(args.src_cb_regs[6]);
    const Gcn::CbDbExtent dst_hint = std::bit_cast<Gcn::CbDbExtent>(args.dst_cb_regs[6]);

    VideoCore::TextureCache::ImageDesc src_desc{src_cb, src_hint};
    VideoCore::TextureCache::ImageDesc dst_desc{dst_cb, dst_hint};
    const auto src_id = texture_cache.FindImage(src_desc, true);
    const auto dst_id = texture_cache.FindImage(dst_desc, true);
    if (!src_id || !dst_id) {
        return;
    }
    auto& src = texture_cache.GetImage(src_id);
    auto& dst = texture_cache.GetImage(dst_id);

    if (src_cb.info.fast_clear && src_cb.CmaskAddress() != 0 &&
        texture_cache.IsMetaCleared(src_cb.CmaskAddress(), src_cb.view.slice_start)) {
        for (u32 s = src_cb.view.slice_start; s <= src_cb.view.slice_max; ++s) {
            texture_cache.TouchMeta(src_cb.CmaskAddress(), s, false);
        }
        if (VideoCore::True(src.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
            texture_cache.DemoteDirectImmutable(src_id);
        }
        runtime.ClearImage(&src, src_desc.view_info.range,
                           GcnToVk::ColorBufferClearValue(src_cb));
    }
    if (dst_cb.info.fast_clear && dst_cb.CmaskAddress() != 0) {
        for (u32 s = dst_cb.view.slice_start; s <= dst_cb.view.slice_max; ++s) {
            texture_cache.TouchMeta(dst_cb.CmaskAddress(), s, false);
        }
    }

    if (VideoCore::True(dst.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
        texture_cache.DemoteDirectImmutable(dst_id);
    }
    runtime.ResolveImage(&src, &dst, src_desc.view_info.range, dst_desc.view_info.range);
    dst.gpu_write_tick = scheduler.CurrentTick();
}

void Rasterizer::DirectUploadTextureSubresource(const DirectUploadTextureArgs& args) {
    if (!args.src_stage_va || args.src_byte_size == 0 ||
        args.extent_w == 0 || args.extent_h == 0 || args.extent_d == 0) {
        return;
    }
    if (HasPendingHleCopies()) {
        if ((args.dst_va && args.dst_byte_size &&
             PendingHleCopiesConflict(args.dst_va, args.dst_byte_size, true)) ||
            PendingHleCopiesConflict(args.src_stage_va, args.src_byte_size, false)) {
            FlushPendingHleCopies(*this);
        }
    }

    if (VideoCore::DirectTextures::HasPendingEvents()) {
        ProcessDirectTextureEvents();
    }

    Gcn::Image gcn_img{};
    std::memcpy(&gcn_img, args.real_tsharp, sizeof(gcn_img));
    reinterpret_cast<u32*>(&gcn_img)[7] = 0u;
    if (!gcn_img.Valid()) {
        return;
    }

    Shader::ImageResource dst_res{};
    dst_res.is_written = true;
    dst_res.needs_native = true;
    VideoCore::TextureCache::ImageDesc dst_desc{gcn_img, dst_res};
    const auto dst_id = texture_cache.FindImage(dst_desc);
    if (!dst_id) {
        return;
    }

    auto& dst_img = texture_cache.GetImage(dst_id);
    if (dst_img.info.props.is_depth || dst_img.info.num_samples > 1) {
        return;
    }

    const bool is_immutable_asset = (args.reserved0 & 0x80000000u) != 0u;
    const bool is_srv_only_upload = (args.reserved0 & 0x40000000u) != 0u;
    const u32 raw_mip = args.reserved0 & 0x3FFFFFFFu;
    const u32 mip = std::min(raw_mip, dst_img.info.resources.levels - 1);
    const bool is_3d = dst_img.info.type == Gcn::ImageType::Color3D;
    const u32 layer = is_3d ? 0u : std::min(args.reserved1, dst_img.info.resources.layers - 1);

    const u32 dst_mip_w = std::max(dst_img.info.size.width >> mip, 1u);
    const u32 dst_mip_h = std::max(dst_img.info.size.height >> mip, 1u);
    const u32 dst_mip_d = is_3d ? std::max(dst_img.info.size.depth >> mip, 1u) : 1u;
    const u32 z_off = is_3d ? args.offset_z : 0u;
    if (args.offset_x >= dst_mip_w || args.offset_y >= dst_mip_h || z_off >= dst_mip_d) {
        return;
    }

    const u32 ext_w = std::min(args.extent_w, dst_mip_w - args.offset_x);
    const u32 ext_h = std::min(args.extent_h, dst_mip_h - args.offset_y);
    const u32 ext_d = is_3d ? std::min(args.extent_d, dst_mip_d - z_off) : 1u;
    if (ext_w == 0 || ext_h == 0 || ext_d == 0) {
        return;
    }

    const bool full_cur_mip =
        args.offset_x == 0 && args.offset_y == 0 && z_off == 0 &&
        ext_w == dst_mip_w && ext_h == dst_mip_h && ext_d == dst_mip_d;
    const bool full_single_subres =
        dst_img.info.resources.levels == 1 && dst_img.info.resources.layers == 1 && full_cur_mip;
    if (is_immutable_asset) {
        // Guest `dst_va` of a DirectImmutable asset was never populated with CPU-tiled texels
        // (it holds zeroes or recycled free-list bytes); never run a CPU untile/upload pass from
        // `dst_va` over the VkImage and never GC-evict it (freed deterministically via RetireRange).
        dst_img.flags &= ~VideoCore::ImageFlagBits::Dirty;
        dst_img.flags |= VideoCore::ImageFlagBits::NoGuestBacking;
        if (dst_img.info.resources.levels > 1 && !dst_img.immutable_mips_zeroed) {
            dst_img.immutable_mips_zeroed = true;
            runtime.ZeroInitializeImage(
                &dst_img, (full_cur_mip && dst_img.info.resources.layers == 1)
                              ? std::optional<u32>{mip}
                              : std::nullopt);
        }
    } else if (!full_single_subres && True(dst_img.flags & VideoCore::ImageFlagBits::Dirty)) {
        texture_cache.UpdateImage(dst_id);
    }

    // Copy directly from the guest's fence-protected CPU staging ring in host RAM into a Vulkan
    // HostUncached staging slice so BB_LAYER_MEMORY VRAM mirrors cannot serve stale bytes.
    const auto staging = runtime.GetStagingPool().Request(
        args.src_byte_size, VideoCore::MemoryType::HostUncached, 16);
    std::memcpy(staging.mapped, std::bit_cast<const void*>(args.src_stage_va), args.src_byte_size);
    staging.Flush();

    const VideoCore::SubresourceRange dst_range{
        .base = {.level = mip, .layer = layer},
        .extent = {.levels = 1, .layers = 1},
    };
    const vk::BufferImageCopy copy{
        .bufferOffset = staging.offset,
        .bufferRowLength = args.buf_row_len,
        .bufferImageHeight = args.buf_img_height,
        .imageSubresource = {dst_img.aspect_mask & ~vk::ImageAspectFlagBits::eStencil, mip, layer,
                             1},
        .imageOffset = {s32(args.offset_x), s32(args.offset_y), s32(z_off)},
        .imageExtent = {ext_w, ext_h, ext_d},
    };
    if (!is_immutable_asset &&
        VideoCore::True(dst_img.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
        texture_cache.DemoteDirectImmutable(dst_id);
    }

    const bool can_mark_cpu_uploaded_tex =
        !dst_img.usage.render_target && !dst_img.usage.storage && !dst_img.usage.depth_target &&
        !dst_img.binding.is_target && !dst_img.info.props.is_depth;
    if (can_mark_cpu_uploaded_tex) {
        dst_img.flags |= VideoCore::ImageFlagBits::CpuUploadedTex;
    }

    runtime.CopyBufferToImageSubresource(&dst_img, staging.buffer, dst_range, copy);

    // Restore `CpuUploadedTex` (and `NoGuestBacking` for SRV-only `bind_flags == 8 && cpu_access == 0`
    // streaming uploads whose guest `dst_va` holds no CPU-tiled bytes) after `MarkCopied` clears it.
    if (can_mark_cpu_uploaded_tex) {
        dst_img.flags |= VideoCore::ImageFlagBits::CpuUploadedTex;
        if (is_srv_only_upload) {
            dst_img.flags |= VideoCore::ImageFlagBits::NoGuestBacking;
        }
    }

    // Always seed the page-watch hash and mip hashes of the backing guest region (including for
    // DirectImmutable assets whose guest dst_va is filled with 0x00) so a neighboring write on
    // the same page or a later DemoteDirectImmutable never re-uploads zeroes over the VkImage.
    const auto& info = dst_img.info;
    if (info.guest_address != 0 && info.guest_size != 0) {
        const u64 h = VideoCore::TextureCache::ComputeSmallOrSampleHash(info);
        dst_img.hash = h != 0 ? h : 1ULL;
        const size_t want_levels =
            std::min<size_t>(info.resources.levels, dst_img.mip_hashes.capacity());
        if (dst_img.mip_hashes.size() < want_levels) {
            const size_t prev_sz = dst_img.mip_hashes.size();
            dst_img.mip_hashes.resize(want_levels, 0);
            for (size_t l = prev_sz; l < want_levels && l < info.mips_layout.size();
                 ++l) {
                const auto& lay = info.mips_layout[l];
                if (lay.offset + lay.size <= info.guest_size) {
                    const u64 lh = XXH3_64bits(
                        std::bit_cast<const u8*>(info.guest_address) + lay.offset, lay.size);
                    dst_img.mip_hashes[l] = lh != 0 ? lh : 1ULL;
                }
            }
        }
        if (mip < info.mips_layout.size() && mip < dst_img.mip_hashes.size()) {
            const auto& layout = info.mips_layout[mip];
            if (layout.offset + layout.size <= info.guest_size) {
                const u64 mh = XXH3_64bits(
                    std::bit_cast<const u8*>(info.guest_address) + layout.offset, layout.size);
                dst_img.mip_hashes[mip] = mh != 0 ? mh : 1ULL;
            }
        }
    }

    if (is_immutable_asset) {
        dst_img.flags &= ~VideoCore::ImageFlagBits::Dirty;
        dst_img.gpu_write_tick = scheduler.CurrentTick();
        // Unconditionally settle the whole image into eShaderReadOnlyOptimal (`subresource_states`
        // collapsed to empty) and mark DirectImmutable on every mip/layer upload, regardless of
        // whether mips stream in reverse order (`levels-1 -> 0`) or stop at a partial mip chain.
        constexpr auto ShaderStages = vk::PipelineStageFlagBits2::eAllGraphics |
                                      vk::PipelineStageFlagBits2::eComputeShader;
        if (runtime.Transit(&dst_img, vk::ImageLayout::eShaderReadOnlyOptimal, ShaderStages,
                            vk::AccessFlagBits2::eShaderRead)) {
            runtime.FlushImageBarriers();
        }
        const Shader::ImageResource sampled_res{};
        const VideoCore::TextureCache::ImageDesc sampled_desc{gcn_img, sampled_res};
        texture_cache.MarkDirectImmutableAsset(dst_id, &sampled_desc.view_info);
        if (VideoCore::False(dst_img.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
            dst_img.flags |= VideoCore::ImageFlagBits::GpuModified;
        }
        return;
    }

    dst_img.flags =
        (dst_img.flags | VideoCore::ImageFlagBits::GpuModified) & ~VideoCore::ImageFlagBits::Dirty;
    if (can_mark_cpu_uploaded_tex) {
        dst_img.flags |= VideoCore::ImageFlagBits::CpuUploadedTex;
        if (is_srv_only_upload) {
            dst_img.flags |= VideoCore::ImageFlagBits::NoGuestBacking;
        }
        texture_cache.PromoteImageBindlessViewsFromGpuRt(dst_id);
    }
    dst_img.gpu_write_tick = scheduler.CurrentTick();
}

void Rasterizer::DirectClearDepthStencil(const DirectClearDepthStencilArgs& args) {
    if (args.slice_count == 0) {
        return;
    }
    const bool clear_z = (args.stencil_and_flags & 0x100u) != 0u;
    const bool clear_s = (args.stencil_and_flags & 0x200u) != 0u;
    const u32 clear_quad_mask = (args.stencil_and_flags >> 16) & 0xFu;
    const u32 dyn_quad_mask = (args.stencil_and_flags >> 20) & 0xFu;
    const u32 dyn_keep_mask = (args.stencil_and_flags >> 26) & 0xFu;
    const bool csm_dyn_begin = (args.stencil_and_flags & (1u << 24)) != 0u;
    const bool csm_dyn_end = (args.stencil_and_flags & (1u << 25)) != 0u;

    // Sprint 3 (Zero-Copy Dual-Atlas CSM): Pure redirect begin/end marker packet.
    if ((csm_dyn_begin || csm_dyn_end) && !clear_z && !clear_s) {
        scheduler.EndRendering();
        begin_memo.valid = false;
        native_stage_a_pass.valid = false;
        native_stage_a_pass.has_dyn = false;
        if (native_consumer) {
            native_consumer->InvalidatePass();
        }
        scheduler.GetDynamicState().InvalidateViewports();
        runtime.SetCsmDynamicRedirect(csm_dyn_begin);
        return;
    }
    if (!clear_z && !clear_s) {
        return;
    }
    if (HasPendingHleCopies() && args.dst_va && args.dst_byte_size &&
        PendingHleCopiesConflict(args.dst_va, args.dst_byte_size, true)) {
        FlushPendingHleCopies(*this);
    }

    Gcn::DepthBuffer db{};
    std::memcpy(&db, args.db_regs, sizeof(db));
    if (!db.DepthValid() && !db.StencilValid()) {
        return;
    }
    Gcn::DepthView db_view = std::bit_cast<Gcn::DepthView>(args.db_view);
    db_view.slice_start = args.first_slice;
    db_view.slice_max = args.first_slice + args.slice_count - 1u;

    Gcn::DepthControl db_ctl{};
    db_ctl.depth_enable = db.DepthValid() ? 1u : 0u;
    db_ctl.depth_write_enable = clear_z ? 1u : 0u;
    db_ctl.stencil_enable = db.StencilValid() ? 1u : 0u;

    const VAddr htile_address = VAddr(args.htile_data_base) << 8;
    const Gcn::CbDbExtent hint = std::bit_cast<Gcn::CbDbExtent>(args.cb_db_extent);

    VideoCore::TextureCache::ImageDesc desc{db, db_view, db_ctl, htile_address, hint};
    const auto image_id = texture_cache.FindImage(desc);
    if (!image_id) {
        return;
    }
    const auto& view = texture_cache.FindDepthTarget(image_id, desc);
    auto& image = texture_cache.GetImage(image_id);

    const u32 max_layer = std::min(args.first_slice + args.slice_count,
                                   image.info.resources.layers);
    if (max_layer <= args.first_slice) {
        return;
    }
    const VideoCore::SubresourceRange range{
        .base = {.level = 0, .layer = args.first_slice},
        .extent = {.levels = 1, .layers = max_layer - args.first_slice},
    };

    vk::ImageAspectFlags aspect{};
    if (clear_z && (image.aspect_mask & vk::ImageAspectFlagBits::eDepth)) {
        aspect |= vk::ImageAspectFlagBits::eDepth;
    }
    if (clear_s && (image.aspect_mask & vk::ImageAspectFlagBits::eStencil)) {
        aspect |= vk::ImageAspectFlagBits::eStencil;
    }
    if (!aspect) {
        return;
    }

    if (clear_z && htile_address != 0) {
        for (u32 slice = args.first_slice; slice < max_layer; ++slice) {
            texture_cache.TouchMeta(htile_address, slice, false);
        }
    }

    const u32 stencil_val = args.stencil_and_flags & 0xFFu;
    const vk::ClearDepthStencilValue clear_val{args.depth_clear, stencil_val};
    if (VideoCore::Image::IsCsmShadowAtlas(image.info) &&
        (aspect & vk::ImageAspectFlagBits::eDepth)) {
        shadow_mdi_csm_atlas_id_ = image_id;
        shadow_mdi_csm_atlas_uid_ = image.image_uid;
    }
    if (dyn_quad_mask != 0u) {
        // Zero-Copy Dual-Atlas: clear updated quadrants of the 2048x2048 (16 MiB) dynamic CSM atlas
        // (preserving 60 Hz cadence quadrants in `dyn_keep_mask`) while keeping cached static
        // MapPiece quadrants untouched in-place inside `image`.
        if (!runtime.BeginCsmDynamicFrame(&image, clear_val, dyn_quad_mask, dyn_keep_mask)) {
            // OOM / low-VRAM fallback: clear full live atlas cleanly so no shadows vanish.
            runtime.ClearDepthStencilImage(&image, range, aspect, clear_val);
            image.gpu_write_tick = scheduler.CurrentTick();
            return;
        }
    } else if (VideoCore::Image::IsCsmShadowAtlas(image.info)) {
        runtime.ResetCsmDynamicFrame();
    }

    if (clear_quad_mask != 0u && clear_quad_mask != 0xFu) {
        runtime.ClearDepthStencilQuadrants(&image, *view.image_view, range, aspect, clear_val,
                                           clear_quad_mask);
    } else {
        auto& ls = local_shadow_static_state;
        if (ls.load_active) {
            const bool color_ok = ls.load_color_done;
            const bool is_full = ls.load_full;
            const u32 slot = ls.load_slot;
            const u32 dim = ls.load_dim;
            const u64 cam_hash = ls.load_cam_hash;
            const bool has_dyn = ls.load_has_dyn;
            ls.load_active = false;
            ls.load_full = false;
            ls.load_color_done = false;
            const bool depth_shape_ok =
                color_ok && range.base.level == 0u && range.extent.levels == 1u &&
                range.extent.layers == 1u && image.info.size.width == dim &&
                image.info.size.height == dim && (aspect & vk::ImageAspectFlagBits::eDepth);
            if (is_full) {
                if (depth_shape_ok) {
                    // Color-only FullFaceCache hit: skip ClearDepth & all draws on this face.
                    Runtime::NoteLocalShadowGpuFail(5u);
                    image.gpu_write_tick = scheduler.CurrentTick();
                    return;
                }
            } else if (depth_shape_ok &&
                       runtime.LoadLocalShadowStaticDepth(slot, dim, cam_hash, &image,
                                                          range.base.layer, has_dyn)) {
                skin_shadow_last_depth_ = {image_id, image.image_uid, range.base.layer,
                                           image.info.size.width, true};
                image.gpu_write_tick = scheduler.CurrentTick();
                return;
            }
            if (!depth_shape_ok) {
                Runtime::NoteLocalShadowGpuFail(2u);
            }
        } else if (ls.build_active && range.base.level == 0u && range.extent.levels == 1u &&
                   range.extent.layers == 1u && image.info.size.width == ls.build_dim &&
                   image.info.size.height == ls.build_dim &&
                   (aspect & vk::ImageAspectFlagBits::eDepth)) {
            ls.build_depth_id = image_id;
            ls.build_depth_layer = range.base.layer;
        }
        if (range.base.level == 0u && range.extent.levels == 1u && range.extent.layers == 1u &&
            image.info.size.width == image.info.size.height &&
            (image.info.size.width == 64u || image.info.size.width == 128u ||
             image.info.size.width == 256u || image.info.size.width == 512u) &&
            (aspect & vk::ImageAspectFlagBits::eDepth)) {
            shadow_mdi_last_depth_ = {image_id, image.image_uid, range.base.layer,
                                      image.info.size.width, true};
            skin_shadow_last_depth_ = {image_id, image.image_uid, range.base.layer,
                                       image.info.size.width, true};
        }
        runtime.ClearDepthStencilImage(&image, range, aspect, clear_val);
    }
    image.gpu_write_tick = scheduler.CurrentTick();
}

void Rasterizer::DrawCsmDynamicOverlay(const GraphicsPipeline* pipeline,
                                       const RenderState& active_state) {
    if (!pipeline || !runtime.CsmDynamicOverlayReady() || active_state.num_color_attachments == 0u ||
        !cb_descs[0].first) {
        return;
    }
    const auto& cb0_img = texture_cache.GetImage(cb_descs[0].first);
    if (!cb0_img.backing) {
        return;
    }
    const vk::Format color_format = cb0_img.backing->image.image_ci.format;
    vk::Format depth_format = vk::Format::eUndefined;
    vk::Format stencil_format = vk::Format::eUndefined;
    if (active_state.depth_stencil_attachment.image_view && db_desc.first) {
        const auto& db_img = texture_cache.GetImage(db_desc.first);
        if (db_img.backing) {
            const vk::Format dfmt = db_img.backing->image.image_ci.format;
            if (active_state.depth_stencil_attachment.has_depth) {
                depth_format = dfmt;
            }
            if (active_state.depth_stencil_attachment.has_stencil) {
                stencil_format = dfmt;
            }
        }
    }
    const vk::Pipeline overlay_pipe = runtime.GetCsmDynamicOverlayPipeline(
        pipeline->GetLayout(), color_format, depth_format, stencil_format);
    if (!overlay_pipe) {
        return;
    }

    // Temporarily swap binding 3 (`fs_img1`, live_csm_atlas) to `CsmDynamicAtlas` (2048x2048).
    vk::DescriptorImageInfo* patched_img_info = nullptr;
    vk::DescriptorImageInfo saved_img_info{};
    for (u32 i = 0; i < set_write_index; ++i) {
        const auto& w = set_writes[i];
        if (w.dstBinding == 3u && w.descriptorType == vk::DescriptorType::eSampledImage &&
            w.pImageInfo != nullptr) {
            patched_img_info = const_cast<vk::DescriptorImageInfo*>(w.pImageInfo);
            saved_img_info = *patched_img_info;
            patched_img_info->imageView = runtime.CsmDynamicAtlasView();
            patched_img_info->imageLayout = vk::ImageLayout::eShaderReadOnlyOptimal;
            break;
        }
    }
    if (!patched_img_info) {
        return;
    }

    const auto& vps = scheduler.GetDynamicState().CurrentViewports();
    const u32 y_flip = (!vps.empty() && vps[0].height < 0.0f) ? 1u : 0u;
    const auto jit = (upscaler && upscaler->Enabled()) ? upscaler->Jitter()
                                                       : std::array<float, 2>{0.0f, 0.0f};
    const auto jit_sz = (scene_targets && scene_targets->Reduced())
                            ? scene_targets->Size()
                            : SceneResolution::Size{active_state.width, active_state.height};
    Shader::PushData ov_push = push_data;
    ov_push.xoffset = (jit_sz.width > 0u) ? (-2.0f * jit[0] / float(jit_sz.width)) : 0.0f;
    ov_push.yoffset = (jit_sz.height > 0u)
                          ? ((y_flip != 0u ? +2.0f : -2.0f) * jit[1] / float(jit_sz.height))
                          : 0.0f;
    ov_push.buf_offsets[32] = static_cast<u8>(runtime.CsmDynamicActiveQuadMask() & 0x0Cu);
    ov_push.buf_offsets[33] = static_cast<u8>(y_flip);

    pipeline->BindResources({set_writes.data(), set_write_index}, ov_push,
                            {image_infos.data(), image_infos.size()},
                            {buffer_infos.data(), buffer_infos.size()}, true);
    scheduler.Record([overlay_pipe](vk::CommandBuffer cmdbuf) {
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, overlay_pipe);
        cmdbuf.draw(3u, 1u, 0u, 0u);
    });
    Runtime::NoteCsmDynamicOverlay();

    *patched_img_info = saved_img_info;
    InvalidateBoundGraphicsState();
    // `overlay_pipe` omits VK_DYNAMIC_STATE_VERTEX_INPUT_EXT, disturbing prior
    // vkCmdSetVertexInputEXT state; bump the descriptor/vertex state epoch so
    // EmitVertexBuffers re-emits vertex input state on the next draw.
    scheduler.BumpDescriptorStateEpoch();
    scheduler.GetDynamicState().Invalidate();
}

bool Rasterizer::PrepareCsmNormalShadow(const GraphicsPipeline* pipeline,
                                        const RenderState& active_state,
                                        bool& out_flushed_barrier) {
    out_flushed_barrier = false;
    csm_normal_view = vk::ImageView{};
    csm_normal_layout = vk::ImageLayout::eUndefined;
    csm_rt_moon_view = vk::ImageView{};
    if (!pipeline || active_state.num_color_attachments == 0u || !cb_descs[0].first) {
        return false;
    }
    const auto* ps_stage = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    if (!ps_stage || ps_stage->pgm_hash != 0x00000000f55643deULL) [[likely]] {
        return false;
    }
    static const bool native_on = [] {
        const char* e = std::getenv("BB_NATIVE_SHADERS");
        return !e || e[0] != '0';
    }();
    if (!native_on || !csm_gbuf_normal_view || !csm_gbuf_normal_id) {
        return false;
    }
    const auto& cb0_img = texture_cache.GetImage(cb_descs[0].first);
    auto* nrm_img = texture_cache.TryGetImage(csm_gbuf_normal_id, csm_gbuf_normal_uid);
    if (!cb0_img.backing || !nrm_img || !nrm_img->backing) {
        return false;
    }
    if (nrm_img->info.size.width != cb0_img.info.size.width ||
        nrm_img->info.size.height != cb0_img.info.size.height) {
        return false;
    }
    const bool was_rendering = scheduler.IsRendering();
    vk::ImageView resolved_nrm_view = csm_gbuf_normal_view;
    bool nrm_is_proxy =
        scene_targets && scene_targets->OwnsView(nrm_img->image_uid, resolved_nrm_view);
    if (!nrm_is_proxy && scene_targets && scene_targets->ProxyCurrent(*nrm_img, 0u, 1u)) {
        VideoCore::ImageViewInfo n_vi{};
        n_vi.type = Gcn::ImageType::Color2D;
        n_vi.format = nrm_img->info.pixel_format;
        n_vi.range = VideoCore::SubresourceRange{
            .base = {.level = 0u, .layer = 0u},
            .extent = {.levels = 1u, .layers = 1u},
        };
        n_vi.is_storage = false;
        if (const auto n_proxy = scene_targets->SampleProxy(*nrm_img, n_vi);
            n_proxy && n_proxy->view) {
            resolved_nrm_view = n_proxy->view;
            csm_gbuf_normal_view = resolved_nrm_view;
            nrm_is_proxy = true;
        }
    }
    if (nrm_is_proxy) {
        const vk::ImageLayout proxy_layout = scene_targets->PrepareSample(*nrm_img, 0u);
        if (was_rendering && !scheduler.IsRendering()) {
            out_flushed_barrier = true;
        }
        csm_normal_view = resolved_nrm_view;
        csm_normal_layout = proxy_layout;
    } else {
        bool owns_view = false;
        for (const auto vid : nrm_img->backing->image_view_ids) {
            if (*texture_cache.GetImageView(vid).image_view == resolved_nrm_view) {
                owns_view = true;
                break;
            }
        }
        if (!owns_view) {
            return false;
        }
        if (nrm_img->backing->state.layout != vk::ImageLayout::eShaderReadOnlyOptimal) {
            runtime.Transit(nrm_img, vk::ImageLayout::eShaderReadOnlyOptimal,
                            vk::PipelineStageFlagBits2::eFragmentShader |
                                vk::PipelineStageFlagBits2::eComputeShader,
                            vk::AccessFlagBits2::eShaderRead);
            runtime.FlushBarriers();
            out_flushed_barrier = true;
        }
        csm_normal_view = resolved_nrm_view;
        csm_normal_layout = nrm_img->backing->state.layout;
    }

    // Stage 3A (RT Shadows): trace Moon soft RT shadows + SVGF denoiser cleanly outside any
    // RenderPass on the main scene (BOTH Native AND reduced-proxy DLSS/FSR/XeSS!) right before
    // `DrawCsmNormalShadow` opens its pass.
    if (rt_shadows && rt_accel && rt_accel->IsHardwareSupported() &&
        BbSettings::EffectiveRtShadowsMode() > 0 && camera_motion) {
        const auto base_sz = scene_targets ? scene_targets->BaseSize() : SceneResolution::Size{};
        const bool is_main_scene =
            (base_sz.width == 0u || base_sz.height == 0u) ||
            SceneTargets::MatchesGnmSceneDim(cb0_img.info.size.width, cb0_img.info.size.height,
                                             base_sz.width, base_sz.height);
        if (is_main_scene) {
            RtShadowsMoonInputs min{};
            u32 fmask = 0u;
            for (u32 i = 0u; i < set_write_index; ++i) {
                const auto& w = set_writes[i];
                if (w.dstBinding == 0u && w.descriptorType == vk::DescriptorType::eStorageBuffer &&
                    w.pBufferInfo) {
                    min.ssbo1_info = *w.pBufferInfo;
                    fmask |= 1u;
                } else if (w.dstBinding == 1u &&
                           w.descriptorType == vk::DescriptorType::eStorageBuffer &&
                           w.pBufferInfo) {
                    min.ssbo2_info = *w.pBufferInfo;
                    fmask |= 2u;
                } else if (w.dstBinding == 2u &&
                           w.descriptorType == vk::DescriptorType::eSampledImage &&
                           w.pImageInfo) {
                    min.depth_view = w.pImageInfo->imageView;
                    min.depth_layout = w.pImageInfo->imageLayout;
                    fmask |= 4u;
                } else if (w.dstBinding == 3u &&
                           w.descriptorType == vk::DescriptorType::eSampledImage &&
                           w.pImageInfo) {
                    min.csm_atlas_view = w.pImageInfo->imageView;
                    min.csm_atlas_layout = w.pImageInfo->imageLayout;
                }
            }
            const auto cam = camera_motion->SnapshotForSsr();
            if (fmask == 7u && cam.valid && rt_accel->BuildFrame(cam)) {
                const auto& vps = scheduler.GetDynamicState().CurrentViewports();
                min.b0_dword_offset = static_cast<u32>(push_data.buf_offsets[0]) >> 2u;
                min.b1_dword_offset = static_cast<u32>(push_data.buf_offsets[1]) >> 2u;
                min.normal_view = csm_normal_view;
                min.normal_layout = csm_normal_layout;
                min.csm_atlas_width = 4096u;
                if (shadow_mdi_csm_atlas_id_ &&
                    texture_cache.IsImageLive(shadow_mdi_csm_atlas_id_,
                                              shadow_mdi_csm_atlas_uid_)) {
                    const u32 cw = texture_cache.GetImage(shadow_mdi_csm_atlas_id_).info.size.width;
                    if (cw >= 512u && cw <= 16384u) {
                        min.csm_atlas_width = cw;
                    }
                }
                min.csm_dyn_mask =
                    runtime.CsmDynamicOverlayReady() ? (runtime.CsmDynamicActiveQuadMask() & 0x0Cu) : 0u;
                min.csm_dyn_view =
                    (min.csm_dyn_mask != 0u) ? runtime.CsmDynamicAtlasView() : vk::ImageView{};
                const auto rt_sz = (nrm_is_proxy && scene_targets)
                                       ? scene_targets->ProxySize(*nrm_img)
                                       : SceneResolution::Size{};
                min.width = (rt_sz.width > 0u) ? rt_sz.width : cb0_img.info.size.width;
                min.height = (rt_sz.height > 0u) ? rt_sz.height : cb0_img.info.size.height;
                if (object_motion && object_motion->Enabled()) {
                    bool obj_mv_valid = false;
                    const vk::ImageView obj_mv_v =
                        object_motion->PrepareRead(min.width, min.height, obj_mv_valid);
                    if (obj_mv_valid && obj_mv_v) {
                        min.obj_motion_view = obj_mv_v;
                        min.obj_motion_layout = vk::ImageLayout::eGeneral;
                    }
                }
                min.y_flip = (!vps.empty() && vps[0].height < 0.0f);
                min.cam = cam;
                if (rt_shadows->ExecuteMoonShadows(min)) {
                    csm_rt_moon_view = rt_shadows->MoonVisView();
                    out_flushed_barrier = true;
                }
            }
        }
    }
    return true;
}

bool Rasterizer::PrepareClusteredRtLocalShadows(const GraphicsPipeline* pipeline,
                                                const RenderState& active_state,
                                                bool& out_flushed_barrier) {
    if (!rt_shadows || !rt_accel || !rt_accel->IsHardwareSupported() ||
        !clustered_light_pass_enabled_ || !clustered_light_pass || !pipeline || !camera_motion ||
        BbSettings::EffectiveRtShadowsMode() <= 0 ||
        (rt_restir_di && rt_restir_di->IsHardwareSupported() &&
         BbSettings::EffectiveRtRestirDiMode() >= 2 &&
         BbSettings::EffectiveRtRestirDiDebugMode() != 1) ||
        BbUnifiedBisect::IsAllEverythingActive(BbSettings::Get()) ||
        active_state.num_color_attachments < 2u || !cb_descs[0].first || buffer_infos.empty())
        [[likely]] {
        return false;
    }
    const auto* ps_stage = pipeline->GetStages()[u32(Shader::SwStage::Fragment)];
    if (!ps_stage || ps_stage->pgm_hash != 0x000000003fe9e964ULL) [[likely]] {
        return false;
    }
    if (!clustered_light_pass->DispatchedThisFrame() ||
        clustered_light_pass->ActiveRtShadowLightCount() == 0u ||
        rt_shadows->LocalReadyThisFrame()) {
        return false;
    }
    const auto& cb0_img = texture_cache.GetImage(cb_descs[0].first);
    if (!cb0_img.backing) {
        return false;
    }
    const auto base_sz = scene_targets ? scene_targets->BaseSize() : SceneResolution::Size{};
    if (base_sz.width > 0u && base_sz.height > 0u &&
        !SceneTargets::MatchesGnmSceneDim(cb0_img.info.size.width, cb0_img.info.size.height,
                                          base_sz.width, base_sz.height)) {
        return false;
    }

    vk::ImageView ps_imgs[4]{};
    vk::ImageLayout ps_layouts[4]{};
    u32 img_count = 0u;
    for (u32 wi = 0u; wi < set_write_index && img_count < 4u; ++wi) {
        const auto& w = set_writes[wi];
        if (w.descriptorType == vk::DescriptorType::eSampledImage && w.pImageInfo) {
            ps_imgs[img_count] = w.pImageInfo->imageView;
            ps_layouts[img_count] = w.pImageInfo->imageLayout;
            ++img_count;
        }
    }
    if (img_count < 3u || !ps_imgs[0] || !ps_imgs[1] || !ps_imgs[2]) {
        return false;
    }
    const auto cam = camera_motion->SnapshotForSsr();
    if (!cam.valid || !rt_accel->BuildFrame(cam)) {
        return false;
    }
    const auto& vps = scheduler.GetDynamicState().CurrentViewports();
    RtShadowsLocalInputs lin{};
    lin.ssbo1_info = buffer_infos[0];
    lin.d0_dword_offset = static_cast<u32>(push_data.buf_offsets[0]) >> 2u;
    lin.mat_view = ps_imgs[0];
    lin.mat_layout = ps_layouts[0];
    lin.depth_view = ps_imgs[1];
    lin.depth_layout = ps_layouts[1];
    lin.normal_view = ps_imgs[2];
    lin.normal_layout = ps_layouts[2];
    const auto rt_sz = (scene_targets && scene_targets->ProxyCurrent(cb0_img, 0u, 1u))
                           ? scene_targets->ProxySize(cb0_img)
                           : SceneResolution::Size{};
    lin.width = (rt_sz.width > 0u) ? rt_sz.width : cb0_img.info.size.width;
    lin.height = (rt_sz.height > 0u) ? rt_sz.height : cb0_img.info.size.height;
    if (object_motion && object_motion->Enabled()) {
        bool obj_mv_valid = false;
        const vk::ImageView obj_mv_v =
            object_motion->PrepareRead(lin.width, lin.height, obj_mv_valid);
        if (obj_mv_valid && obj_mv_v) {
            lin.obj_motion_view = obj_mv_v;
            lin.obj_motion_layout = vk::ImageLayout::eGeneral;
        }
    }
    lin.y_flip = (!vps.empty() && vps[0].height < 0.0f);
    lin.cam = cam;
    if (rt_shadows->ExecuteLocalShadows(lin, *clustered_light_pass)) {
        out_flushed_barrier = true;
        return true;
    }
    return false;
}

bool Rasterizer::DrawCsmNormalShadow(const GraphicsPipeline* pipeline,
                                     const RenderState& active_state) {
    if (!pipeline || !csm_normal_view || active_state.num_color_attachments == 0u ||
        !cb_descs[0].first) {
        return false;
    }
    const auto& cb0_img = texture_cache.GetImage(cb_descs[0].first);
    if (!cb0_img.backing) {
        return false;
    }
    const vk::Format color_format = cb0_img.backing->image.image_ci.format;
    vk::Format depth_format = vk::Format::eUndefined;
    vk::Format stencil_format = vk::Format::eUndefined;
    if (active_state.depth_stencil_attachment.image_view && db_desc.first) {
        const auto& db_img = texture_cache.GetImage(db_desc.first);
        if (db_img.backing) {
            const vk::Format dfmt = db_img.backing->image.image_ci.format;
            if (active_state.depth_stencil_attachment.has_depth) {
                depth_format = dfmt;
            }
            if (active_state.depth_stencil_attachment.has_stencil) {
                stencil_format = dfmt;
            }
        }
    }

    vk::PipelineLayout normal_layout{};
    const vk::Pipeline normal_pipe = runtime.GetCsmNormalShadowPipeline(
        color_format, depth_format, stencil_format, normal_layout);
    if (!normal_pipe || !normal_layout) {
        return false;
    }

    std::array<vk::DescriptorBufferInfo, 2> bufs{};
    std::array<vk::DescriptorImageInfo, 7> imgs{};
    u32 found_mask = 0u;
    for (u32 i = 0; i < set_write_index; ++i) {
        const auto& w = set_writes[i];
        if (w.dstBinding == 0u && w.descriptorType == vk::DescriptorType::eStorageBuffer &&
            w.pBufferInfo) {
            bufs[0] = *w.pBufferInfo;
            found_mask |= 1u << 0u;
        } else if (w.dstBinding == 1u && w.descriptorType == vk::DescriptorType::eStorageBuffer &&
                   w.pBufferInfo) {
            bufs[1] = *w.pBufferInfo;
            found_mask |= 1u << 1u;
        } else if (w.dstBinding == 2u && w.descriptorType == vk::DescriptorType::eSampledImage &&
                   w.pImageInfo) {
            imgs[0] = *w.pImageInfo;
            found_mask |= 1u << 2u;
        } else if (w.dstBinding == 3u && w.descriptorType == vk::DescriptorType::eSampledImage &&
                   w.pImageInfo) {
            imgs[1] = *w.pImageInfo;
            found_mask |= 1u << 3u;
        } else if (w.dstBinding == 4u && w.descriptorType == vk::DescriptorType::eSampler &&
                   w.pImageInfo) {
            imgs[2] = *w.pImageInfo;
            found_mask |= 1u << 4u;
        } else if (w.dstBinding == 5u && w.descriptorType == vk::DescriptorType::eSampler &&
                   w.pImageInfo) {
            imgs[3] = *w.pImageInfo;
            found_mask |= 1u << 5u;
        }
    }
    if (found_mask != 0x3Fu) {
        return false;
    }
    imgs[4] = vk::DescriptorImageInfo{VK_NULL_HANDLE, csm_normal_view, csm_normal_layout};
    const u32 csm_dyn_mask =
        runtime.CsmDynamicOverlayReady() ? (runtime.CsmDynamicActiveQuadMask() & 0x0Cu) : 0u;
    imgs[5] = (csm_dyn_mask != 0u)
                  ? vk::DescriptorImageInfo{VK_NULL_HANDLE, runtime.CsmDynamicAtlasView(),
                                            vk::ImageLayout::eShaderReadOnlyOptimal}
                  : imgs[1];
    const bool rt_moon_ok = bool(csm_rt_moon_view);
    imgs[6] = rt_moon_ok
                  ? vk::DescriptorImageInfo{VK_NULL_HANDLE, csm_rt_moon_view,
                                            vk::ImageLayout::eShaderReadOnlyOptimal}
                  : imgs[1];

    const auto& vps = scheduler.GetDynamicState().CurrentViewports();
    const u32 y_flip = (!vps.empty() && vps[0].height < 0.0f) ? 1u : 0u;
    const auto jit = (upscaler && upscaler->Enabled()) ? upscaler->Jitter()
                                                       : std::array<float, 2>{0.0f, 0.0f};
    const auto jit_sz = (scene_targets && scene_targets->Reduced())
                            ? scene_targets->Size()
                            : SceneResolution::Size{active_state.width, active_state.height};
    constexpr int kWorldMm = 22;
    constexpr int kTexelX10 = 22;
    constexpr int kMode = 0;

    const bool rt_moon_split = rt_moon_ok && (BbSettings::EffectiveRtShadowsDebugMode() == 2);
    Shader::PushData csm_push = push_data;
    csm_push.xoffset = (jit_sz.width > 0u) ? (-2.0f * jit[0] / float(jit_sz.width)) : 0.0f;
    csm_push.yoffset = (jit_sz.height > 0u)
                           ? ((y_flip != 0u ? +2.0f : -2.0f) * jit[1] / float(jit_sz.height))
                           : 0.0f;
    csm_push.buf_offsets[32] = static_cast<u8>(csm_dyn_mask);
    csm_push.buf_offsets[33] = static_cast<u8>(y_flip);
    csm_push.buf_offsets[34] = static_cast<u8>(1 + kWorldMm);
    csm_push.buf_offsets[35] = static_cast<u8>(1 + kTexelX10);
    csm_push.buf_offsets[36] = static_cast<u8>(kMode);
    csm_push.buf_offsets[37] = rt_moon_ok ? (rt_moon_split ? 3u : 1u) : 0u;

    scheduler.Record([normal_pipe, normal_layout, csm_push, bufs, imgs](vk::CommandBuffer cmdbuf) {
        std::array<vk::WriteDescriptorSet, 9> writes{{
            {.dstBinding = 0u,
             .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .pBufferInfo = &bufs[0]},
            {.dstBinding = 1u,
             .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eStorageBuffer,
             .pBufferInfo = &bufs[1]},
            {.dstBinding = 2u,
             .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .pImageInfo = &imgs[0]},
            {.dstBinding = 3u,
             .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .pImageInfo = &imgs[1]},
            {.dstBinding = 4u,
             .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eSampler,
             .pImageInfo = &imgs[2]},
            {.dstBinding = 5u,
             .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eSampler,
             .pImageInfo = &imgs[3]},
            {.dstBinding = 6u,
             .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .pImageInfo = &imgs[4]},
            {.dstBinding = 7u,
             .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .pImageInfo = &imgs[5]},
            {.dstBinding = 8u,
             .descriptorCount = 1u,
             .descriptorType = vk::DescriptorType::eSampledImage,
             .pImageInfo = &imgs[6]},
        }};
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eGraphics, normal_pipe);
        cmdbuf.pushConstants(normal_layout,
                             vk::ShaderStageFlagBits::eVertex | vk::ShaderStageFlagBits::eFragment,
                             0u, sizeof(csm_push), &csm_push);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eGraphics, normal_layout, 0u, writes);
        cmdbuf.draw(3u, 1u, 0u, 0u);
    });
    if (csm_dyn_mask != 0u) {
        Runtime::NoteCsmDynamicOverlay();
    }

    static bool logged_active = false;
    if (!logged_active) {
        logged_active = true;
        std::printf("[CsmNormalOffset] Native Vulkan Smooth Normal-Offset CSM active (%ux%u, "
                    "G-Buffer Normal bound, y_flip=%u)\n",
                    cb0_img.info.size.width, cb0_img.info.size.height, y_flip);
    }

    InvalidateBoundGraphicsState();
    scheduler.BumpDescriptorStateEpoch();
    scheduler.GetDynamicState().Invalidate();
    return true;
}

u32 Rasterizer::ReadDataFromGds(u32 gds_offset) {
    DrainDrawPipe();
    auto* gds = const_cast<VideoCore::Buffer*>(buffer_cache.GetGdsBuffer());
    gds->Invalidate(gds_offset, sizeof(u32));
    u32 value;
    std::memcpy(&value, gds->mapped_data.data() + gds_offset, sizeof(value));
    return value;
}

bool Rasterizer::InvalidateMemory(VAddr addr, u64 size, bool assume_locks) {
    InvalidateStageACpuShadow(addr, size);
    DrainDrawPipe();
    if (!IsMapped(addr, size)) {
        return false; // the GPU does not use it
    }
    if (HasPendingHleCopies() && PendingHleCopiesConflict(addr, size, true)) {
        FlushPendingHleCopies(*this);
    }
    buffer_cache.InvalidateMemory(addr, size, assume_locks);
    texture_cache.InvalidateMemory(addr, size);
    return true;
}

void Rasterizer::NoteAssetWrite(VAddr addr, u64 size) {
    InvalidateAfterWrite(addr, size);
    buffer_cache.NoteAssetWrite(addr, size);
}

void Rasterizer::InvalidateAfterWrite(VAddr addr, u64 size) {
    InvalidateStageACpuShadow(addr, size);
    if (VideoCore::WriteTracking() || !buffer_cache.IsRegionGpuModified(addr, size)) {
        InvalidateMemory(addr, size);
        return;
    }
    // GPU data beside the bytes the CPU wrote lives in VRAM: an invalidation would read it back
    // (a 512 KiB window, whole pages) and upload pages over what the GPU writes meanwhile.
    // Exactly the CPU's bytes go into VRAM instead; images over them are refreshed.
    DrainDrawPipe();
    if (HasPendingHleCopies() && PendingHleCopiesConflict(addr, size, true)) {
        FlushPendingHleCopies(*this);
    }
    buffer_cache.NotePreciseUpload(addr, size);
    texture_cache.InvalidateMemory(addr, size);
}

void Rasterizer::NoteCommandWrite(VAddr addr, const void* data, u64 size, bool recording_thread) {
    if (!recording_thread) {
        InvalidateStageACpuShadow(addr, size);
    }
    if (VideoCore::WriteTracking() || !IsMapped(addr, size)) {
        return; // tracking catches it, or the GPU does not use it
    }
    if (!recording_thread) {
        DrainDrawPipe();
    }
    if (HasPendingHleCopies() && PendingHleCopiesConflict(addr, size, true)) {
        FlushPendingHleCopies(*this);
    }
    buffer_cache.DropShadows(addr, size);
    // An invalidation would read the GPU's data back over these bytes first (a readback).
    if (!buffer_cache.UpdateGpuWritten(addr, std::span{static_cast<const u8*>(data), size})) {
        buffer_cache.InvalidateMemory(addr, size, recording_thread);
    }
    texture_cache.InvalidateMemory(addr, size);
}

void Rasterizer::OnCpuWrite(VAddr addr, u64 size) {
    BbStats::cpu_write_notes.fetch_add(1, std::memory_order_relaxed);
    BbStats::cpu_write_note_bytes.fetch_add(size, std::memory_order_relaxed);
    if (IsMapped(addr, size)) {
        InvalidateAfterWrite(addr, size);
        buffer_cache.NoteCpuWriteRange(addr, size);
    }
}

bool Rasterizer::OnWriteFault(VAddr addr, bool assume_locks, u64 guest_rip) {
    DrainDrawPipe();
    if (!InvalidateMemory(addr, 8, assume_locks)) {
        return false;
    }
    buffer_cache.ExtendWriteFault(addr, guest_rip);
    return true;
}

bool Rasterizer::ReadMemory(VAddr addr, u64 size, bool assume_locks) {
    DrainDrawPipe();
    if (!IsMapped(addr, size)) {
        return false; // the GPU does not use it
    }
    if (HasPendingHleCopies() && PendingHleCopiesConflict(addr, size, false)) {
        FlushPendingHleCopies(*this);
    }
    buffer_cache.ReadMemory(addr, size, false, assume_locks);
    return true;
}

void Rasterizer::ProcessDownloadImages() {
    DrainDrawPipe();
    buffer_cache.NoteTransientSubmitBoundary();
    texture_cache.ProcessDownloadImages();
}

bool Rasterizer::IsMapped(VAddr addr, u64 size) {
    // Empty ranges and ranges wrapping the address space are never mapped.
    if (size == 0 || addr > std::numeric_limits<u64>::max() - size) {
        return false;
    }
    const auto range = decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    Common::RecursiveSharedLock lock{mapped_ranges_mutex};
    return boost::icl::contains(mapped_ranges, range);
}

void Rasterizer::MapMemory(VAddr addr, u64 size) {
    {
        std::scoped_lock lock{mapped_ranges_mutex};
        mapped_ranges += decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
    }
    buffer_cache.NotePreuploadMapping(addr, size, true);
}

void Rasterizer::DirectNativePostProcess(const BbCp::DirectVk::NativePostProcessArgs& args) {
    if (!native_postfx) {
        return;
    }
    if (!pending_tex_copies.empty()) {
        FlushPendingTextureRegionCopies();
    }
    if (HasPendingHleCopies()) {
        FlushPendingHleCopies(*this);
    }
    if (native_postfx->Execute(args, upscaler.get(), last_scene_depth_id, last_scene_depth_uid,
                               camera_motion.get(), FrameMbFpsQ4(), volumetric_fog.get(),
                               rt_accel.get(), rt_shadows.get(), rt_reflections.get(),
                               rt_gi.get(), rt_emissive_pool.get(), rt_restir_di.get(),
                               rt_hash_grid.get(), rt_path_tracer.get())) {
        InvalidateBoundGraphicsState();
    }
}

void Rasterizer::DirectGenerateMipsSpd(const BbCp::DirectVk::GenerateMipsSpdArgs& args) {
    if (!ssr_spd) {
        return;
    }
    if (!pending_tex_copies.empty()) {
        FlushPendingTextureRegionCopies();
    }
    if (HasPendingHleCopies()) {
        FlushPendingHleCopies(*this);
    }
    if (ssr_spd->Execute(args)) {
        InvalidateBoundGraphicsState();
    }
}

bool Rasterizer::TryHandleLocalShadowStaticClearColor(VideoCore::ImageId image_id,
                                                      VideoCore::Image& image,
                                                      const VideoCore::SubresourceRange& range) {
    auto& ls = local_shadow_static_state;
    if (ls.load_active && !ls.load_color_done) {
        const bool shape_ok =
            range.base.level == 0u && range.extent.levels == 1u && range.extent.layers == 1u &&
            image.info.size.width == ls.load_dim && image.info.size.height == ls.load_dim &&
            !image.info.props.is_depth;
        const bool ok =
            shape_ok &&
            (ls.load_full
                 ? runtime.LoadLocalShadowFullColor(ls.load_slot, ls.load_dim, ls.load_cam_hash,
                                                    &image, range.base.layer)
                 : runtime.LoadLocalShadowStaticColor(ls.load_slot, ls.load_dim, ls.load_cam_hash,
                                                      &image, range.base.layer));
        if (ok) {
            ls.load_color_done = true;
            if (!ls.load_full) {
                // Keep live face target so SaveFull at (0x3e, 0) captures static + dynamic result,
                // and let Skinned Shadow MDI render characters onto the restored static face.
                skin_shadow_last_color_ = {image_id, image.image_uid, range.base.layer,
                                           image.info.size.width, true};
                ls.face_color_id = image_id;
                ls.face_color_layer = range.base.layer;
                ls.face_color_dim = image.info.size.width;
            }
            image.gpu_write_tick = scheduler.CurrentTick();
            return true;
        }
        if (!shape_ok) {
            Runtime::NoteLocalShadowGpuFail(ls.load_full ? 4u : 1u);
        }
        ls.load_active = false;
        ls.load_full = false;
        ls.load_color_done = false;
        return false;
    }
    if (ls.build_active) {
        if (range.base.level == 0u && range.extent.levels == 1u && range.extent.layers == 1u &&
            image.info.size.width == ls.build_dim && image.info.size.height == ls.build_dim &&
            !image.info.props.is_depth) {
            ls.build_color_id = image_id;
            ls.build_color_layer = range.base.layer;
        }
    }
    if (range.base.level == 0u && range.extent.levels == 1u && range.extent.layers == 1u &&
        image.info.size.width == image.info.size.height &&
        (image.info.size.width == 64u || image.info.size.width == 128u ||
         image.info.size.width == 256u || image.info.size.width == 512u) &&
        !image.info.props.is_depth && image.info.pixel_format == vk::Format::eR16G16Sfloat) {
        shadow_mdi_last_color_ = {image_id, image.image_uid, range.base.layer,
                                  image.info.size.width, true};
        skin_shadow_last_color_ = {image_id, image.image_uid, range.base.layer,
                                   image.info.size.width, true};
        ls.face_color_id = image_id;
        ls.face_color_layer = range.base.layer;
        ls.face_color_dim = image.info.size.width;
    }
    return false;
}

void Rasterizer::DirectLocalShadowStaticOp(const BbCp::DirectVk::LocalShadowStaticOpArgs& args) {
    scheduler.EndRendering();
    if (!pending_tex_copies.empty()) {
        FlushPendingTextureRegionCopies();
    }
    if (HasPendingHleCopies()) {
        FlushPendingHleCopies(*this);
    }
    // Never eagerly flush VsmBlurBatcher here: BeginBuild/LoadStatic touch no GPU image (the
    // following ClearColor checks ConflictsWithCopyBack per slice), and SaveStatic checks only
    // its own color slice below — keeping all cubemap faces batched into 1 Async Compute wave!
    begin_memo.valid = false;
    native_stage_a_pass.valid = false;
    native_stage_a_pass.has_dyn = false;
    if (native_consumer) {
        native_consumer->InvalidatePass();
    }
    auto& ls = local_shadow_static_state;
    const auto act = static_cast<BbCp::DirectVk::LocalShadowStaticAction>(args.action);
    const bool valid_dim =
        (args.dim == 512u || args.dim == 256u || args.dim == 128u || args.dim == 64u);
    switch (act) {
    case BbCp::DirectVk::LocalShadowStaticAction::BeginBuild:
        ls = {};
        if (args.slot_id < Runtime::kMaxLocalShadowStaticSlots && valid_dim) {
            ls.build_active = true;
            ls.build_slot = args.slot_id;
            ls.build_dim = args.dim;
            ls.build_cam_hash = args.cam_hash;
        }
        break;
    case BbCp::DirectVk::LocalShadowStaticAction::LoadStatic:
        shadow_mdi_last_color_.valid = false;
        shadow_mdi_last_depth_.valid = false;
        skin_shadow_last_color_.valid = false;
        skin_shadow_last_depth_.valid = false;
        ls = {};
        if (args.slot_id < Runtime::kMaxLocalShadowStaticSlots && valid_dim) {
            ls.load_active = true;
            ls.load_full = false;
            ls.load_slot = args.slot_id;
            ls.load_dim = args.dim;
            ls.load_cam_hash = args.cam_hash;
            ls.load_has_dyn = (args.flags & 1u) != 0u;
            ls.load_color_done = false;
        }
        break;
    case BbCp::DirectVk::LocalShadowStaticAction::SaveStatic:
        if (ls.build_active && ls.build_slot == args.slot_id && ls.build_dim == args.dim &&
            ls.build_cam_hash == args.cam_hash && ls.build_color_id && ls.build_depth_id &&
            texture_cache.IsImageLive(ls.build_color_id) &&
            texture_cache.IsImageLive(ls.build_depth_id)) {
            if (vsm_blur_batcher && vsm_blur_batcher->HasPendingCopyBacks() &&
                vsm_blur_batcher->ConflictsWithCopyBack(ls.build_color_id, 0u,
                                                        ls.build_color_layer)) {
                vsm_blur_batcher->FlushCopyBacks(false);
            }
            auto& live_c = texture_cache.GetImage(ls.build_color_id);
            auto& live_d = texture_cache.GetImage(ls.build_depth_id);
            runtime.SaveLocalShadowStaticFace(ls.build_slot, ls.build_dim, ls.build_cam_hash,
                                              &live_c, ls.build_color_layer, &live_d,
                                              ls.build_depth_layer);
        } else {
            Runtime::NoteLocalShadowGpuFail(0u);
        }
        ls.build_active = false;
        ls.build_color_id = {};
        ls.build_depth_id = {};
        break;
    case BbCp::DirectVk::LocalShadowStaticAction::SaveFull:
        if (args.slot_id < Runtime::kMaxLocalShadowFullSlots && valid_dim && ls.face_color_id &&
            ls.face_color_dim == args.dim && texture_cache.IsImageLive(ls.face_color_id)) {
            if (vsm_blur_batcher && vsm_blur_batcher->HasPendingCopyBacks() &&
                vsm_blur_batcher->ConflictsWithCopyBack(ls.face_color_id, 0u,
                                                        ls.face_color_layer)) {
                vsm_blur_batcher->FlushCopyBacks(false);
            }
            auto& live_c = texture_cache.GetImage(ls.face_color_id);
            runtime.SaveLocalShadowFullFace(args.slot_id, args.dim, args.cam_hash, &live_c,
                                            ls.face_color_layer);
        } else {
            Runtime::NoteLocalShadowGpuFail(3u);
        }
        ls.face_color_id = {};
        ls.face_color_dim = 0u;
        break;
    case BbCp::DirectVk::LocalShadowStaticAction::LoadFull:
        shadow_mdi_last_color_.valid = false;
        shadow_mdi_last_depth_.valid = false;
        skin_shadow_last_color_.valid = false;
        skin_shadow_last_depth_.valid = false;
        ls = {};
        if (args.slot_id < Runtime::kMaxLocalShadowFullSlots && valid_dim) {
            ls.load_active = true;
            ls.load_full = true;
            ls.load_slot = args.slot_id;
            ls.load_dim = args.dim;
            ls.load_cam_hash = args.cam_hash;
            ls.load_has_dyn = false;
            ls.load_color_done = false;
        }
        break;
    default:
        ls = {};
        break;
    }
}

void Rasterizer::DirectShadowMdiDraw(const BbCp::DirectVk::ShadowMdiDrawArgs& args) {
    if (!shadow_mdi_pass || !static_mesh_registry ||
        static_mesh_registry->Mode() != ShadowMdiMode::Active) {
        return;
    }
    const auto& dbg_s = BbSettings::Get();
    if (dbg_s.dbg_shadow_mdi_force_legacy.load(std::memory_order_relaxed) ||
        BbUnifiedBisect::IsAllEverythingActive(dbg_s) ||
        dbg_s.dbg_bisect_skip_shadow_mdi.load(std::memory_order_relaxed) ||
        (dbg_s.dbg_draw_bisect.load(std::memory_order_relaxed) &&
         dbg_s.dbg_draw_filter.load(std::memory_order_relaxed) ==
             BbUnifiedBisect::kFilterShadowPasses &&
         dbg_s.dbg_draw_skip_shadow_mdi.load(std::memory_order_relaxed))) {
        if ((args.flags & 0x8000u) == 0u) {
            shadow_mdi_last_color_.valid = false;
            shadow_mdi_last_depth_.valid = false;
        }
        return;
    }
    if (!pending_tex_copies.empty()) {
        FlushPendingTextureRegionCopies();
    }
    if (HasPendingHleCopies()) {
        FlushPendingHleCopies(*this);
    }

    if ((args.flags & 0x8000u) != 0u) {
        // Phase 2B: Directional CSM cascade depth-only MDI into `live_csm_atlas` quadrant `0..3`.
        const u32 cascade_idx = args.flags & 3u;
        if (!shadow_mdi_csm_atlas_id_ ||
            !texture_cache.IsImageLive(shadow_mdi_csm_atlas_id_, shadow_mdi_csm_atlas_uid_)) {
            shadow_mdi_csm_atlas_id_ = {};
            shadow_mdi_csm_atlas_uid_ = 0u;
            shadow_mdi_pass->NoteTargetMiss();
            return;
        }
        auto& depth_img = texture_cache.GetImage(shadow_mdi_csm_atlas_id_);
        if (!depth_img.backing || !VideoCore::Image::IsCsmShadowAtlas(depth_img.info)) {
            shadow_mdi_csm_atlas_id_ = {};
            shadow_mdi_csm_atlas_uid_ = 0u;
            shadow_mdi_pass->NoteTargetMiss();
            return;
        }
        if (shadow_mdi_pass->ExecuteCsmCascade(args.batch_id, args.view_idx, cascade_idx,
                                               depth_img)) {
            begin_memo.valid = false;
            prepared_pass.valid = false;
            native_stage_a_pass.valid = false;
            native_stage_a_pass.has_dyn = false;
            InvalidateBoundGraphicsState();
            scheduler.BumpDescriptorStateEpoch();
            scheduler.GetDynamicState().Invalidate();
            if (native_consumer) {
                native_consumer->InvalidatePass();
            }
        }
        return;
    }

    const bool targets_ok =
        shadow_mdi_last_color_.valid && shadow_mdi_last_depth_.valid &&
        shadow_mdi_last_color_.id && shadow_mdi_last_depth_.id &&
        shadow_mdi_last_color_.dim == args.dim && shadow_mdi_last_depth_.dim == args.dim;
    const auto c_tgt = shadow_mdi_last_color_;
    const auto d_tgt = shadow_mdi_last_depth_;
    shadow_mdi_last_color_.valid = false;
    shadow_mdi_last_depth_.valid = false;
    if (!targets_ok || !texture_cache.IsImageLive(c_tgt.id, c_tgt.uid) ||
        !texture_cache.IsImageLive(d_tgt.id, d_tgt.uid)) {
        shadow_mdi_pass->NoteTargetMiss();
        return;
    }

    if (vsm_blur_batcher && vsm_blur_batcher->HasPendingCopyBacks() &&
        vsm_blur_batcher->ConflictsWithCopyBack(c_tgt.id, 0u, c_tgt.layer)) {
        vsm_blur_batcher->FlushCopyBacks(false);
    }

    auto& color_img = texture_cache.GetImage(c_tgt.id);
    auto& depth_img = texture_cache.GetImage(d_tgt.id);
    const bool is_pcss = BbSettings::EffectiveDynamicShadowsMode() >= 2;
    if (shadow_mdi_pass->ExecuteLocalShadowFace(args.batch_id, args.view_idx, args.dim, color_img,
                                                c_tgt.layer, depth_img, d_tgt.layer, is_pcss)) {
        begin_memo.valid = false;
        prepared_pass.valid = false;
        native_stage_a_pass.valid = false;
        native_stage_a_pass.has_dyn = false;
        InvalidateBoundGraphicsState();
        scheduler.BumpDescriptorStateEpoch();
        scheduler.GetDynamicState().Invalidate();
        if (native_consumer) {
            native_consumer->InvalidatePass();
        }
    }
}

void Rasterizer::DirectGbufMdiDraw(const BbCp::DirectVk::GbufMdiDrawArgs& args) {
    if (!gbuf_mdi_pass || !gbuf_mdi_pass->IsEnabled()) {
        return;
    }
    // Arm deferred execution on CPU 3 until the very first 6-MRT G-Buffer draw of pass 0x3e.
    // Bloodborne's `(subPass=4, phase=4)` OMSetRenderTargets runs AFTER `(4, 1)` and only flushes
    // all 6 G-Buffer RTVs + D32SfloatS8Uint DSV into `Gcn::Regs` right before the first G-Buffer
    // draw: deferring guarantees 100% live 6-MRT + Depth/Stencil + SceneTargets proxy without
    // touching `CGOutputMergerCacheGnm` or interrupting whatever pass preceded 0x3e.
    pending_gbuf_mdi_active_ = true;
    pending_gbuf_mdi_frame_id_ = args.frame_id;
    pending_gbuf_mdi_flags_ = args.flags;

    if (static_mesh_registry && static_mesh_registry->LiveInstanceCount() > 0u) {
        ++gbuf_mdi_armed_window_;
        const u64 now_ns = static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
        if (gbuf_mdi_warn_last_ns_ == 0u) {
            gbuf_mdi_warn_last_ns_ = now_ns;
        } else if (now_ns - gbuf_mdi_warn_last_ns_ >= 5'000'000'000ULL) {
            if (gbuf_mdi_armed_window_ >= 30u && gbuf_mdi_exec_window_ == 0u) {
                std::fprintf(stderr,
                             "[VkGbufMdiPass][WARN] DirectGbufMdiDraw armed %llu times in last 5s "
                             "with live instances=%u but executed 0 times (no 6-MRT draw fired "
                             "TryExecutePendingGbufMdiForCurrentDraw)!\n",
                             static_cast<unsigned long long>(gbuf_mdi_armed_window_),
                             static_mesh_registry->LiveInstanceCount());
                std::fflush(stderr);
            }
            gbuf_mdi_armed_window_ = 0u;
            gbuf_mdi_exec_window_ = 0u;
            gbuf_mdi_warn_last_ns_ = now_ns;
        }
    }
}

bool Rasterizer::TryExecutePendingGbufMdiForCurrentDraw(const GraphicsPipeline* pipeline) {
    const bool run_gbuf_mdi =
        pending_gbuf_mdi_active_ && gbuf_mdi_pass && gbuf_mdi_pass->IsEnabled();
    const bool run_skin_gbuf_mdi =
        pending_skin_gbuf_mdi_active_ && gpu_skinning_pass &&
        gpu_skinning_pass->Mode() == GpuSkinningMode::Active &&
        gpu_skinning_pass->GbufMode() == GpuSkinGbufMode::Active;
    const bool run_skin_gbuf_audit = pending_skin_gbuf_target_audit_ && gpu_skinning_pass &&
                                     gpu_skinning_pass->IsGbufAuditEnabled();
    if (!pipeline || (!run_gbuf_mdi && !run_skin_gbuf_mdi && !run_skin_gbuf_audit)) {
        return false;
    }
    // Fire strictly on the first Main Scene 6-MRT G-Buffer draw (bits 0..5 >= 5 active MRTs in
    // pipeline + all 6 color_buffers[0..5] bound in Gcn::Regs + valid Depth/Stencil target),
    // strictly BEFORE `PrepareRenderState` / `BeginRendering` of that legacy draw.
    const u32 gbuf_pipe_mrts = static_cast<u32>(pipeline->GetGraphicsKey().mrt_mask) & 0x3Fu;
    if (std::popcount(gbuf_pipe_mrts) < 5) {
        return false;
    }
    const auto& regs = Regs();
    for (u32 cb = 0u; cb < 6u; ++cb) {
        if (!regs.color_buffers[cb] || regs.color_buffers[cb].Address() == 0u) {
            return false;
        }
    }
    if (!regs.depth_buffer.DepthValid() || regs.depth_buffer.DepthAddress() == 0u) {
        return false;
    }

    GbufMdiTargetAudit audit{};
    for (u32 cb = 0u; cb < 6u; ++cb) {
        const auto& cbuf = regs.color_buffers[cb];
        if (cbuf && cbuf.Address() != 0u) {
            audit.mrt_mask |= (1u << cb);
            ++audit.color_count;
            audit.color_formats[cb] =
                GcnToVk::TrySurfaceFormat(cbuf.GetDataFmt(), cbuf.GetNumberFmt());
        }
    }
    audit.has_depth = regs.depth_buffer.DepthValid() && regs.depth_buffer.DepthAddress() != 0u;
    audit.has_stencil =
        regs.depth_buffer.StencilValid() && regs.depth_buffer.StencilAddress() != 0u;
    if (audit.has_depth) {
        audit.depth_format =
            GcnToVk::DepthFormat(regs.depth_buffer.z_info.format, regs.depth_buffer.stencil_info.format);
    }
    const auto db_ext = DbExtent();
    const auto cb0_ext = CbExtent(0u);
    audit.base_width = db_ext.width ? db_ext.width : cb0_ext.width;
    audit.base_height = db_ext.height ? db_ext.height : cb0_ext.height;
    if (audit.base_width == 0u || audit.base_height == 0u) {
        audit.base_width = regs.screen_scissor.bottom_right_x;
        audit.base_height = regs.screen_scissor.bottom_right_y;
    }
    if (scene_targets && upscaler && upscaler->RasterScaling() && scene_targets->Reduced() &&
        pipeline->GetGraphicsKey().num_samples == 1) {
        const auto sz = scene_targets->Size();
        audit.proxy_active = (sz.width > 0u && sz.height > 0u);
        audit.target_width = audit.proxy_active ? sz.width : audit.base_width;
        audit.target_height = audit.proxy_active ? sz.height : audit.base_height;
    } else {
        audit.proxy_active = false;
        audit.target_width = audit.base_width;
        audit.target_height = audit.base_height;
    }
    // Canonical 7th-MRT (`0xBF`) Object Motion Vectors predicate (shared across PipelineCache,
    // BeginRenderingFull, and GbufMdi so 6-MRT vs 8-attachment decisions never disagree).
    audit.motion_mrt_active =
        ObjectMotion::IsRuntimeActive(upscaler.get(), camera_motion.get());
    if (audit.motion_mrt_active) {
        audit.mrt_mask |= (1u << Shader::MotionVectors::Output); // 0xBF
    }
    audit.live_stencil_op_val = regs.stencil_ref_front.stencil_op_val;
    audit.live_stencil_mask = regs.stencil_ref_front.stencil_mask;
    audit.live_stencil_write_mask = regs.stencil_ref_front.stencil_write_mask;
    audit.live_stencil_enable = regs.depth_control.stencil_enable != 0u;
    audit.live_depth_func = static_cast<u32>(regs.depth_control.depth_func);
    audit.live_depth_enable = regs.depth_control.depth_enable != 0u;
    audit.trig_stencil_bad =
        (!audit.live_stencil_enable || audit.live_stencil_write_mask != 0xFFu);
    {
        const auto& stages = pipeline->GetStages();
        const auto* ps_stage = stages[static_cast<size_t>(Shader::SwStage::Fragment)];
        audit.trig_ps_hash = ps_stage ? static_cast<u32>(ps_stage->pgm_hash) : 0u;
    }
    audit.valid =
        (audit.color_count >= 6u && audit.has_depth && audit.target_width > 0u &&
         audit.target_height > 0u);

    if (run_skin_gbuf_audit) {
        pending_skin_gbuf_target_audit_ = false;
        GpuSkinGbufTargetAudit sk_tgt{};
        sk_tgt.width = audit.target_width;
        sk_tgt.height = audit.target_height;
        sk_tgt.mrt_mask = audit.mrt_mask;
        sk_tgt.color_count = audit.color_count;
        sk_tgt.proxy_active = audit.proxy_active;
        sk_tgt.has_depth = audit.has_depth;
        sk_tgt.has_stencil = audit.has_stencil;
        sk_tgt.obj_motion_active = audit.motion_mrt_active;
        sk_tgt.live_stencil_ref = audit.live_stencil_op_val;
        sk_tgt.live_stencil_wmask = audit.live_stencil_write_mask;
        sk_tgt.live_stencil_enable = audit.live_stencil_enable;
        sk_tgt.valid = audit.valid;
        gpu_skinning_pass->ObserveLiveGbufTargets(sk_tgt);
    }
    if (!run_gbuf_mdi && !run_skin_gbuf_mdi) {
        return false;
    }

    u32 frame_id = 0u;
    if (run_gbuf_mdi) {
        pending_gbuf_mdi_active_ = false;
        ++gbuf_mdi_exec_window_;
        frame_id = pending_gbuf_mdi_frame_id_;
    }
    u64 skin_snap_seq = 0u;
    if (run_skin_gbuf_mdi) {
        pending_skin_gbuf_mdi_active_ = false;
        skin_snap_seq = pending_skin_gbuf_mdi_seq_;
    }

    if (!pending_tex_copies.empty()) {
        FlushPendingTextureRegionCopies();
    }
    if (HasPendingHleCopies()) {
        FlushPendingHleCopies(*this);
    }

    const auto& gbuf_s = BbSettings::Get();
    const bool force_legacy =
        gbuf_s.dbg_gbuf_mdi_force_legacy.load(std::memory_order_relaxed) ||
        BbUnifiedBisect::IsAllEverythingActive(gbuf_s);
    const bool bisect_skip_static =
        gbuf_s.dbg_bisect_skip_static_gbuf_mdi.load(std::memory_order_relaxed);
    const bool want_active_static =
        run_gbuf_mdi && (gbuf_mdi_pass->Mode() == GbufMdiMode::Active) && !force_legacy &&
        !bisect_skip_static && audit.valid &&
        (static_mesh_registry && static_mesh_registry->LiveInstanceCount() > 0u) &&
        (bindless_registry && bindless_registry->IsAvailable());

    const bool skin_force_legacy =
        gbuf_s.dbg_skin_gbuf_force_legacy.load(std::memory_order_relaxed) ||
        gbuf_s.dbg_gpu_skinning_force_legacy.load(std::memory_order_relaxed) ||
        BbUnifiedBisect::IsAllEverythingActive(gbuf_s);
    const bool bisect_skip_skin =
        gbuf_s.dbg_bisect_skip_skin_gbuf_mdi.load(std::memory_order_relaxed);
    if (run_skin_gbuf_mdi && (skin_force_legacy || bisect_skip_skin)) {
        gpu_skinning_pass->ClearActiveGbufState();
    }
    const bool want_active_skin =
        run_skin_gbuf_mdi && !skin_force_legacy && !bisect_skip_skin && audit.valid &&
        (bindless_registry && bindless_registry->IsAvailable());

    const bool want_active_render = want_active_static || want_active_skin;

    GbufMdiRenderTargets render_targets{};
    std::array<VideoCore::Image*, 6> resolved_color_imgs{};
    std::array<VideoCore::Image::BackingImage::PendingClear, 6> saved_color_clears{};
    std::array<bool, 6> folded_color_clears{};
    std::array<VAddr, 6> touched_cmask_addrs{};
    std::array<u32, 6> touched_cmask_slices{};
    std::array<bool, 6> touched_cmask_was_clear{};
    VideoCore::Image* resolved_depth_img = nullptr;
    VideoCore::Image::BackingImage::PendingClear saved_depth_clear{};
    bool folded_depth_clear = false;
    VAddr touched_htile_addr = 0;
    u32 touched_htile_slice = 0;
    bool touched_htile_was_clear = false;
    bool motion_attached_clear = false;
    u32 motion_attached_w = 0u;
    u32 motion_attached_h = 0u;

    if (want_active_render) {
        // Ensure we are strictly outside any active RenderPass before issuing layout transitions.
        scheduler.EndRendering();

        // Stage 1: Resolve all 6 color images + depth image BEFORE mutating metadata/layouts so
        // SceneTargets proxy eligibility can be decided cleanly across all 6+1 targets atomically.
        std::array<VideoCore::ImageId, 6> col_ids{};
        std::array<std::optional<VideoCore::TextureCache::ImageDesc>, 6> col_descs{};
        std::array<vk::ImageView, 6> col_views{};
        std::array<VideoCore::ImageViewInfo, 6> col_view_infos{};
        bool all_ok = true;
        for (u32 cb = 0u; cb < 6u; ++cb) {
            const auto& col_buf = regs.color_buffers[cb];
            const auto& hint = CbExtent(cb);
            col_descs[cb].emplace(col_buf, hint);
            const VideoCore::ImageId img_id = texture_cache.FindImage(*col_descs[cb]);
            if (!img_id) {
                all_ok = false;
                break;
            }
            texture_cache.UpdateImage(img_id);
            auto& image = texture_cache.GetImage(img_id);
            if (VideoCore::True(image.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
                texture_cache.DemoteDirectImmutable(img_id);
            }
            const auto& view = texture_cache.FindRenderTarget(img_id, *col_descs[cb]);
            if (!view.image_view) {
                all_ok = false;
                break;
            }
            col_ids[cb] = img_id;
            resolved_color_imgs[cb] = &image;
            col_views[cb] = *view.image_view;
            col_view_infos[cb] = view.info;
        }

        const VAddr htile_address = regs.depth_htile_data_base.GetAddress();
        VideoCore::ImageId d_id{};
        std::optional<VideoCore::TextureCache::ImageDesc> ddesc{};
        vk::ImageView dview_handle{};
        VideoCore::ImageViewInfo dview_info{};
        if (all_ok) {
            ddesc.emplace(regs.depth_buffer, regs.depth_view, regs.depth_control, htile_address,
                          DbExtent());
            ddesc->view_info.is_storage = true;
            d_id = texture_cache.FindImage(*ddesc);
            if (!d_id) {
                all_ok = false;
            } else {
                texture_cache.UpdateImage(d_id);
                auto& dimg = texture_cache.GetImage(d_id);
                if (VideoCore::True(dimg.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
                    texture_cache.DemoteDirectImmutable(d_id);
                }
                const auto& dview = texture_cache.FindDepthTarget(d_id, *ddesc);
                if (!dview.image_view) {
                    all_ok = false;
                } else {
                    resolved_depth_img = &dimg;
                    dview_handle = *dview.image_view;
                    dview_info = dview.info;
                }
            }
        }

        // Stage 2: SceneTargets reduced-proxy eligibility (1:1 with BeginRenderingFull + ReducedPass).
        bool use_reduced_proxy = false;
        SceneResolution::Size proxy_size{};
        if (all_ok && scene_targets && upscaler && upscaler->RasterScaling() &&
            scene_targets->Reduced() && pipeline->GetGraphicsKey().num_samples == 1) {
            if (scene_targets->EligibleScene(*resolved_depth_img)) {
                scene_started = true;
                ui_pass_started = false;
            }
            if (scene_started) {
                std::optional<SceneResolution::Size> pass_size;
                const auto same_size = [&](const VideoCore::Image& img, u32 level) {
                    const auto p = scene_targets->ProxySize(img, level);
                    if (!pass_size) {
                        pass_size = p;
                    }
                    return *pass_size == p;
                };
                bool eligible = true;
                for (u32 cb = 0u; cb < 6u; ++cb) {
                    const auto& img = *resolved_color_imgs[cb];
                    const auto& range = col_descs[cb]->view_info.range;
                    if (!scene_targets->Eligible(img) || img.binding.is_bound ||
                        img.binding.needs_rebind || range.base.layer != 0u ||
                        !same_size(img, range.base.level)) {
                        eligible = false;
                        break;
                    }
                }
                if (eligible && (!scene_targets->Eligible(*resolved_depth_img) ||
                                 !same_size(*resolved_depth_img, 0u))) {
                    eligible = false;
                }
                if (eligible) {
                    use_reduced_proxy = true;
                    proxy_size = pass_size.value_or(scene_targets->Size());
                } else {
                    // Reduced pass could not proxy all 6+1 targets: cleanly fall back to Legacy
                    // on this frame rather than rasterizing MDI at native size into a reduced pass.
                    all_ok = false;
                }
            }
        }
        audit.proxy_active = use_reduced_proxy;

        RenderState rs{};
        rs.width = static_cast<u16>(use_reduced_proxy ? proxy_size.width : audit.base_width);
        rs.height = static_cast<u16>(use_reduced_proxy ? proxy_size.height : audit.base_height);
        rs.num_layers = 1u;
        rs.num_color_attachments = 6u;
        rs.secondary_contents = 0u;

        // Stage 3: Bind 6 color targets + depth target (either reduced SceneTargets proxies or
        // native images), preserving exact VkImageView formats (0 VUID-08911) and full rollback.
        if (all_ok) {
            for (u32 cb = 0u; cb < 6u; ++cb) {
                const auto& col_buf = regs.color_buffers[cb];
                auto& image = *resolved_color_imgs[cb];
                const u32 slice = col_view_infos[cb].range.base.layer;
                const u32 mip = col_view_infos[cb].range.base.level;
                const VAddr cmask_addr = col_buf.CmaskAddress();
                bool is_clear = texture_cache.IsMetaCleared(cmask_addr, slice);
                if (is_clear) {
                    touched_cmask_addrs[cb] = cmask_addr;
                    touched_cmask_slices[cb] = slice;
                    touched_cmask_was_clear[cb] = true;
                }
                texture_cache.TouchMeta(cmask_addr, slice, false);
                vk::ClearValue clear_value =
                    is_clear ? GcnToVk::ColorBufferClearValue(col_buf) : vk::ClearValue{};
                if (use_reduced_proxy) {
                    // 1:1 with BindColorAttachments (`!reduced` gates native pending_clear folding
                    // and native Transit; SceneTargets::Attachment manages proxy coherence/layout).
                    const auto target =
                        scene_targets->Attachment(col_ids[cb], col_descs[cb]->view_info, is_clear);
                    const vk::Format proxy_fmt = col_descs[cb]->view_info.format;
                    if (!target.view || proxy_fmt == vk::Format::eUndefined) {
                        all_ok = false;
                        break;
                    }
                    image.usage.render_target = 1u;
                    rs.color_attachments[cb].image_view = target.view;
                    rs.color_attachments[cb].image_layout = target.layout;
                    rs.color_attachments[cb].clear_value = clear_value.color.uint32;
                    rs.color_attachments[cb].is_clear = is_clear ? 1u : 0u;
                    // Exact format passed to vkCreateImageView in SceneTargets::View (line 689).
                    render_targets.color_formats[cb] = proxy_fmt;
                } else {
                    if (image.backing &&
                        image.backing->pending_clear.kind ==
                            VideoCore::Image::BackingImage::PendingClear::Kind::Color &&
                        image.backing->pending_clear.base_level == mip &&
                        image.backing->pending_clear.base_layer == slice &&
                        image.backing->pending_clear.level_count == 1u &&
                        image.backing->pending_clear.layer_count == 1u &&
                        col_view_infos[cb].range.extent.levels == 1u &&
                        col_view_infos[cb].range.extent.layers == 1u) {
                        saved_color_clears[cb] = image.backing->pending_clear;
                        folded_color_clears[cb] = true;
                        clear_value.color.uint32 = image.backing->pending_clear.color;
                        is_clear = true;
                        image.backing->pending_clear = {};
                    }
                    runtime.Transit(&image, vk::ImageLayout::eColorAttachmentOptimal,
                                    vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                                    vk::AccessFlagBits2::eColorAttachmentWrite |
                                        vk::AccessFlagBits2::eColorAttachmentRead,
                                    col_descs[cb]->view_info.range);
                    image.usage.render_target = 1u;
                    rs.width = std::min<u16>(
                        rs.width, static_cast<u16>(std::max(image.info.size.width >> mip, 1u)));
                    rs.height = std::min<u16>(
                        rs.height, static_cast<u16>(std::max(image.info.size.height >> mip, 1u)));
                    rs.color_attachments[cb].image_view = col_views[cb];
                    rs.color_attachments[cb].image_layout = image.backing->state.layout;
                    rs.color_attachments[cb].clear_value = clear_value.color.uint32;
                    rs.color_attachments[cb].is_clear = is_clear ? 1u : 0u;
                    // Match exact `VkImageView` format (image_view.cpp:187) so aliased RT views
                    // (e.g. RT4 `B10G11R11_UFLOAT_PACK32` on a 32-bit `R8G8B8A8_UNORM` backing image)
                    // never violate VUID-vkCmdDrawIndexedIndirectCount-dynamicRenderingUnusedAttachments-08911.
                    const vk::Format raw_view_fmt = static_cast<vk::Format>(
                        SelectAttachmentViewFormatRaw(static_cast<u32>(col_view_infos[cb].format),
                                                      static_cast<u32>(image.info.pixel_format)));
                    render_targets.color_formats[cb] =
                        instance.GetSupportedFormat(raw_view_fmt, image.format_features);
                }
            }
        }

        if (all_ok) {
            auto& dimg = *resolved_depth_img;
            const u32 dslice = dview_info.range.base.layer;
            bool is_depth_clear = texture_cache.IsMetaCleared(htile_address, dslice);
            if (is_depth_clear) {
                touched_htile_addr = htile_address;
                touched_htile_slice = dslice;
                touched_htile_was_clear = true;
            }
            bool is_stencil_clear = false;
            float depth_clear_val = regs.depth_clear;
            u32 stencil_clear_val = regs.stencil_clear;
            texture_cache.TouchMeta(htile_address, dslice, false);
            const bool has_stencil = dimg.info.props.has_stencil;
            if (use_reduced_proxy) {
                const bool discard_depth = is_depth_clear && (!has_stencil || is_stencil_clear);
                const auto target = scene_targets->Attachment(d_id, ddesc->view_info, discard_depth,
                                                              /*readonly_depth=*/false);
                const vk::Format proxy_dfmt =
                    dimg.backing ? dimg.backing->image.image_ci.format : vk::Format::eUndefined;
                if (!target.view || proxy_dfmt == vk::Format::eUndefined) {
                    all_ok = false;
                } else {
                    dimg.usage.depth_target = true;
                    rs.width = static_cast<u16>(proxy_size.width);
                    rs.height = static_cast<u16>(proxy_size.height);
                    rs.depth_stencil_attachment.image_view = target.view;
                    rs.depth_stencil_attachment.image_layout = target.layout;
                    rs.depth_stencil_attachment.clear_value[0] = std::bit_cast<u32>(depth_clear_val);
                    rs.depth_stencil_attachment.clear_value[1] = stencil_clear_val;
                    rs.depth_stencil_attachment.has_depth = true;
                    rs.depth_stencil_attachment.depth_clear = is_depth_clear;
                    rs.depth_stencil_attachment.has_stencil = has_stencil;
                    rs.depth_stencil_attachment.stencil_clear = is_stencil_clear;
                    // Exact format passed to vkCreateImageView in SceneTargets::View (line 689).
                    render_targets.depth_format = proxy_dfmt;
                    render_targets.depth_image = target.image;
                    render_targets.depth_layout = target.layout;
                    render_targets.depth_aspect_mask = dimg.aspect_mask;
                    render_targets.depth_base_layer = 0u;
                    if (bool(target.usage & vk::ImageUsageFlagBits::eSampled)) {
                        render_targets.depth_sampled_view =
                            scene_targets->DepthSampledView(d_id, ddesc->view_info);
                    }
                }
            } else {
                if (dimg.backing &&
                    dimg.backing->pending_clear.kind ==
                        VideoCore::Image::BackingImage::PendingClear::Kind::DepthStencil &&
                    dimg.backing->pending_clear.base_level == 0u &&
                    dimg.backing->pending_clear.base_layer == dslice &&
                    dimg.backing->pending_clear.level_count == 1u &&
                    dimg.backing->pending_clear.layer_count == 1u &&
                    dview_info.range.extent.layers == 1u) {
                    const auto& pc = dimg.backing->pending_clear;
                    const bool want_d = (pc.ds_aspect_mask & 1u) != 0u;
                    const bool want_s = (pc.ds_aspect_mask & 2u) != 0u;
                    if ((!want_d || regs.depth_buffer.DepthValid()) &&
                        (!want_s || regs.depth_buffer.StencilValid())) {
                        saved_depth_clear = pc;
                        folded_depth_clear = true;
                        if (want_d && !is_depth_clear) {
                            is_depth_clear = true;
                            depth_clear_val = pc.depth;
                        }
                        if (want_s) {
                            is_stencil_clear = true;
                            stencil_clear_val = pc.stencil;
                        }
                        dimg.backing->pending_clear = {};
                    }
                }
                const vk::ImageLayout dlayout =
                    has_stencil ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                : vk::ImageLayout::eDepthAttachmentOptimal;
                runtime.Transit(&dimg, dlayout,
                                vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                                    vk::PipelineStageFlagBits2::eLateFragmentTests,
                                vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                                    vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
                                ddesc->view_info.range);
                dimg.usage.depth_target = true;
                rs.width = std::min<u16>(rs.width, static_cast<u16>(dimg.info.size.width));
                rs.height = std::min<u16>(rs.height, static_cast<u16>(dimg.info.size.height));
                rs.depth_stencil_attachment.image_view = dview_handle;
                rs.depth_stencil_attachment.image_layout = dlayout;
                rs.depth_stencil_attachment.clear_value[0] = std::bit_cast<u32>(depth_clear_val);
                rs.depth_stencil_attachment.clear_value[1] = stencil_clear_val;
                rs.depth_stencil_attachment.has_depth = true;
                rs.depth_stencil_attachment.depth_clear = is_depth_clear;
                rs.depth_stencil_attachment.has_stencil = has_stencil;
                rs.depth_stencil_attachment.stencil_clear = is_stencil_clear;
                render_targets.depth_format =
                    instance.GetSupportedFormat(dimg.info.pixel_format, dimg.format_features);
                render_targets.depth_image = dimg.GetImage();
                render_targets.depth_layout = dlayout;
                render_targets.depth_aspect_mask = dimg.aspect_mask;
                render_targets.depth_base_layer = dview_info.range.base.layer;
                if (bool(dimg.usage_flags & vk::ImageUsageFlagBits::eSampled)) {
                    VideoCore::ImageViewInfo depth_vi{};
                    depth_vi.type = Gcn::ImageType::Color2D;
                    depth_vi.format = vk::Format::eD32Sfloat;
                    depth_vi.range = ddesc->view_info.range;
                    depth_vi.range.extent.levels = 1u;
                    depth_vi.range.extent.layers = 1u;
                    depth_vi.is_storage = false;
                    render_targets.depth_sampled_view = *dimg.FindView(depth_vi, false).image_view;
                }
            }
        }

        // Stage 4: Flush native barriers, optionally attach 7-MRT RG32UI Object Motion Vectors
        // (`0xBF`, slot 7), and populate viewport jitter + `SceneMipBias`.
        if (all_ok && rs.width > 0u && rs.height > 0u) {
            if (!use_reduced_proxy) {
                runtime.FlushImageBarriers();
            }
            if (audit.motion_mrt_active) {
                if (object_motion && object_motion->Enabled()) {
                    // GbufMdi runs strictly before the first legacy draw of Main Scene pass 0x3e:
                    // Attach() transitions the (rs.width x rs.height) RG32UI motion image (native
                    // or reduced proxy) to eColorAttachmentOptimal, clears once per frame to
                    // {0u, 0xBF800000u} (`obj_depth = -1.0f` -> analytical CameraMotion), leaves
                    // slot 6 unused (VK_NULL_HANDLE / eUndefined), and binds slot 7 (`num=8`).
                    // Even if a prior dynamic pass had written slot 7, camera_motion.comp depth-
                    // tests `abs(obj_depth - depth) < depth_threshold` against GbufMdi's written Z.
                    object_motion->Attach(rs, rs.width, rs.height);
                    motion_attached_clear =
                        (rs.color_attachments[Shader::MotionVectors::Output].is_clear != 0u);
                    motion_attached_w = rs.width;
                    motion_attached_h = rs.height;
                    render_targets.motion_mrt = true;
                } else {
                    all_ok = false;
                }
            }
        }

        if (all_ok && rs.width > 0u && rs.height > 0u) {
            audit.target_width = rs.width;
            audit.target_height = rs.height;
            render_targets.ready = true;
            render_targets.render_state = rs;
            render_targets.width = rs.width;
            render_targets.height = rs.height;
            if (upscaler && upscaler->Enabled()) {
                render_targets.jitter = upscaler->Jitter();
                if (!BbToggle::Disabled(BbToggle::SceneMipBias)) {
                    render_targets.mip_lod_bias = upscaler->SceneMipBias();
                }
            }
            // Sealed (`0x0e573d0` game_engine_adhoc_gx.cpp:4689-4699 + `0x225279e`/`0x2252963` +
            // `0x22b2df4`): Main Scene 0x3e opaque G-Buffer (passMode=0x0f) MUST write stencil 0x09
            // (0x08=G-Buffer geometry tested by deferred lighting ps_d92266b9 | 0x01=shadow receiver)
            // with full 0xFF compare/write masks. NEVER inherit stencil_enable / mask / write_mask
            // from an arbitrary first 6-MRT worker draw (which may have stencil_enable=0 or wmask=0
            // and silently zero stencil -> black/flickering walls in deferred lighting!).
            const bool has_stencil_target =
                audit.has_stencil || (resolved_depth_img && resolved_depth_img->info.props.has_stencil);
            if (has_stencil_target) {
                render_targets.stencil_ref = 0x09u;
                render_targets.stencil_compare_mask = 0xFFu;
                render_targets.stencil_write_mask = 0xFFu;
            } else {
                render_targets.stencil_ref = 0u;
                render_targets.stencil_compare_mask = 0xFFu;
                render_targets.stencil_write_mask = 0u;
            }
            if (!use_reduced_proxy) {
                for (u32 cb = 0u; cb < 6u; ++cb) {
                    last_gbuf_rt_ids_[cb] = col_ids[cb];
                    last_gbuf_rt_fmts_[cb] = render_targets.color_formats[cb];
                }
                last_gbuf_db_id_ = d_id;
                last_gbuf_w_ = render_targets.width;
                last_gbuf_h_ = render_targets.height;
            }
        }
    }

    // Wave 1 Step 3.3b: Both 7-MRT Motion Vectors (`0xBF`) and `SceneTargets` reduced proxies are
    // natively supported; only flag blocked fallback if an Active frame failed target/proxy setup.
    if (run_gbuf_mdi) {
        StaticMeshRegistry::SetGbufMotionOrProxyBlockedGlobal(want_active_static &&
                                                              !render_targets.ready);
    }

    // B6-3: Prepare Skinned G-Buffer MDI descriptors & EnvMap/PaintTex image transitions strictly
    // OUTSIDE Dynamic Rendering BEFORE `gbuf_mdi_pass->ExecuteFrame`, so Static + Skinned G-Buffer
    // MDI execute inside ONE continuous Dynamic Rendering pass (0 extra RenderPass break/ROP flush)!
    Vulkan::VkGpuSkinningPass::PreparedGbufMdi skin_prep{};
    if (want_active_skin) {
        if (render_targets.ready) {
            skin_prep = gpu_skinning_pass->PrepareGbufMdi(skin_snap_seq, render_targets,
                                                          texture_cache);
        } else {
            gpu_skinning_pass->NoteGbufTargetMiss();
        }
    }

    struct SkinOverlayBridge {
        Vulkan::VkGpuSkinningPass* pass;
        Vulkan::VkGpuSkinningPass::PreparedGbufMdi* prep;
    } skin_bridge{gpu_skinning_pass.get(), &skin_prep};
    Vulkan::GbufMdiInlineOverlay skin_overlay{};
    if (skin_prep.valid) {
        skin_overlay.ctx = &skin_bridge;
        skin_overlay.record_fn = [](void* ctx) {
            auto* b = static_cast<SkinOverlayBridge*>(ctx);
            b->pass->RecordPreparedGbufMdiInline(*b->prep);
        };
    }

    bool static_executed = false;
    bool static_rendered_active = false;
    if (run_gbuf_mdi) {
        static_executed = gbuf_mdi_pass->ExecuteFrame(
            frame_id, audit,
            (want_active_static && render_targets.ready) ? &render_targets : nullptr,
            skin_prep.valid ? &skin_overlay : nullptr);
        static_rendered_active = static_executed && gbuf_mdi_pass->Stats().last_rendered_active;
    }

    bool skin_rendered_active = false;
    if (skin_prep.valid) {
        if (skin_overlay.executed) {
            gpu_skinning_pass->FinalizePreparedGbufMdi(skin_prep, render_targets.motion_mrt);
            skin_rendered_active = true;
        } else {
            skin_rendered_active = gpu_skinning_pass->ExecutePreparedGbufMdiStandalone(
                skin_prep, render_targets, /*already_cleared=*/static_rendered_active);
        }
    }

    // If pending clears, CMASK/HTILE clear flags, or ObjectMotion first-clear were armed in
    // anticipation of Phase B rendering, but NEITHER Static nor Skinned G-Buffer MDI rendered,
    // restore them atomically for the following legacy draw.
    if (!static_rendered_active && !skin_rendered_active) {
        for (u32 cb = 0u; cb < 6u; ++cb) {
            if (touched_cmask_was_clear[cb]) {
                texture_cache.TouchMeta(touched_cmask_addrs[cb], touched_cmask_slices[cb], true);
            }
            if (folded_color_clears[cb] && resolved_color_imgs[cb] &&
                resolved_color_imgs[cb]->backing) {
                resolved_color_imgs[cb]->backing->pending_clear = saved_color_clears[cb];
            }
        }
        if (touched_htile_was_clear) {
            texture_cache.TouchMeta(touched_htile_addr, touched_htile_slice, true);
        }
        if (folded_depth_clear && resolved_depth_img && resolved_depth_img->backing) {
            resolved_depth_img->backing->pending_clear = saved_depth_clear;
        }
        if (motion_attached_clear && object_motion) {
            object_motion->RollbackUnrenderedClear(motion_attached_w, motion_attached_h);
        }
    }

    if (static_executed || skin_rendered_active) {
        // ExecuteFrame / ExecuteGbufMdi call `scheduler.EndRendering()` and bind native 6/7-MRT
        // G-Buffer pipelines/dynamic state/empty Set 1/Set 2: invalidate ALL cached pass, pipeline,
        // Set 1 motion layout, and dynamic-state memos so the following legacy draw rebinds cleanly.
        begin_memo.valid = false;
        prepared_pass.valid = false;
        native_stage_a_pass.valid = false;
        InvalidateBoundGraphicsState();
        scheduler.BumpDescriptorStateEpoch();
        scheduler.GetDynamicState().Invalidate();
        if (native_consumer) {
            native_consumer->InvalidatePassKeepDyn();
        }
        return true;
    }
    return false;
}

void Rasterizer::DirectClusteredLightBind(const BbCp::DirectVk::ClusteredLightBindArgs& args) {
    if (clustered_light_pass_enabled_ && clustered_light_pass) {
        clustered_light_pass->BindPendingSnapSeq(args.snap_seq);
    }
}

void Rasterizer::DirectGpuSkinningDispatch(const BbCp::DirectVk::GpuSkinningDispatchArgs& args) {
    if (gpu_skinning_pass_enabled_ && gpu_skinning_pass) {
        if (direct_buffers.NeedsProcessEvents(scheduler.IsRendering())) [[unlikely]] {
            direct_buffers.ProcessEvents(memory);
        }
        (void)gpu_skinning_pass->ExecuteCompute(args.snap_seq, direct_buffers, buffer_cache);
        if (gpu_skinning_pass->IsGbufAuditEnabled()) {
            pending_skin_gbuf_target_audit_ = true;
        }
    }
}

void Rasterizer::DirectSkinShadowMdiDraw(const BbCp::DirectVk::SkinShadowMdiDrawArgs& args) {
    if (!gpu_skinning_pass_enabled_ || !gpu_skinning_pass ||
        gpu_skinning_pass->Mode() != GpuSkinningMode::Active) {
        if ((args.flags & 0x8000u) == 0u) {
            skin_shadow_last_color_.valid = false;
            skin_shadow_last_depth_.valid = false;
        }
        return;
    }
    const auto& dbg_s = BbSettings::Get();
    const bool bisect_on = dbg_s.dbg_draw_bisect.load(std::memory_order_relaxed);
    const int bisect_filt =
        bisect_on ? dbg_s.dbg_draw_filter.load(std::memory_order_relaxed) : -1;
    const bool skip_skin_shadow =
        dbg_s.dbg_gpu_skinning_force_legacy.load(std::memory_order_relaxed) ||
        BbUnifiedBisect::IsAllEverythingActive(dbg_s) ||
        dbg_s.dbg_bisect_skip_shadow_mdi.load(std::memory_order_relaxed) ||
        dbg_s.dbg_draw_force_legacy_shadows.load(std::memory_order_relaxed) ||
        (bisect_on && bisect_filt == BbUnifiedBisect::kFilterShadowPasses &&
         dbg_s.dbg_draw_skip_shadow_mdi.load(std::memory_order_relaxed));
    if (skip_skin_shadow) [[unlikely]] {
        if ((args.flags & 0x8000u) == 0u) {
            skin_shadow_last_color_.valid = false;
            skin_shadow_last_depth_.valid = false;
        }
        return;
    }
    if (!pending_tex_copies.empty()) {
        FlushPendingTextureRegionCopies();
    }
    if (HasPendingHleCopies()) {
        FlushPendingHleCopies(*this);
    }

    auto invalidate_after_draw = [this]() {
        begin_memo.valid = false;
        prepared_pass.valid = false;
        native_stage_a_pass.valid = false;
        native_stage_a_pass.has_dyn = false;
        InvalidateBoundGraphicsState();
        scheduler.BumpDescriptorStateEpoch();
        scheduler.GetDynamicState().Invalidate();
        if (native_consumer) {
            native_consumer->InvalidatePass();
        }
    };

    if ((args.flags & 0x8000u) != 0u) {
        // CSM cascade (`live_csm_atlas` or `CsmDynamicAtlas`).
        VideoCore::Image* csm_live_img = nullptr;
        if (shadow_mdi_csm_atlas_id_) {
            if (texture_cache.IsImageLive(shadow_mdi_csm_atlas_id_, shadow_mdi_csm_atlas_uid_)) {
                auto& img = texture_cache.GetImage(shadow_mdi_csm_atlas_id_);
                if (img.backing && VideoCore::Image::IsCsmShadowAtlas(img.info)) {
                    csm_live_img = &img;
                } else {
                    shadow_mdi_csm_atlas_id_ = {};
                    shadow_mdi_csm_atlas_uid_ = 0u;
                }
            } else {
                shadow_mdi_csm_atlas_id_ = {};
                shadow_mdi_csm_atlas_uid_ = 0u;
            }
        }
        if (gpu_skinning_pass->ExecuteShadowMdi(args.snap_seq, args.view_idx, csm_live_img, nullptr,
                                                0u, nullptr, 0u, false)) {
            invalidate_after_draw();
        }
        return;
    }

    // Local Shadow face (`Decision::Hit`, `Decision::Build`, or `Decision::Normal`).
    const u32 dim = args.flags & 0xFFFFu;
    const bool targets_ok =
        skin_shadow_last_color_.valid && skin_shadow_last_depth_.valid &&
        skin_shadow_last_color_.id && skin_shadow_last_depth_.id &&
        skin_shadow_last_color_.dim == dim && skin_shadow_last_depth_.dim == dim;
    const auto c_tgt = skin_shadow_last_color_;
    const auto d_tgt = skin_shadow_last_depth_;
    skin_shadow_last_color_.valid = false;
    skin_shadow_last_depth_.valid = false;
    if (!targets_ok || !texture_cache.IsImageLive(c_tgt.id, c_tgt.uid) ||
        !texture_cache.IsImageLive(d_tgt.id, d_tgt.uid)) {
        gpu_skinning_pass->NoteShadowTargetMiss();
        return;
    }
    if (vsm_blur_batcher && vsm_blur_batcher->HasPendingCopyBacks() &&
        vsm_blur_batcher->ConflictsWithCopyBack(c_tgt.id, 0u, c_tgt.layer)) {
        vsm_blur_batcher->FlushCopyBacks(false);
    }
    auto& color_img = texture_cache.GetImage(c_tgt.id);
    auto& depth_img = texture_cache.GetImage(d_tgt.id);
    const bool is_pcss = BbSettings::EffectiveDynamicShadowsMode() >= 2;
    if (gpu_skinning_pass->ExecuteShadowMdi(args.snap_seq, args.view_idx, nullptr, &color_img,
                                            c_tgt.layer, &depth_img, d_tgt.layer, is_pcss)) {
        invalidate_after_draw();
    }
}

void Rasterizer::DirectSkinGbufMdiDraw(const BbCp::DirectVk::SkinGbufMdiDrawArgs& args) {
    if (!gpu_skinning_pass_enabled_ || !gpu_skinning_pass ||
        gpu_skinning_pass->Mode() != GpuSkinningMode::Active ||
        gpu_skinning_pass->GbufMode() != GpuSkinGbufMode::Active) {
        return;
    }
    pending_skin_gbuf_mdi_active_ = true;
    pending_skin_gbuf_mdi_seq_ = args.snap_seq;
    pending_skin_gbuf_mdi_flags_ = args.flags;
}

void Rasterizer::DirectSkinVelMdiDraw(const BbCp::DirectVk::SkinVelMdiDrawArgs& args) {
    if (!gpu_skinning_pass_enabled_ || !gpu_skinning_pass ||
        gpu_skinning_pass->Mode() != GpuSkinningMode::Active) {
        return;
    }
    const auto& vel_s = BbSettings::Get();
    if (vel_s.dbg_skin_vel_force_legacy.load(std::memory_order_relaxed) ||
        vel_s.dbg_gpu_skinning_force_legacy.load(std::memory_order_relaxed) ||
        vel_s.dbg_bisect_skip_skin_vel.load(std::memory_order_relaxed) ||
        !BbSettings::NativePostFxActive()) {
        gpu_skinning_pass->ClearActiveVelState();
        return;
    }
    if (!gpu_skinning_pass->HasVelDrawsForSeq(args.snap_seq)) {
        gpu_skinning_pass->ConsumeEmptyVelFrame(args.snap_seq);
        return;
    }
    if (!pending_tex_copies.empty()) {
        FlushPendingTextureRegionCopies();
    }
    if (HasPendingHleCopies()) {
        FlushPendingHleCopies(*this);
    }

    auto invalidate_after_draw = [this]() {
        begin_memo.valid = false;
        prepared_pass.valid = false;
        native_stage_a_pass.valid = false;
        native_stage_a_pass.has_dyn = false;
        InvalidateBoundGraphicsState();
        scheduler.BumpDescriptorStateEpoch();
        scheduler.GetDynamicState().Invalidate();
        if (native_consumer) {
            native_consumer->InvalidatePass();
        }
    };

    auto bail_target_miss = [&]() {
        gpu_skinning_pass->NoteVelTargetMiss();
        gpu_skinning_pass->ConsumeEmptyVelFrame(args.snap_seq);
    };

    // Unpack explicit Pass `0x2e` `velWrap` (`*(viewBytes+0xd10)+0x10`) and `halfDepth`
    // (`*(viewBytes+0xd20)+0x10`) raw GNM descriptors captured on CPU 1 -> CPU 2.
    // NEVER read stale `Regs().color_buffers[0]` / `Regs().depth_buffer`: Bloodborne's
    // `OMSetRenderTargets(velWrap, halfDepth)` at `(0x2e, 3)` only dirties CPU 2's lazy
    // `CGOutputMergerCacheGnm` and does NOT emit `SetRenderTarget`/`SetDepthRenderTarget`
    // until the first legacy `0x2f` draw runs!
    GpuSkinVelRawTargets raw_targets{};
    if (!gpu_skinning_pass->PeekVelTargetsForSeq(args.snap_seq, raw_targets) ||
        !raw_targets.valid) {
        bail_target_miss();
        return;
    }

    Gcn::ColorBuffer cb0{};
    static_assert(sizeof(cb0) >= 11u * sizeof(u32));
    std::memcpy(&cb0, raw_targets.vel_rt_regs, 11u * sizeof(u32));
    Gcn::CbDbExtent cb0_ext{};
    cb0_ext.raw = raw_targets.vel_rt_regs[6];

    Gcn::DepthBuffer db{};
    static_assert(sizeof(db) == 8u * sizeof(u32));
    std::memcpy(&db, raw_targets.depth_rt_regs, 8u * sizeof(u32));
    Gcn::DepthView db_view_reg{};
    static_assert(sizeof(db_view_reg) == sizeof(u32));
    std::memcpy(&db_view_reg, &raw_targets.depth_rt_regs[8], sizeof(u32));
    const VAddr htile_addr = static_cast<VAddr>(raw_targets.depth_rt_regs[9]) << 8u;
    Gcn::CbDbExtent db_ext{};
    db_ext.raw = raw_targets.depth_rt_regs[12];

    Gcn::DepthControl vel_depth_ctrl{};
    vel_depth_ctrl.depth_enable = 1u;
    vel_depth_ctrl.depth_write_enable = 1u;
    vel_depth_ctrl.stencil_enable = 0u;
    vel_depth_ctrl.depth_func = Gcn::CompareFunc::LessEqual;

    if (!cb0 || cb0.Address() == 0u || cb0.GetDataFmt() == Gcn::DataFormat::FormatInvalid ||
        !db.DepthValid() || db.DepthAddress() == 0u) {
        bail_target_miss();
        return;
    }

    VideoCore::TextureCache::ImageDesc cb0_desc{cb0, cb0_ext};
    const VideoCore::ImageId cb0_id = texture_cache.FindImage(cb0_desc);
    if (!cb0_id) {
        bail_target_miss();
        return;
    }
    texture_cache.UpdateImage(cb0_id);
    auto& cb0_img = texture_cache.GetImage(cb0_id);
    if (VideoCore::True(cb0_img.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
        texture_cache.DemoteDirectImmutable(cb0_id);
    }
    const auto& cb0_view = texture_cache.FindRenderTarget(cb0_id, cb0_desc);
    if (!cb0_view.image_view) {
        bail_target_miss();
        return;
    }
    const VideoCore::ImageViewInfo cb0_vinfo = cb0_view.info;

    VideoCore::TextureCache::ImageDesc db_desc{db, db_view_reg, vel_depth_ctrl, htile_addr, db_ext};
    const VideoCore::ImageId db_id = texture_cache.FindImage(db_desc);
    if (!db_id) {
        bail_target_miss();
        return;
    }
    texture_cache.UpdateImage(db_id);
    auto& db_img = texture_cache.GetImage(db_id);
    if (VideoCore::True(db_img.flags & VideoCore::ImageFlagBits::DirectImmutable)) {
        texture_cache.DemoteDirectImmutable(db_id);
    }
    const auto& db_view = texture_cache.FindDepthTarget(db_id, db_desc);
    if (!db_view.image_view) {
        bail_target_miss();
        return;
    }

    const u32 cb0_mip = cb0_vinfo.range.base.level;
    const u32 cb0_slice = cb0_vinfo.range.base.layer;
    const u32 cb0_w = std::max(cb0_img.info.size.width >> cb0_mip, 1u);
    const u32 cb0_h = std::max(cb0_img.info.size.height >> cb0_mip, 1u);
    const u32 db_w = std::max(db_img.info.size.width, 1u);
    const u32 db_h = std::max(db_img.info.size.height, 1u);

    // Hard Defense-in-Depth Guard: guarantee `(velWrap, halfDepth)` match in extent AND are
    // strictly half-resolution relative to the main scene (mathematically impossible to touch
    // the full-resolution HDR scene color / full-res depth buffer).
    u32 main_scene_w = 0u;
    u32 main_scene_h = 0u;
    if (last_scene_depth_id &&
        texture_cache.IsImageLive(last_scene_depth_id, last_scene_depth_uid)) {
        const auto& sc_d = texture_cache.GetImageUntouched(last_scene_depth_id);
        main_scene_w = sc_d.info.size.width;
        main_scene_h = sc_d.info.size.height;
    } else if (scene_targets && scene_targets->BaseSize().width > 0u &&
               scene_targets->BaseSize().height > 0u) {
        main_scene_w = scene_targets->BaseSize().width;
        main_scene_h = scene_targets->BaseSize().height;
    } else {
        main_scene_w = raw_targets.scene_width;
        main_scene_h = raw_targets.scene_height;
    }
    if ((last_scene_depth_id && db_id == last_scene_depth_id) ||
        !IsValidGpuSkinVelHalfResTarget(cb0_w, cb0_h, db_w, db_h, main_scene_w, main_scene_h)) {
        bail_target_miss();
        return;
    }

    const u32 base_w = cb0_w;
    const u32 base_h = cb0_h;

    bool use_reduced_proxy = false;
    SceneResolution::Size proxy_size{};
    if (scene_targets && upscaler && upscaler->RasterScaling() && scene_targets->Reduced() &&
        scene_started && cb0.NumSamples() <= 1u) {
        if (scene_targets->Eligible(cb0_img) && !cb0_img.binding.is_bound &&
            !cb0_img.binding.needs_rebind && cb0_slice == 0u &&
            scene_targets->Eligible(db_img)) {
            const auto cb_ps = scene_targets->ProxySize(cb0_img, cb0_mip);
            const auto db_ps = scene_targets->ProxySize(db_img, 0u);
            if (cb_ps == db_ps && cb_ps.width > 0u && cb_ps.height > 0u) {
                use_reduced_proxy = true;
                proxy_size = cb_ps;
            }
        }
    }

    GpuSkinVelRenderTargets rt{};
    rt.has_stencil = db_img.info.props.has_stencil;
    rt.mb_fps_q4 = FrameMbFpsQ4();
    rt.native_postfx = BbSettings::NativePostFxActive();

    const VAddr cmask_addr = cb0.CmaskAddress();
    bool cb0_is_clear = texture_cache.IsMetaCleared(cmask_addr, cb0_slice);
    const bool cmask_was_clear = cb0_is_clear;
    vk::ClearValue cb0_clear_val =
        cb0_is_clear ? GcnToVk::ColorBufferClearValue(cb0) : vk::ClearValue{};
    bool folded_cb0_clear = false;
    VideoCore::Image::BackingImage::PendingClear saved_cb0_clear{};

    scheduler.EndRendering();

    if (use_reduced_proxy) {
        const vk::Format proxy_cfmt = cb0_desc.view_info.format;
        const vk::Format proxy_dfmt =
            db_img.backing ? db_img.backing->image.image_ci.format : vk::Format::eUndefined;
        if (proxy_cfmt == vk::Format::eUndefined || proxy_dfmt == vk::Format::eUndefined) {
            bail_target_miss();
            return;
        }
        const auto c_tgt = scene_targets->Attachment(cb0_id, cb0_desc.view_info, cb0_is_clear);
        const auto d_tgt = scene_targets->Attachment(db_id, db_desc.view_info,
                                                     /*discard_depth=*/false,
                                                     /*readonly_depth=*/false);
        if (!c_tgt.view || !d_tgt.view) {
            bail_target_miss();
            return;
        }
        texture_cache.TouchMeta(cmask_addr, cb0_slice, false);
        cb0_img.usage.render_target = 1u;
        db_img.usage.depth_target = true;
        rt.color_view = c_tgt.view;
        rt.color_layout = c_tgt.layout;
        rt.color_format = proxy_cfmt;
        rt.color_clear_value = cb0_clear_val.color;
        rt.color_is_clear = cb0_is_clear;
        rt.depth_view = d_tgt.view;
        rt.depth_layout = d_tgt.layout;
        rt.depth_format = proxy_dfmt;
        rt.width = proxy_size.width;
        rt.height = proxy_size.height;
        rt.valid = true;
    } else {
        if (!cb0_img.backing || !db_img.backing) {
            bail_target_miss();
            return;
        }
        const vk::Format raw_cfmt = static_cast<vk::Format>(
            SelectAttachmentViewFormatRaw(static_cast<u32>(cb0_vinfo.format),
                                          static_cast<u32>(cb0_img.info.pixel_format)));
        const vk::Format cfmt = instance.GetSupportedFormat(raw_cfmt, cb0_img.format_features);
        const vk::Format dfmt = db_img.backing->image.image_ci.format;
        if (cfmt == vk::Format::eUndefined || dfmt == vk::Format::eUndefined || base_w == 0u ||
            base_h == 0u) {
            bail_target_miss();
            return;
        }
        if (cb0_img.backing->pending_clear.kind ==
                VideoCore::Image::BackingImage::PendingClear::Kind::Color &&
            cb0_img.backing->pending_clear.base_level == cb0_mip &&
            cb0_img.backing->pending_clear.base_layer == cb0_slice &&
            cb0_img.backing->pending_clear.level_count == 1u &&
            cb0_img.backing->pending_clear.layer_count == 1u &&
            cb0_vinfo.range.extent.levels == 1u && cb0_vinfo.range.extent.layers == 1u) {
            saved_cb0_clear = cb0_img.backing->pending_clear;
            folded_cb0_clear = true;
            cb0_clear_val.color.uint32 = cb0_img.backing->pending_clear.color;
            cb0_is_clear = true;
            cb0_img.backing->pending_clear = {};
        }
        texture_cache.TouchMeta(cmask_addr, cb0_slice, false);
        runtime.Transit(&cb0_img, vk::ImageLayout::eColorAttachmentOptimal,
                        vk::PipelineStageFlagBits2::eColorAttachmentOutput,
                        vk::AccessFlagBits2::eColorAttachmentWrite |
                            vk::AccessFlagBits2::eColorAttachmentRead,
                        cb0_desc.view_info.range);
        const vk::ImageLayout dlayout = rt.has_stencil
                                            ? vk::ImageLayout::eDepthStencilAttachmentOptimal
                                            : vk::ImageLayout::eDepthAttachmentOptimal;
        runtime.Transit(&db_img, dlayout,
                        vk::PipelineStageFlagBits2::eEarlyFragmentTests |
                            vk::PipelineStageFlagBits2::eLateFragmentTests,
                        vk::AccessFlagBits2::eDepthStencilAttachmentRead |
                            vk::AccessFlagBits2::eDepthStencilAttachmentWrite,
                        db_desc.view_info.range);
        cb0_img.usage.render_target = 1u;
        db_img.usage.depth_target = true;
        rt.color_view = *cb0_view.image_view;
        rt.color_layout = cb0_img.backing->state.layout;
        rt.color_format = cfmt;
        rt.color_clear_value = cb0_clear_val.color;
        rt.color_is_clear = cb0_is_clear;
        rt.depth_view = *db_view.image_view;
        rt.depth_layout = db_img.backing->state.layout;
        rt.depth_format = dfmt;
        rt.width = base_w;
        rt.height = base_h;
        rt.valid = true;
    }

    runtime.FlushImageBarriers();

    if (gpu_skinning_pass->ExecuteVelMdi(args.snap_seq, rt)) {
        invalidate_after_draw();
    } else {
        if (folded_cb0_clear && cb0_img.backing) {
            cb0_img.backing->pending_clear = saved_cb0_clear;
        }
        if (cmask_was_clear) {
            texture_cache.TouchMeta(cmask_addr, cb0_slice, true);
        }
    }
}

namespace {

/// Exact sampled-image descriptor index of `g_SSAOTexture` (`slot=33`) inside Bloodborne's legacy
/// local-light fragment shaders (verified directly from `Filter_GXLightAcc_*.ppo.asm`).
[[nodiscard]] u32 LegacyLightAccSsaoImageIndex(u64 ps_hash) noexcept {
    switch (ps_hash) {
    // DPointLightShadowed1..4: [binding=21] user_sgpr[12]->load(+1056) -> img_idx=5
    case 0x00000000f40da260ULL:
    case 0x00000000b5b52d63ULL:
    case 0x00000000bb2ac1cbULL:
    case 0x00000000205c82b3ULL:
        return 5u;
    // LegacyDPointLightShadowed1..4: [binding=18] user_sgpr[12]->load(+1056) -> img_idx=2
    case 0x00000000e96447c3ULL:
    case 0x00000000a22c7f71ULL:
    case 0x000000006b42fc89ULL:
    case 0x000000000ef50047ULL:
        return 2u;
    // DSpotLightShadowed1..4 + all unshadowed DPointLight/LegacyDPointLight/DSpotLight:
    // [binding=20] -> img_idx=4
    default:
        return 4u;
    }
}

} // namespace

bool Rasterizer::PrepareClusteredSsaoForIblDraw() {
    if (clustered_ssao_prepared_this_frame_) {
        return false;
    }
    clustered_ssao_prepared_this_frame_ = true;
    clustered_ssao_view_ = VK_NULL_HANDLE;
    clustered_ssao_layout_ = vk::ImageLayout::eShaderReadOnlyOptimal;
    clustered_ssao_fmt_ = vk::Format::eUndefined;
    clustered_ssao_w_ = 0u;
    clustered_ssao_h_ = 0u;

    if (!clustered_ssao_captured_this_frame_ || !clustered_ssao_target_id_) {
        return false; // SSAO = Off -> ExecuteShade binds its 1x1 white R8Unorm fallback.
    }
    auto* ssao_img =
        texture_cache.TryGetImage(clustered_ssao_target_id_, clustered_ssao_target_uid_);
    if (!ssao_img || !ssao_img->backing) {
        return false;
    }

    VideoCore::ImageViewInfo vinfo{};
    vinfo.type = Gcn::ImageType::Color2D;
    vinfo.format = ssao_img->info.pixel_format;
    vinfo.range = clustered_ssao_target_range_;
    vinfo.is_storage = false;
    // Reuse the component mapping of any existing sampled view on `ssao_img` (created by
    // Bloodborne's local-light T# slot 33) so both Vulkan image AND VkImageView match 1:1.
    for (const auto vid : ssao_img->backing->image_view_ids) {
        const auto& iv = texture_cache.GetImageView(vid);
        if (!iv.info.is_storage && iv.info.type == Gcn::ImageType::Color2D &&
            iv.info.format == vinfo.format && iv.info.range == vinfo.range) {
            vinfo.mapping = iv.info.mapping;
            break;
        }
    }

    const bool was_rendering = scheduler.IsRendering();
    if (scene_targets && scene_targets->Reduced()) {
        if (const auto proxy = scene_targets->SampleProxy(*ssao_img, vinfo)) {
            const auto psz = scene_targets->ProxySize(*ssao_img, vinfo.range.base.level);
            clustered_ssao_view_ = proxy->view;
            clustered_ssao_layout_ = proxy->layout;
            clustered_ssao_fmt_ = ssao_img->info.pixel_format;
            clustered_ssao_w_ = psz.width;
            clustered_ssao_h_ = psz.height;
            return was_rendering && !scheduler.IsRendering();
        }
    }

    const vk::ImageView sv = *ssao_img->FindView(vinfo).image_view;
    if (!sv) {
        return false;
    }
    bool broke_pass = false;
    if (ssao_img->backing->state.layout != vk::ImageLayout::eShaderReadOnlyOptimal) {
        if (scheduler.IsRendering()) {
            scheduler.EndRendering();
            broke_pass = true;
        }
        runtime.Transit(ssao_img, vk::ImageLayout::eShaderReadOnlyOptimal,
                        vk::PipelineStageFlagBits2::eFragmentShader,
                        vk::AccessFlagBits2::eShaderRead, vinfo.range);
        runtime.FlushBarriers();
    }
    clustered_ssao_view_ = sv;
    clustered_ssao_layout_ = ssao_img->backing->state.layout;
    clustered_ssao_fmt_ = ssao_img->info.pixel_format;
    clustered_ssao_w_ = ssao_img->info.size.width;
    clustered_ssao_h_ = ssao_img->info.size.height;
    return broke_pass;
}

bool Rasterizer::TryExecuteClusteredLightCullForCurrentDraw(const GraphicsPipeline* pipeline) {
    if (!clustered_light_pass_enabled_ || !clustered_light_pass || !pipeline ||
        BbUnifiedBisect::IsAllEverythingActive(BbSettings::Get())) {
        return false;
    }
    const auto& stages = pipeline->GetStages();
    const auto* vs = stages[u32(Shader::SwStage::Vertex)];
    if (!vs || vs->pgm_hash != 0x000000008747a367ULL) {
        return false;
    }
    const auto& gkey = pipeline->GetGraphicsKey();
    if (gkey.mrt_mask != 0x3u || gkey.num_color_attachments != 2u) {
        return false;
    }
    const auto cb0_fmt = gkey.color_buffers[0].data_format;
    if (cb0_fmt != Gcn::DataFormat::Format10_11_11 &&
        cb0_fmt != Gcn::DataFormat::Format16_16_16_16) {
        return false;
    }

    const auto& regs = Regs();
    const auto cb0_ext = CbExtent(0u);
    const u32 w = cb0_ext.width ? cb0_ext.width : static_cast<u32>(regs.screen_scissor.bottom_right_x);
    const u32 h = cb0_ext.height ? cb0_ext.height : static_cast<u32>(regs.screen_scissor.bottom_right_y);
    if (w < 640u || h < 360u) {
        return false;
    }
    const auto base_sz = scene_targets ? scene_targets->BaseSize() : SceneResolution::Size{};
    if (base_sz.width > 0u && base_sz.height > 0u &&
        !SceneTargets::MatchesGnmSceneDim(w, h, base_sz.width, base_sz.height)) {
        return false; // Never trigger on half-res planar water reflection LightAcc passes.
    }

    const auto* ps = stages[u32(Shader::SwStage::Fragment)];
    const u64 ps_hash = ps ? ps->pgm_hash : 0ULL;
    const auto cat = ClassifyLegacyLightAccPsHash(ps_hash);
    const bool will_skip = clustered_light_pass->ShadedUnshadowedThisFrame() &&
                           (cat == LegacyLightAccCategory::UnshadowedPoint ||
                            cat == LegacyLightAccCategory::UnshadowedSpot);
    if (!will_skip) {
        clustered_light_pass->NoteLegacyLightAccDraw(ps_hash);
    }

    bool did_work = false;
    if (!clustered_light_pass->DispatchedThisFrame()) {
        if (clustered_light_pass->ExecuteCull(w, h)) {
            did_work = true;
        }
    }
    // Prepare & transition true `g_SSAOTexture` (`slot=33`) cleanly outside any open RenderPass
    // right before `ps_3fe9e964` (`GXLightDeferredAO`) opens its 2-MRT HDR pass.
    if (ps_hash == 0x000000003fe9e964ULL || did_work) {
        if (PrepareClusteredSsaoForIblDraw()) {
            did_work = true;
        }
    }
    if (!did_work) {
        return false;
    }

    begin_memo.valid = false;
    prepared_pass.valid = false;
    native_stage_a_pass.valid = false;
    InvalidateBoundGraphicsState();
    scheduler.BumpDescriptorStateEpoch();
    scheduler.GetDynamicState().Invalidate();
    if (native_consumer) {
        native_consumer->InvalidatePassKeepDyn();
    }
    return true;
}

void Rasterizer::TryExecuteClusteredLightShadeAfterIbl(const vk::ImageView ps_imgs[8],
                                                       const vk::ImageLayout ps_img_layouts[8],
                                                       const RenderState& active_state) {
    if (!clustered_light_pass_enabled_ || !clustered_light_pass ||
        BbUnifiedBisect::IsAllEverythingActive(BbSettings::Get()) ||
        active_state.num_color_attachments < 2u || !cb_descs[0].first || !cb_descs[1].first ||
        buffer_infos.empty()) {
        return;
    }
    const auto& cb0_img = texture_cache.GetImage(cb_descs[0].first);
    const auto& cb1_img = texture_cache.GetImage(cb_descs[1].first);
    if (!cb0_img.backing || !cb1_img.backing) {
        return;
    }

    const vk::Format raw_rt0_fmt = static_cast<vk::Format>(
        SelectAttachmentViewFormatRaw(static_cast<u32>(cb_descs[0].second.view_info.format),
                                      static_cast<u32>(cb0_img.info.pixel_format)));
    const vk::Format raw_rt1_fmt = static_cast<vk::Format>(
        SelectAttachmentViewFormatRaw(static_cast<u32>(cb_descs[1].second.view_info.format),
                                      static_cast<u32>(cb1_img.info.pixel_format)));
    const vk::Format rt0_fmt = instance.GetSupportedFormat(raw_rt0_fmt, cb0_img.format_features);
    const vk::Format rt1_fmt = instance.GetSupportedFormat(raw_rt1_fmt, cb1_img.format_features);

    vk::Format depth_fmt = vk::Format::eUndefined;
    vk::Format stencil_fmt = vk::Format::eUndefined;
    if (active_state.depth_stencil_attachment.image_view && db_desc.first) {
        const auto& db_img = texture_cache.GetImage(db_desc.first);
        if (db_img.backing) {
            const vk::Format dfmt =
                instance.GetSupportedFormat(db_img.info.pixel_format, db_img.format_features);
            if (active_state.depth_stencil_attachment.has_depth) {
                depth_fmt = dfmt;
            }
            if (active_state.depth_stencil_attachment.has_stencil) {
                stencil_fmt = dfmt;
            }
        }
    }

    const auto& dyn = scheduler.GetDynamicState();
    const auto& vps = dyn.CurrentViewports();
    const auto& scs = dyn.CurrentScissors();
    const bool y_flip = !vps.empty() && (vps[0].height < 0.0f);

    // ps_3fe9e964 (GXLightDeferredAO) binds: [0]=mat(gloss/trans), [1]=depth, [2]=normal,
    // [3]=spec, buffer_infos[0]=ssbo_1 (cbSceneParam: InvProj + View 3x3).
    // NOTE: ps_imgs[4] is `g_ShadowTexture` (`slot=32`, CSM shadow in `.x`), NOT `g_SSAOTexture`!
    // We bind `clustered_ssao_view_` (`g_SSAOTexture`, `slot=33`, captured from half-res
    // `ps_cbbca5dc`/`83da8467` in `AO=Default` or full-res `ps_c45c51cb`/`NativeAo`), or null ->
    // 1x1 white R8Unorm fallback when SSAO is Off.
    ClusteredLightShadeInputs in{};
    in.depth_view = ps_imgs[1];
    in.depth_layout = ps_img_layouts[1];
    in.normal_view = ps_imgs[2];
    in.normal_layout = ps_img_layouts[2];
    in.mat_view = ps_imgs[0];
    in.mat_layout = ps_img_layouts[0];
    in.spec_view = ps_imgs[3];
    in.spec_layout = ps_img_layouts[3];
    in.ao_view = clustered_ssao_view_;
    in.ao_layout = clustered_ssao_layout_;
    in.ao_img_index = clustered_ssao_view_ ? clustered_ssao_target_id_.index : 0u;
    in.ao_format = clustered_ssao_fmt_;
    in.ao_width = clustered_ssao_w_;
    in.ao_height = clustered_ssao_h_;
    in.ao_from_slot33 = bool(clustered_ssao_view_);
    if (rt_shadows && rt_shadows->LocalReadyThisFrame() &&
        BbSettings::EffectiveRtShadowsMode() > 0) {
        in.rt_local_diff_view = rt_shadows->LocalVisView();
        in.rt_local_spec_view = vk::ImageView{};
        in.use_rt_local_shadows = true;
        in.rt_local_split_right = (BbSettings::EffectiveRtShadowsDebugMode() == 2);
    }
    in.ssbo1_info = buffer_infos[0];
    in.d0_dword_offset = static_cast<u32>(push_data.buf_offsets[0]) >> 2u;
    in.rt0_format = rt0_fmt;
    in.rt1_format = rt1_fmt;
    in.depth_format = depth_fmt;
    in.stencil_format = stencil_fmt;
    if (!vps.empty()) {
        in.viewport = vps[0];
    }
    if (!scs.empty()) {
        in.scissor = scs[0];
    }
    if (rt_restir_di && rt_restir_di->IsHardwareSupported() &&
        BbSettings::EffectiveRtRestirDiMode() >= 2 &&
        BbSettings::EffectiveRtRestirDiDebugMode() == 1 && in.scissor.extent.width >= 4u) {
        // PT-2C Split comparison (Left = Vanilla Clustered Lights | Right = Full ReSTIR DI).
        in.scissor.extent.width = in.scissor.extent.width / 2u;
    }
    in.viewport_y_flip = y_flip;
    in.target_w = active_state.width;
    in.target_h = active_state.height;
    const auto cl_jit = (upscaler && upscaler->Enabled()) ? upscaler->Jitter()
                                                          : std::array<float, 2>{0.0f, 0.0f};
    const auto cl_sz = (scene_targets && scene_targets->Reduced())
                           ? scene_targets->Size()
                           : SceneResolution::Size{active_state.width, active_state.height};
    in.jitter_ndc_x = (cl_sz.width > 0u) ? (-2.0f * cl_jit[0] / float(cl_sz.width)) : 0.0f;
    in.jitter_ndc_y = (cl_sz.height > 0u) ? (+2.0f * cl_jit[1] / float(cl_sz.height)) : 0.0f;

    if (clustered_light_pass->ExecuteShade(in)) {
        // Stayed inside ps_3fe9e964's open 2-MRT RenderPass, but bound a native graphics pipeline
        // without VK_DYNAMIC_STATE_VERTEX_INPUT_EXT and pushed Set 0 descriptors: invalidate bound
        // graphics pipeline, descriptor epoch, and dynamic state so the next draw rebinds cleanly.
        InvalidateBoundGraphicsState();
        scheduler.BumpDescriptorStateEpoch();
        scheduler.GetDynamicState().Invalidate();
        if (native_consumer) {
            native_consumer->InvalidatePassKeepDyn();
        }
    }
}

bool Rasterizer::ShouldSkipClusteredLegacyLightAccDraw(const GraphicsPipeline* pipeline,
                                                       const RenderState* state) noexcept {
    if (!clustered_light_pass_enabled_ || !clustered_light_pass || !pipeline) [[likely]] {
        return false;
    }
    if (BbUnifiedBisect::IsAllEverythingActive(BbSettings::Get())) [[unlikely]] {
        return false;
    }
    const auto& stages = pipeline->GetStages();
    const auto* vs = stages[u32(Shader::SwStage::Vertex)];
    if (!vs || vs->pgm_hash != 0x000000008747a367ULL) [[likely]] {
        return false;
    }
    const auto& gkey = pipeline->GetGraphicsKey();
    if (gkey.mrt_mask != 0x3u || gkey.num_color_attachments != 2u) {
        return false;
    }
    const auto cb0_fmt = gkey.color_buffers[0].data_format;
    if (cb0_fmt != Gcn::DataFormat::Format10_11_11 &&
        cb0_fmt != Gcn::DataFormat::Format16_16_16_16) {
        return false;
    }

    // Never skip half-res planar water reflection LightAcc draws.
    if (cb_descs[0].first) {
        const auto& cb0_img = texture_cache.GetImage(cb_descs[0].first);
        const auto base_sz = scene_targets ? scene_targets->BaseSize() : SceneResolution::Size{};
        if (base_sz.width > 0u && base_sz.height > 0u &&
            !SceneTargets::MatchesGnmSceneDim(cb0_img.info.size.width, cb0_img.info.size.height,
                                             base_sz.width, base_sz.height)) {
            return false;
        }
    } else if (state && (state->width < 640u || state->height < 360u)) {
        return false;
    }

    const auto* ps = stages[u32(Shader::SwStage::Fragment)];
    const u64 ps_hash = ps ? ps->pgm_hash : 0ULL;
    const auto cat = ClassifyLegacyLightAccPsHash(ps_hash);

    if (cat == LegacyLightAccCategory::ShadowedPoint ||
        cat == LegacyLightAccCategory::ShadowedSpot) {
        // Stage PT-2C `Full Direct + Emissive` ReSTIR DI shades ALL BTL lights (unshadowed +
        // shadowed) with unified ray-traced soft shadows; skip legacy shadowed LightAcc draws to
        // prevent double-lighting.
        if (rt_restir_di && rt_restir_di->IsHardwareSupported() &&
            BbSettings::EffectiveRtRestirDiMode() >= 2 &&
            BbSettings::EffectiveRtRestirDiDebugMode() != 1) [[unlikely]] {
            clustered_light_pass->NoteSkippedLegacyLightAccDraw(ps_hash);
            return true;
        }
        // One-shot verification that legacy local-light `g_SSAOTexture` (`slot=33`) matches
        // `ClusteredLights:Shade`'s bound AO image & view 1:1.
        const u32 target_img_idx = LegacyLightAccSsaoImageIndex(ps_hash);
        u32 img_idx = 0u;
        for (u32 wi = 0u; wi < set_write_index; ++wi) {
            const auto& w = set_writes[wi];
            if (w.descriptorType == vk::DescriptorType::eSampledImage && w.pImageInfo) {
                if (img_idx == target_img_idx) {
                    const vk::ImageView leg_view = w.pImageInfo->imageView;
                    u32 leg_img_index = 0u;
                    vk::Format leg_fmt = vk::Format::eUndefined;
                    u32 leg_w = 0u;
                    u32 leg_h = 0u;
                    for (const auto bid : bound_images) {
                        if (!bid) {
                            continue;
                        }
                        const auto* img = texture_cache.TryGetImage(bid, 0u);
                        if (!img || !img->backing) {
                            continue;
                        }
                        bool owns = scene_targets && scene_targets->OwnsView(img->image_uid, leg_view);
                        bool is_proxy = owns;
                        if (!owns) {
                            for (const auto vid : img->backing->image_view_ids) {
                                if (*texture_cache.GetImageView(vid).image_view == leg_view) {
                                    owns = true;
                                    break;
                                }
                            }
                        }
                        if (owns) {
                            leg_img_index = bid.index;
                            leg_fmt = img->info.pixel_format;
                            if (is_proxy && scene_targets) {
                                const auto psz = scene_targets->ProxySize(*img, 0u);
                                leg_w = psz.width;
                                leg_h = psz.height;
                            } else {
                                leg_w = img->info.size.width;
                                leg_h = img->info.size.height;
                            }
                            break;
                        }
                    }
                    clustered_light_pass->NoteLegacyLocalLightAoViewForAudit(
                        leg_view, leg_img_index, leg_fmt, leg_w, leg_h, ps_hash, target_img_idx);
                    break;
                }
                ++img_idx;
            }
        }
        return false;
    }

    if ((cat == LegacyLightAccCategory::UnshadowedPoint ||
         cat == LegacyLightAccCategory::UnshadowedSpot) &&
        clustered_light_pass->ShadedUnshadowedThisFrame()) {
        clustered_light_pass->NoteSkippedLegacyLightAccDraw(ps_hash);
        return true;
    }
    return false;
}

void Rasterizer::RegisterMemory(VAddr addr, u64 size) {
    page_watch.OnGpuMap(addr, size);
}

void Rasterizer::UnmapMemory(VAddr addr, u64 size) {
    buffer_cache.NotePreuploadMapping(addr, size, false);
    buffer_cache.UnmapInPlace(addr, size);
    buffer_cache.DropTwins(addr, size);
    DrainDrawPipe();
    if (HasPendingHleCopies()) {
        FlushPendingHleCopies(*this);
    }
    if (shadow_mdi_csm_atlas_id_) {
        if (!texture_cache.IsImageLive(shadow_mdi_csm_atlas_id_, shadow_mdi_csm_atlas_uid_)) {
            shadow_mdi_csm_atlas_id_ = {};
            shadow_mdi_csm_atlas_uid_ = 0u;
        } else {
            const auto& csm_img = texture_cache.GetImage(shadow_mdi_csm_atlas_id_);
            if (csm_img.info.guest_address < addr + size &&
                csm_img.info.guest_address + csm_img.info.guest_size > addr) {
                shadow_mdi_csm_atlas_id_ = {};
                shadow_mdi_csm_atlas_uid_ = 0u;
            }
        }
    }
    skin_shadow_last_color_.valid = false;
    skin_shadow_last_depth_.valid = false;
    buffer_cache.InvalidateMemory(addr, size);
    texture_cache.UnmapMemory(addr, size);
    std::scoped_lock lock{mapped_ranges_mutex};
    mapped_ranges -= decltype(mapped_ranges)::interval_type::right_open(addr, addr + size);
}

} // namespace Vulkan

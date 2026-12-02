// SPDX-License-Identifier: GPL-2.0-or-later
// The game's buffer copy compute shader done as buffer copies: its control buffer lists
// (destination, source, count) records of one stride; copies close together are grouped so
// that each group needs one source and one destination buffer, and each group is one dispatch
// of buffer_multi_copy.comp (or vkCmdCopyBuffer for a few copies).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "bbgpu/shaders/buffer_multi_copy_comp.h"
#include "bbport_toggles.h"
#include "game_profile.h"
#include "render/runtime.h"
#include "render/scheduler.h"
#include "render/shader_hle.h"
#include "render/vk_gpu_profiler.h"
#include "shader/info.h"
#include "render/rasterizer.h"
#include "vulkan/instance.h"
#include "vulkan/shader_module.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

extern std::unique_ptr<BbCp::CommandProcessor> liverpool;
extern "C" int runtime_memory_is_mapped(std::uintptr_t address, std::uint64_t size);

namespace Vulkan {

bool DecodeCopyShaderRecord(const CopyShaderControlRecord& rec, u64 stride, u64 src_buf_size,
                            u64 dst_buf_size, DecodedCopyShaderRecord& out) noexcept {
    if (stride == 0 || rec.end == 0xFFFFFFFFu) {
        return false;
    }
    const u64 count = u64{rec.end} + 1ull;
    if (count > (~0ull) / stride || u64{rec.src_idx} > (~0ull) / stride ||
        u64{rec.dst_idx} > (~0ull) / stride) {
        return false;
    }
    const u64 byte_size = count * stride;
    const u64 src_offset = u64{rec.src_idx} * stride;
    const u64 dst_offset = u64{rec.dst_idx} * stride;
    if (byte_size == 0 || src_offset > src_buf_size || byte_size > src_buf_size - src_offset ||
        dst_offset > dst_buf_size || byte_size > dst_buf_size - dst_offset) {
        return false;
    }
    out = DecodedCopyShaderRecord{
        .src_offset = src_offset,
        .dst_offset = dst_offset,
        .byte_size = byte_size,
    };
    return true;
}

static bool IsGuestRangeMappedSafe(u64 base, u64 offset, u64 size) noexcept {
    if (base == 0 || size == 0 || offset > (~0ull) - base) {
        return false;
    }
    const u64 addr = base + offset;
    if (size > (~0ull) - addr) {
        return false;
    }
    return runtime_memory_is_mapped(static_cast<std::uintptr_t>(addr), size) != 0;
}

// The copy shader runs ~57 times per frame with ~1024 small ranges each. As one
// vkCmdCopyBuffer with that many regions it cost ~37 ns of GPU time per range (~2.1 ms per
// frame) plus the recording; buffer_multi_copy.comp copies all ranges in one dispatch.
//
// bbport 2026-10-22: `ranges` are the buffer ranges of the groups the copies came from (64 KiB
// windows, ExecuteCopyShaderHLE). Barriers are decided and accesses tracked per range, not over
// the bounding span: one dispatch for all groups of a buffer pair must not make every binding
// that lies between the groups (tens of MiB) wait for it.
struct CopyRange {
    u64 src_offset, src_size, dst_offset, dst_size;
};
static bool MultiCopy(Rasterizer& rasterizer, const VideoCore::Buffer* src,
                      const VideoCore::Buffer* dst, std::span<const vk::BufferCopy> copies,
                      std::span<const CopyRange> ranges) {
    if (copies.size() < 2 || BbToggle::Disabled(BbToggle::MultiCopyShader)) {
        return false;
    }
    u64 src_min = ~0ull, src_max = 0, dst_min = ~0ull, dst_max = 0;
    for (const auto& copy : copies) {
        if ((copy.srcOffset | copy.dstOffset | copy.size) & 3) {
            return false; // dword copies only
        }
        src_min = std::min(src_min, copy.srcOffset);
        src_max = std::max(src_max, copy.srcOffset + copy.size);
        dst_min = std::min(dst_min, copy.dstOffset);
        dst_max = std::max(dst_max, copy.dstOffset + copy.size);
    }
    auto& runtime = rasterizer.GetRuntime();
    auto& scheduler = runtime.GetScheduler();
    const auto& instance = runtime.GetInstance();
    const u64 align = instance.StorageMinAlignment();
    src_min = Common::AlignDown(src_min, align);
    dst_min = Common::AlignDown(dst_min, align);
    // The bound spans must fit a storage buffer descriptor and the shader's dword offsets.
    const u64 max_span = std::min<u64>(instance.MaxStorageBufferRange(), u64{1} << 32);
    if (src_max - src_min > max_span || dst_max - dst_min > max_span) {
        return false;
    }

    struct Pipeline {
        vk::UniqueDescriptorSetLayout set_layout;
        vk::UniquePipelineLayout layout;
        vk::UniquePipeline pipeline;
    };
    static Pipeline pipe = [&] {
        const auto device = instance.GetDevice();
        Pipeline p;
        std::array<vk::DescriptorSetLayoutBinding, 3> bindings{};
        for (u32 i = 0; i < 3; ++i) {
            bindings[i] = {.binding = i,
                           .descriptorType = vk::DescriptorType::eStorageBuffer,
                           .descriptorCount = 1,
                           .stageFlags = vk::ShaderStageFlagBits::eCompute};
        }
        p.set_layout = Check(device.createDescriptorSetLayoutUnique({
            .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        }));
        const vk::PushConstantRange range{.stageFlags = vk::ShaderStageFlagBits::eCompute,
                                          .offset = 0,
                                          .size = sizeof(u32)};
        p.layout = Check(device.createPipelineLayoutUnique({
            .setLayoutCount = 1,
            .pSetLayouts = &*p.set_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &range,
        }));
        const auto module = CompileSPV(BUFFER_MULTI_COPY_COMP, device);
        p.pipeline = Check(device.createComputePipelineUnique(
            {}, vk::ComputePipelineCreateInfo{
                    .stage = {.stage = vk::ShaderStageFlagBits::eCompute,
                              .module = module,
                              .pName = "main"},
                    .layout = *p.layout,
                }));
        device.destroyShaderModule(module);
        return p;
    }();

    // The region table goes into the stream buffer (host writes, visible at submission).
    thread_local std::vector<u32> regions;
    regions.resize(copies.size() * 4);
    for (size_t i = 0; i < copies.size(); ++i) {
        regions[i * 4 + 0] = static_cast<u32>((copies[i].srcOffset - src_min) / 4);
        regions[i * 4 + 1] = static_cast<u32>((copies[i].dstOffset - dst_min) / 4);
        regions[i * 4 + 2] = static_cast<u32>(copies[i].size / 4);
        regions[i * 4 + 3] = 0;
    }
    auto& stream = rasterizer.GetBufferCache().GetStreamBuffer();
    const u64 table_size = regions.size() * sizeof(u32);
    const u64 table_offset = stream.Copy(regions.data(), table_size, align);

    scheduler.EndRendering();
    GpuProfiler::HudMarkPass(&scheduler, BbStats::GpuSub_Comp_CopiesAndHle);
    if (auto* profiler = GpuProfiler::Get()) {
        profiler->Mark(0xC0B1ull, [] { return std::string{"copy shader HLE: barrier + dispatch"}; });
    }
    const u64 src_size = src_max - src_min, dst_size = dst_max - dst_min;
    const bool needs_flush = std::ranges::any_of(ranges, [&](const CopyRange& r) {
        return runtime.IsBufferAccessed(src, r.src_offset, r.src_size) ||
               runtime.IsBufferAccessed(dst, r.dst_offset, r.dst_size, true);
    });
    if (needs_flush) {
        runtime.FlushBarriers(false);
    }
    const u32 count = static_cast<u32>(copies.size());
    scheduler.BumpPushConstantsEpoch();
    scheduler.RecordCrumb({.name = "HLE copy shader"}, [src = src->Handle(), dst = dst->Handle(), table = stream.Handle(), src_min,
                      src_size, dst_min, dst_size, table_offset, table_size,
                      count](vk::CommandBuffer cmdbuf) {
        const std::array<vk::DescriptorBufferInfo, 3> infos{{
            {src, src_min, src_size},
            {dst, dst_min, dst_size},
            {table, table_offset, table_size},
        }};
        std::array<vk::WriteDescriptorSet, 3> writes{};
        for (u32 i = 0; i < 3; ++i) {
            writes[i] = {.dstBinding = i,
                         .descriptorCount = 1,
                         .descriptorType = vk::DescriptorType::eStorageBuffer,
                         .pBufferInfo = &infos[i]};
        }
        cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *pipe.pipeline);
        cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *pipe.layout, 0, writes);
        cmdbuf.pushConstants(*pipe.layout, vk::ShaderStageFlagBits::eCompute, 0, sizeof(count),
                             &count);
        cmdbuf.dispatch(count, 1, 1);
    });
    for (const auto& r : ranges) {
        runtime.AccessBuffer(src, r.src_offset, r.src_size,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderRead);
        runtime.AccessBuffer(dst, r.dst_offset, r.dst_size,
                             vk::PipelineStageFlagBits2::eComputeShader,
                             vk::AccessFlagBits2::eShaderWrite);
    }
    return true;
}

struct PendingGroup {
    const VideoCore::Buffer* stream_src_buf = nullptr;
    u64 src_va = 0;
    u64 src_size = 0;
    u64 dst_va = 0;
    u64 dst_size = 0;
    u32 copy_start = 0;
    u32 copy_count = 0;
};
static std::vector<PendingGroup> pending_groups;
static std::vector<vk::BufferCopy> pending_copies;
static std::vector<std::pair<u64, u64>> pending_exact_dst_vas;
static std::vector<std::pair<u64, u64>> pending_exact_src_vas;
static std::vector<std::pair<u64, u64>> pending_page_dst_vas;
static std::vector<std::pair<u64, u64>> pending_page_src_vas;

static bool OverlapsAny(const std::vector<std::pair<u64, u64>>& ranges, u64 addr, u64 size) {
    if (ranges.empty() || size == 0) {
        return false;
    }
    const u64 end = addr + size;
    for (const auto& [lo, hi] : ranges) {
        if (addr < hi && end > lo) {
            return true;
        }
    }
    return false;
}

void FlushPendingHleCopies(Rasterizer& rasterizer) {
    if (pending_groups.empty()) {
        return;
    }
    static thread_local std::vector<PendingGroup> groups;
    static thread_local std::vector<vk::BufferCopy> copies_storage;
    groups.swap(pending_groups);
    copies_storage.swap(pending_copies);
    pending_groups.clear();
    pending_copies.clear();
    pending_exact_dst_vas.clear();
    pending_exact_src_vas.clear();
    pending_page_dst_vas.clear();
    pending_page_src_vas.clear();

    auto& runtime = rasterizer.GetRuntime();
    auto& buffer_cache = rasterizer.GetBufferCache();
    auto& direct_buffers = rasterizer.GetDirectBuffers();
    auto& texture_cache = rasterizer.GetTextureCache();
    static const bool n1_native_bufs =
        gx_direct_vk::EnabledNativeVk(gx_direct_vk::kN1_NativeBuffers);
    bool wrote_native_buf = false;

    struct PairBatch {
        const VideoCore::Buffer* src;
        const VideoCore::Buffer* dst;
        std::vector<vk::BufferCopy> copies;
        std::vector<CopyRange> ranges;
    };
    static thread_local std::vector<PairBatch> batches;
    size_t used_batches = 0;

    // Pass 1: Resolve all buffers first so any CPU->VRAM page uploads (Stage::eCopy)
    // happen together before any MultiCopy compute dispatches (Stage::eComputeShader).
    for (const auto& g : groups) {
        const VideoCore::Buffer* src_buf = g.stream_src_buf;
        u64 src_buf_offset = g.src_va;
        const u64 src_range_size = g.src_size;
        if (!src_buf) {
            if (n1_native_bufs) {
                u64 src_sz = g.src_size;
                std::tie(src_buf, src_buf_offset) =
                    direct_buffers.TryResolveReadClamped(g.src_va, src_sz);
                if (!src_buf || src_sz < g.src_size) {
                    src_buf = nullptr;
                }
            }
            if (!src_buf) {
                std::tie(src_buf, src_buf_offset) =
                    buffer_cache.ObtainBuffer(g.src_va, g.src_size, false);
            }
        }
        const VideoCore::Buffer* dst_buf = nullptr;
        u64 dst_buf_offset = 0;
        if (n1_native_bufs && !VideoCore::GuestInPlace() &&
            !VideoCore::BufferCache::LayerActive() &&
            !texture_cache.HasOverlappingImage(g.dst_va, g.dst_size) &&
            !texture_cache.IsMeta(g.dst_va)) {
            std::tie(dst_buf, dst_buf_offset) =
                direct_buffers.TryResolveWrite(g.dst_va, g.dst_size, /*full_overwrite=*/true);
            if (dst_buf) {
                buffer_cache.NoteExternalGpuModified(g.dst_va, g.dst_size);
                wrote_native_buf = true;
            }
        }
        if (!dst_buf) {
            direct_buffers.OnGpuWrite(g.dst_va, g.dst_size);
            std::tie(dst_buf, dst_buf_offset) =
                buffer_cache.ObtainBuffer(g.dst_va, g.dst_size, true);
        }

        auto group_copies = std::span{copies_storage}.subspan(g.copy_start, g.copy_count);
        for (auto& c : group_copies) {
            if (!g.stream_src_buf) {
                c.srcOffset += src_buf_offset;
            }
            c.dstOffset += dst_buf_offset;
        }
        const CopyRange range{src_buf_offset, src_range_size, dst_buf_offset, g.dst_size};

        PairBatch* batch = nullptr;
        for (size_t i = 0; i < used_batches; ++i) {
            if (batches[i].src == src_buf && batches[i].dst == dst_buf) {
                batch = &batches[i];
                break;
            }
        }
        if (!batch) {
            if (used_batches == batches.size()) {
                batches.emplace_back();
            }
            batch = &batches[used_batches++];
            batch->src = src_buf;
            batch->dst = dst_buf;
            batch->copies.clear();
            batch->ranges.clear();
        }
        batch->copies.insert(batch->copies.end(), group_copies.begin(), group_copies.end());
        batch->ranges.push_back(range);
    }

    // Pass 2: Execute coalesced MultiCopy per (src_buf, dst_buf) pair.
    for (size_t i = 0; i < used_batches; ++i) {
        auto& batch = batches[i];
        if (!MultiCopy(rasterizer, batch.src, batch.dst, batch.copies, batch.ranges)) {
            runtime.CopyBuffer(batch.src, batch.dst, batch.copies);
        }
    }
    if (wrote_native_buf) {
        runtime.FlushBarriers();
    }
    groups.clear();
    copies_storage.clear();
}

bool HasPendingHleCopies() {
    return !pending_groups.empty();
}

bool PendingHleCopiesConflict(unsigned long long addr, unsigned long long size, bool is_write) {
    if (size == 0) {
        return false;
    }
    if (OverlapsAny(pending_page_dst_vas, addr, size)) {
        return true;
    }
    if (is_write && OverlapsAny(pending_page_src_vas, addr, size)) {
        return true;
    }
    return false;
}

/// The copy shader's three formatted buffers: control records, source and destination.
static bool ExecuteCopyShaderHLE(const Shader::Info& info, const Gcn::ComputeProgram& cs_program,
                                 Rasterizer& rasterizer) {
    auto& runtime = rasterizer.GetRuntime();
    auto& buffer_cache = rasterizer.GetBufferCache();

    if (info.buffers.size() < 3 || cs_program.dim_x == 0) {
        return true;
    }

    const auto ctl_buf_sharp = info.buffers[0].GetSharp(info);
    const auto src_buf_sharp = info.buffers[1].GetSharp(info);
    const auto dst_buf_sharp = info.buffers[2].GetSharp(info);
    const u64 buf_stride = src_buf_sharp.GetStride();
    const u64 ctl_bytes = u64{cs_program.dim_x} * sizeof(CopyShaderControlRecord);
    if (buf_stride == 0 || buf_stride != dst_buf_sharp.GetStride() ||
        ctl_buf_sharp.GetStride() != sizeof(CopyShaderControlRecord) ||
        ctl_buf_sharp.base_address == 0 || src_buf_sharp.base_address == 0 ||
        dst_buf_sharp.base_address == 0 || ctl_bytes > ctl_buf_sharp.GetSize() ||
        !IsGuestRangeMappedSafe(ctl_buf_sharp.base_address, 0, ctl_bytes)) {
        static std::atomic<u32> bad_dispatch_logs{0};
        const u32 n = bad_dispatch_logs.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n & (n - 1)) == 0) {
            LOG_ERROR(Render_Vulkan,
                      "CopyShaderHLE: skipped malformed dispatch #{} (dim_x={}, ctl={:#x} sz={} stride={}, "
                      "src={:#x} sz={} stride={}, dst={:#x} sz={} stride={})",
                      n, cs_program.dim_x, ctl_buf_sharp.base_address, ctl_buf_sharp.GetSize(),
                      ctl_buf_sharp.GetStride(), src_buf_sharp.base_address, src_buf_sharp.GetSize(),
                      buf_stride, dst_buf_sharp.base_address, dst_buf_sharp.GetSize(),
                      dst_buf_sharp.GetStride());
        }
        return true;
    }
    const auto ctl_buf = reinterpret_cast<const CopyShaderControlRecord*>(ctl_buf_sharp.base_address);

    static std::vector<vk::BufferCopy> copies;
    copies.clear();
    copies.reserve(cs_program.dim_x);
    // BB_COPY_SHADER_TRACE=1 (diagnostics): the copy shader's buffers, every 2 s.
    static const bool trace = std::getenv("BB_COPY_SHADER_TRACE") != nullptr;
    if (trace) {
        static auto last = std::chrono::steady_clock::now();
        static u32 calls = 0;
        ++calls;
        if (std::chrono::steady_clock::now() - last > std::chrono::seconds(2)) {
            last = std::chrono::steady_clock::now();
            u64 bytes = 0, lo = ~0ull, hi = 0;
            for (u32 i = 0; i < cs_program.dim_x; ++i) {
                const u64 cnt = (ctl_buf[i].end == 0xFFFFFFFFu) ? 0ull : (u64{ctl_buf[i].end} + 1ull);
                bytes += cnt * buf_stride;
                lo = std::min<u64>(lo, u64{ctl_buf[i].dst_idx} * buf_stride);
                hi = std::max<u64>(hi, (u64{ctl_buf[i].dst_idx} + cnt) * buf_stride);
            }
            std::printf("Copy shader: %u calls; this one %u ranges %llu bytes; ctl %#llx size %u; "
                        "src %#llx size %u stride %u fmt %u/%u; dst %#llx size %u stride %u fmt "
                        "%u/%u; dst touched %#llx..%#llx; threads %u x %u, user data %u regs\n",
                        calls, cs_program.dim_x, (unsigned long long)bytes,
                        (unsigned long long)ctl_buf_sharp.base_address, u32(ctl_buf_sharp.GetSize()),
                        (unsigned long long)src_buf_sharp.base_address, u32(src_buf_sharp.GetSize()),
                        u32(buf_stride), u32(src_buf_sharp.GetDataFmt()),
                        u32(src_buf_sharp.GetNumberFmt()),
                        (unsigned long long)dst_buf_sharp.base_address, u32(dst_buf_sharp.GetSize()),
                        u32(dst_buf_sharp.GetStride()), u32(dst_buf_sharp.GetDataFmt()),
                        u32(dst_buf_sharp.GetNumberFmt()), (unsigned long long)lo,
                        (unsigned long long)hi, cs_program.num_thread_x.full,
                        cs_program.num_thread_y.full, u32(info.UserData().size()));
            calls = 0;
        }
    }

    const u64 src_buf_size = src_buf_sharp.GetSize();
    const u64 dst_buf_size = dst_buf_sharp.GetSize();
    u32 skipped_records = 0;
    u64 first_bad_src_off = 0;
    u64 first_bad_dst_off = 0;
    u64 first_bad_size = 0;
    for (u32 i = 0; i < cs_program.dim_x; i++) {
        DecodedCopyShaderRecord decoded{};
        if (!DecodeCopyShaderRecord(ctl_buf[i], buf_stride, src_buf_size, dst_buf_size, decoded) ||
            !IsGuestRangeMappedSafe(src_buf_sharp.base_address, decoded.src_offset,
                                    decoded.byte_size) ||
            !IsGuestRangeMappedSafe(dst_buf_sharp.base_address, decoded.dst_offset,
                                    decoded.byte_size)) {
            if (skipped_records == 0) {
                first_bad_src_off = u64{ctl_buf[i].src_idx} * buf_stride;
                first_bad_dst_off = u64{ctl_buf[i].dst_idx} * buf_stride;
                first_bad_size = (u64{ctl_buf[i].end} + 1ull) * buf_stride;
            }
            ++skipped_records;
            continue;
        }
        copies.emplace_back(decoded.src_offset, decoded.dst_offset, decoded.byte_size);
    }
    if (skipped_records > 0) {
        static std::atomic<u32> bad_rec_logs{0};
        const u32 n = bad_rec_logs.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n & (n - 1)) == 0) {
            LOG_ERROR(Render_Vulkan,
                      "CopyShaderHLE: skipped {}/{} out-of-bounds/unmapped records (#{}, "
                      "src={:#x}+{} sz={}, dst={:#x}+{} sz={}, first_len={})",
                      skipped_records, cs_program.dim_x, n, src_buf_sharp.base_address,
                      first_bad_src_off, src_buf_size, dst_buf_sharp.base_address,
                      first_bad_dst_off, dst_buf_size, first_bad_size);
        }
    }
    if (copies.empty()) {
        return true;
    }

    // Grouping distance: 64 KiB max span, 256 B max destination gap so ObtainBuffer(..., true)
    // does not mark untouched 64 KiB gaps between scattered destination writes as GPU-modified
    // or upload CPU pages in those gaps.
    static const vk::DeviceSize MaxDistanceForMerge = [] {
        const char* env = std::getenv("BB_COPY_MERGE_KB");
        return env ? vk::DeviceSize(std::strtoull(env, nullptr, 10)) * 1024 : vk::DeviceSize(64_KB);
    }();
    static const vk::DeviceSize MaxDstGapForMerge = [] {
        const char* env = std::getenv("BB_COPY_DST_GAP");
        return env ? vk::DeviceSize(std::strtoull(env, nullptr, 10)) : vk::DeviceSize(256);
    }();
    static const bool merge_env = [] {
        const char* env = std::getenv("BB_COPY_HLE_MERGE");
        return !(env && env[0] == '0');
    }();
    const bool merge_groups = merge_env && !BbToggle::Experiment(64);
    if (merge_groups) {
        std::stable_sort(copies.begin(), copies.end(),
                         [](const vk::BufferCopy& a, const vk::BufferCopy& b) {
                             return a.dstOffset < b.dstOffset;
                         });
    }
    if (HasPendingHleCopies()) {
        bool flush_prev = false;
        for (const auto& c : copies) {
            const u64 s_va = src_buf_sharp.base_address + c.srcOffset;
            const u64 d_va = dst_buf_sharp.base_address + c.dstOffset;
            if (OverlapsAny(pending_exact_dst_vas, s_va, c.size) ||
                OverlapsAny(pending_exact_dst_vas, d_va, c.size) ||
                OverlapsAny(pending_exact_src_vas, d_va, c.size)) {
                flush_prev = true;
                break;
            }
        }
        if (flush_prev) {
            FlushPendingHleCopies(rasterizer);
        }
    }
    const auto is_stream_src = [&](const vk::BufferCopy& c) {
        return merge_groups && !VideoCore::GuestInPlace() &&
               c.size <= VideoCore::BufferCache::STREAM_THRESHOLD &&
               !buffer_cache.IsRegionGpuModified(src_buf_sharp.base_address + c.srcOffset, c.size);
    };
    u64 total_stream_bytes = 0;
    if (merge_groups) {
        for (const auto& c : copies) {
            if (is_stream_src(c)) {
                total_stream_bytes += Common::AlignUp<u64>(c.size, 4);
            }
        }
    }
    auto& stream = buffer_cache.GetStreamBuffer();
    u8* stream_ptr = nullptr;
    u64 stream_base_offset = 0;
    u64 stream_cursor = 0;
    if (total_stream_bytes > 0) {
        std::tie(stream_ptr, stream_base_offset) =
            stream.Map(total_stream_bytes, runtime.GetInstance().StorageMinAlignment());
    }
    static const bool defer_copies = [] {
        const char* env = std::getenv("BB_COPY_HLE_DEFER");
        return !(env && env[0] == '0');
    }();
    for (u32 batch_start = 0, batch_end = 0; batch_end < copies.size(); batch_start = batch_end) {
        const auto& first = copies[batch_start];
        const bool stream_src = stream_ptr != nullptr && is_stream_src(first);
        auto src_min = first.srcOffset;
        auto src_max = first.srcOffset + first.size;
        auto dst_min = first.dstOffset;
        auto dst_max = first.dstOffset + first.size;
        for (++batch_end; batch_end < copies.size(); batch_end++) {
            const auto& next = copies[batch_end];
            if ((stream_ptr != nullptr && is_stream_src(next)) != stream_src) {
                break;
            }
            const auto& [src_offset, dst_offset, size] = next;
            const auto new_src_min = std::min(src_min, src_offset);
            const auto new_src_max = std::max(src_max, src_offset + size);
            const auto new_dst_min = std::min(dst_min, dst_offset);
            const auto new_dst_max = std::max(dst_max, dst_offset + size);
            if (new_dst_max - new_dst_min > MaxDistanceForMerge ||
                (merge_groups && dst_offset > dst_max + MaxDstGapForMerge) ||
                (!stream_src && new_src_max - new_src_min > MaxDistanceForMerge)) {
                break;
            }
            src_min = new_src_min;
            src_max = new_src_max;
            dst_min = new_dst_min;
            dst_max = new_dst_max;
        }
        const u64 group_src_va = src_buf_sharp.base_address + src_min;
        const u64 group_src_size = src_max - src_min;
        const u64 group_dst_va = dst_buf_sharp.base_address + dst_min;
        const u64 group_dst_size = dst_max - dst_min;
        u64 src_va_or_offset = group_src_va;
        u64 src_range_size = group_src_size;
        const auto group = std::span{copies}.subspan(batch_start, batch_end - batch_start);
        if (stream_src) {
            src_va_or_offset = stream_base_offset + stream_cursor;
            for (auto& copy : group) {
                std::memcpy(stream_ptr + stream_cursor,
                            reinterpret_cast<const void*>(src_buf_sharp.base_address + copy.srcOffset),
                            copy.size);
                copy.srcOffset = stream_base_offset + stream_cursor;
                stream_cursor += Common::AlignUp<u64>(copy.size, 4);
                copy.dstOffset = copy.dstOffset - dst_min;
            }
            src_range_size = (stream_base_offset + stream_cursor) - src_va_or_offset;
        } else {
            for (auto& copy : group) {
                copy.srcOffset = copy.srcOffset - src_min;
                copy.dstOffset = copy.dstOffset - dst_min;
            }
        }
        LOG_TRACE(Render_Vulkan, "HLE buffer copy: src_size = {}, dst_size = {}", src_range_size,
                  group_dst_size);
        const u32 copy_start = static_cast<u32>(pending_copies.size());
        pending_copies.insert(pending_copies.end(), group.begin(), group.end());
        pending_groups.push_back(PendingGroup{
            .stream_src_buf = stream_src ? &stream : nullptr,
            .src_va = src_va_or_offset,
            .src_size = src_range_size,
            .dst_va = group_dst_va,
            .dst_size = group_dst_size,
            .copy_start = copy_start,
            .copy_count = static_cast<u32>(group.size()),
        });
        pending_exact_dst_vas.emplace_back(group_dst_va, group_dst_va + group_dst_size);
        pending_page_dst_vas.emplace_back(Common::AlignDown<u64>(group_dst_va, 4096),
                                          Common::AlignUp<u64>(group_dst_va + group_dst_size, 4096));
        if (!stream_src) {
            pending_exact_src_vas.emplace_back(group_src_va, group_src_va + group_src_size);
            pending_page_src_vas.emplace_back(
                Common::AlignDown<u64>(group_src_va, 4096),
                Common::AlignUp<u64>(group_src_va + group_src_size, 4096));
        }
    }
    if (stream_ptr) {
        stream.Commit();
    }
    if (!defer_copies || !merge_groups) {
        FlushPendingHleCopies(rasterizer);
    }

    return true;
}

bool ExecuteShaderHLE(const Shader::Info& info, const Gcn::Regs& regs,
                      const Gcn::ComputeProgram& cs_program, Rasterizer& rasterizer) {
    // The game's buffer copy shader, from its profile (games/); nothing else is replaced.
    const u64 copy_shader = Game::BufferCopyShader();
    if (copy_shader != 0 && info.pgm_hash == copy_shader) {
        // With the game's memory in place the game's shader runs (translated), reading its
        // copy list when the GPU executes it. BB_COPY_SHADER_NATIVE=0: the list read on the CPU
        // when the dispatch is recorded, copies of our own (before). Experiment bit 2 inverts it
        // while the game runs. The layer's paged stores now write through to guest memory while
        // keeping the current mirrors in sync, so the original shader is the default here too.
        static const bool native_env = [copy_shader] {
            const char* env = std::getenv("BB_COPY_SHADER_NATIVE");
            const bool native = !env || env[0] != '0';
            const bool translated = VideoCore::GuestInPlace() && native != BbToggle::Experiment(2);
            std::printf("GPU: buffer copy shader %llx: %s%s (BB_COPY_SHADER_NATIVE=0: HLE)\n",
                        (unsigned long long)copy_shader,
                        translated ? "original translated shader" : "HLE",
                        translated && VideoCore::BufferCache::LayerPagedActive()
                            ? ", paged writes through to guest memory" : "");
            return native;
        }();
        if (VideoCore::GuestInPlace() && native_env != BbToggle::Experiment(2)) {
            return false;
        }
        // Its destinations stay in the game's memory, as when it runs as itself (see
        // Rasterizer::DispatchRecord): our translator reads what it copies there on the CPU.
        auto& buffer_cache = rasterizer.GetBufferCache();
        buffer_cache.force_writes_in_place = true;
        const bool done = ExecuteCopyShaderHLE(info, cs_program, rasterizer);
        buffer_cache.force_writes_in_place = false;
        return done;
    }
    return false;
}

} // namespace Vulkan

namespace Vulkan {

bool CopyShaderDestinations(
    const Shader::Info& info, u32 groups, u64 gap,
    std::vector<std::pair<unsigned long long, unsigned long long>>& out,
    std::vector<std::pair<unsigned long long, unsigned long long>>* reads_out) {
    const u64 copy_shader = Game::BufferCopyShader();
    if (copy_shader == 0 || info.pgm_hash != copy_shader || info.buffers.size() < 3 || groups == 0) {
        return false;
    }
    const auto ctl_sharp = info.buffers[0].GetSharp(info);
    const auto src_sharp = info.buffers[1].GetSharp(info);
    const auto dst_sharp = info.buffers[2].GetSharp(info);
    const u64 stride = dst_sharp.GetStride();
    const u64 ctl_bytes = u64{groups} * sizeof(CopyShaderControlRecord);
    if (ctl_sharp.GetStride() != sizeof(CopyShaderControlRecord) || stride == 0 ||
        ctl_sharp.base_address == 0 || dst_sharp.base_address == 0 ||
        ctl_bytes > ctl_sharp.GetSize() ||
        !IsGuestRangeMappedSafe(ctl_sharp.base_address, 0, ctl_bytes)) {
        return false;
    }
    const auto* ctl = reinterpret_cast<const CopyShaderControlRecord*>(ctl_sharp.base_address);
    const auto merge_ranges =
        [&](std::vector<std::pair<unsigned long long, unsigned long long>>& vec, size_t first) {
            if (vec.size() <= first) {
                return;
            }
            std::sort(vec.begin() + first, vec.end());
            size_t merged = first;
            for (size_t i = first + 1; i < vec.size(); ++i) {
                if (vec[i].first <= vec[merged].second + gap) {
                    vec[merged].second = std::max(vec[merged].second, vec[i].second);
                } else {
                    vec[++merged] = vec[i];
                }
            }
            vec.resize(merged + 1);
            for (size_t i = first; i < vec.size(); ++i) {
                vec[i].second -= vec[i].first;
            }
        };
    const size_t first_out = out.size();
    const size_t first_reads = reads_out ? reads_out->size() : 0;
    const u64 src_stride = src_sharp.GetStride();
    const u64 src_size = src_sharp.GetSize();
    const u64 dst_size = dst_sharp.GetSize();
    const bool track_reads = reads_out && src_stride != 0 && src_sharp.base_address != 0;
    for (u32 i = 0; i < groups; ++i) {
        DecodedCopyShaderRecord decoded{};
        const u64 check_src_size = (track_reads && src_stride == stride) ? src_size : ~0ull;
        if (!DecodeCopyShaderRecord(ctl[i], stride, check_src_size, dst_size, decoded)) {
            continue;
        }
        const u64 begin = dst_sharp.base_address + decoded.dst_offset;
        out.emplace_back(begin, begin + decoded.byte_size);
        if (track_reads) {
            const u64 r_off = u64{ctl[i].src_idx} * src_stride;
            const u64 r_len = (u64{ctl[i].end} + 1ull) * src_stride;
            if (r_off <= src_size && r_len <= src_size - r_off) {
                const u64 r_begin = src_sharp.base_address + r_off;
                reads_out->emplace_back(r_begin, r_begin + r_len);
            }
        }
    }
    merge_ranges(out, first_out);
    if (track_reads) {
        merge_ranges(*reads_out, first_reads);
    }
    return true;
}

} // namespace Vulkan

namespace Vulkan {

bool CopyDestinationsPrecise() {
    static const bool on = [] {
        const char* env = std::getenv("BB_COPY_DEST_PRECISE");
        return !(env && env[0] == '0');
    }();
    return on;
}

unsigned long long CopyDestinationGap() {
    static const unsigned long long gap = [] {
        const char* env = std::getenv("BB_COPY_DEST_GAP");
        return env ? std::strtoull(env, nullptr, 0) : 256ull;
    }();
    return gap;
}

} // namespace Vulkan

// SPDX-License-Identifier: GPL-2.0-or-later
// Stage 9 (Target A): Stage-A Memoization for Local VSM Point/Spot Shadow Maps (`R16G16Sfloat`
// `32x32..512x512` cubemap faces & 2D spot maps) and their `Sample13Weight` 13-tap Gaussian blurs.

#include "render/vk_vsm_shadow_memo.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "buffers/direct_buffers.h"
#include "cp/cp_tasks.h"
#include "render/direct_targets.h"
#include "render/raster_internal.h"
#include "render/vk_light_tile_batch.h"
#include "bbport_settings.h"
#include "textures/direct_textures.h"
#include "../../dantelion_gx/include/gx_direct_vulkan.h"

extern "C" bool BbLookupMappedEnd(u64 address, uintptr_t& out_end);

namespace Vulkan {

namespace {

constexpr u64 kSample13BlurVsHash = 0x000000000b0acf50ULL;
constexpr u64 kSample13BlurPsHash = 0x000000000f61fd27ULL;

// 16 GiB GPU address space `[0x1000000000, 0x1400000000)` partitioned into 262,144 exact 64-KiB
// granules (`1.0 MiB` static BSS, 0% hash collisions, lock-free O(1) write epoch tracking).
constexpr VAddr kGpuSpaceBase = 0x1000000000ULL;
constexpr VAddr kGpuSpaceEnd = 0x1400000000ULL;
constexpr u64 kPage64kShift = 16u;
constexpr size_t kNumPage64kSlots =
    static_cast<size_t>((kGpuSpaceEnd - kGpuSpaceBase) >> kPage64kShift); // 262,144

std::array<std::atomic<u32>, kNumPage64kSlots> g_page64k_write_epoch{};
std::atomic<u32> g_fallback_write_epoch{1u};
// Fine 256-byte hashed write-epoch table (`256 KiB` static BSS) + 64-KiB bulk-write epoch (ONLY
// bumped for writes > 16 KiB): eliminates false sharing between settled static 96-byte native CBs
// (`cbWorldMatrix` / `cbMaterial`) and neighboring dynamic writes on the same 64 KiB heap page!
constexpr u64 kFine256Shift = 8u;
constexpr size_t kNumFine256Slots = 65536u;
constexpr u64 kFine256MaxSpanBytes = 16384u;
std::array<std::atomic<u32>, kNumFine256Slots> g_fine256_write_epoch{};
std::array<std::atomic<u32>, kNumPage64kSlots> g_page64k_bulk_write_epoch{};
std::atomic<u32> g_fallback_bulk_write_epoch{1u};
std::array<std::atomic<u32>, kNumPage64kSlots> g_page64k_retire_epoch{};
std::atomic<u32> g_fallback_retire_epoch{1u};
std::atomic<u64> g_retire_global_gen{1ULL};

inline size_t Fine256Bucket(u64 line256) noexcept {
    line256 ^= line256 >> 33;
    line256 *= 0xff51afd7ed558ccdULL;
    line256 ^= line256 >> 33;
    return static_cast<size_t>(line256 & (kNumFine256Slots - 1u));
}

// Atomic tracked VA bounds mirrored from Stage A so `NoteRetiredTextureRangeGlobal` fast-rejects
// the 99.999% of transient frees outside the VSM shadow pool before touching `g_retire_ring`.
std::atomic<VAddr> g_tracked_va_min{~0ULL};
std::atomic<VAddr> g_tracked_va_max{0ULL};

// Lock-free 1024-slot retired-texture ring drained by Stage A.
constexpr size_t kRetireRingSize = 1024u;
struct RetireSlot {
    std::atomic<u64> seq{0};
    VAddr addr = 0;
    u64 size = 0;
};
std::array<RetireSlot, kRetireRingSize> g_retire_ring{};
std::atomic<u64> g_retire_write_seq{0};

bool MemoLogEnabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_VSM_SHADOW_MEMO_LOG");
        return env && env[0] != '\0' && env[0] != '0';
    }();
    return enabled;
}

constexpr bool IsVsmDim(u32 dim) noexcept {
    return dim == 32u || dim == 64u || dim == 128u || dim == 256u || dim == 512u;
}

void CaptureStageBChunks(const Gcn::Regs& regs, VsmShadowMemo::StageBChunks& out) noexcept {
    static_assert(Gcn::RegDirty::StageBNumChunks == 118u && Gcn::RegDirty::StageBChunkWords == 8u);
    const u32* src = regs.reg_array.data();
    std::memcpy(&out[0u], src + 0xA000u, 114u * 8u * sizeof(u32));
    std::memcpy(&out[114u * 8u], src + 0xC038u, 8u * sizeof(u32));
    std::memcpy(&out[115u * 8u], src + 0xC240u, 3u * 8u * sizeof(u32));
}

void RestoreStageBChunks(Gcn::Regs& regs, const VsmShadowMemo::StageBChunks& in) noexcept {
    static_assert(Gcn::RegDirty::StageBNumChunks == 118u && Gcn::RegDirty::StageBChunkWords == 8u);
    u32* dst = regs.reg_array.data();
    std::memcpy(dst + 0xA000u, &in[0u], 114u * 8u * sizeof(u32));
    std::memcpy(dst + 0xC038u, &in[114u * 8u], 8u * sizeof(u32));
    std::memcpy(dst + 0xC240u, &in[115u * 8u], 3u * 8u * sizeof(u32));
}

void MarkStageBDiffDirty(const VsmShadowMemo::StageBChunks& prev,
                         const VsmShadowMemo::StageBChunks& next,
                         Gcn::RegDirty& dirty) noexcept {
    for (u32 bit = 0; bit < Gcn::RegDirty::StageBNumChunks; ++bit) {
        if (std::memcmp(&prev[bit * Gcn::RegDirty::StageBChunkWords],
                        &next[bit * Gcn::RegDirty::StageBChunkWords],
                        Gcn::RegDirty::StageBChunkWords * sizeof(u32)) != 0) {
            if (bit < 64u) {
                dirty.stage_b_mask[0] |= (1ULL << bit);
            } else {
                dirty.stage_b_mask[1] |= (1ULL << (bit - 64u));
            }
            const u32 word_off = Gcn::RegDirty::StageBChunkWordOffset(bit);
            dirty.blocks.set(word_off / Gcn::RegDirty::BlockWords);
        }
    }
}

inline u64 MixU64(u64 h, u64 v) noexcept {
    v ^= v >> 33;
    v *= 0xff51afd7ed558ccdULL;
    v ^= v >> 33;
    v *= 0xc4ceb9fe1a85ec53ULL;
    v ^= v >> 33;
    h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
    return h;
}

inline u64 HashCbSceneParam(u64 seed, const u8* ptr) noexcept {
    // Verified across all 19 VSM VS shaders & 8 VSM PS shaders via spirv-dis: `cbSceneParam`
    // (`864` B = `216` dwords) is ONLY read at `[0..32)` (near/far/1_over_far) and `[720..864)`
    // (`dwords 183, 187, 191` shadow camera eye + `dwords 200..215` `4x4` `viewProj`). Bytes
    // `[32..720)` hold main-camera / frame-timer data that changes when rotating the player camera.
    u64 h = XXH3_64bits_withSeed(ptr, 32u, seed);
    h = XXH3_64bits_withSeed(ptr + 720u, 144u, h);
    return h;
}

// Verified via spirv-dis across all 19 VSM vertex shaders in Bloodborne:
// - Single-instance shaders read ONLY `dword 20` (`bytes [80..84)`) from `VS_CB[0]` (`N * 208 B`
//   `cbPerInstance`), ignoring the other 204 unused per-frame bytes and bucket size rounding.
constexpr bool IsSingleInstCb0Dword20Vs(u64 vs_hash) noexcept {
    switch (vs_hash) {
    case 0x00000000167daba6ULL:
    case 0x00000000965e549aULL:
    case 0x00000000288c510cULL:
    case 0x00000000817edf5eULL:
    case 0x00000000c63d6009ULL:
    case 0x00000000ae894a3aULL:
    case 0x0000000006c6ab9dULL:
    case 0x000000006938b923ULL:
    case 0x00000000bc49f900ULL:
    case 0x000000005ecabf03ULL:
    case 0x000000000885ab9eULL:
    case 0x00000000ed7d884bULL:
    case 0x00000000bafc6679ULL:
    case 0x000000006d62bf0bULL:
        return true;
    default:
        return false;
    }
}

// Multi-instance VSM vertex shaders read ONLY `dword (gl_InstanceIndex * 52 + 20)` from `VS_CB[0]`
// (`N * 208 B` `cbPerInstance`), indexing into `48 B` (`3x4` world matrix) entries in `VS_CB[1]`.
constexpr bool IsMultiInstCb0Dword20Vs(u64 vs_hash) noexcept {
    return vs_hash == 0x000000002a09ba51ULL || vs_hash == 0x0000000002353db4ULL ||
           vs_hash == 0x00000000030bbb51ULL;
}

// Special cloth/aux VSM vertex shaders: `VS_CB[0]` reads ONLY `dword 32`, `VS_CB[2]` (`N * 208 B`)
// reads ONLY `dword 20`.
constexpr bool IsAuxCb2Dword20Vs(u64 vs_hash) noexcept {
    return vs_hash == 0x00000000b1cb8646ULL || vs_hash == 0x0000000048ecf308ULL;
}

// Alpha-tested VSM pixel shaders read ONLY `dwords 20..21` (`bytes [80..88)`) from `PS_CB[1]`.
constexpr bool IsAlphaTestPsCb1Dword20_21(u64 ps_hash) noexcept {
    return ps_hash == 0x00000000ff841760ULL || ps_hash == 0x000000008e251142ULL ||
           ps_hash == 0x0000000095391146ULL || ps_hash == 0x000000007d803a20ULL;
}

u64 ComputeEmptyFaceDigest(const u32 clear_rgba[4], u32 dim) noexcept {
    u64 h = 0x56534d5f454d5054ULL; // "VSM_EMPT"
    h = MixU64(h, dim);
    h = XXH3_64bits_withSeed(clear_rgba, sizeof(u32) * 4u, h);
    return h;
}

struct ReplayScope {
    bool& flag;
    explicit ReplayScope(bool& f) noexcept : flag{f} { flag = true; }
    ~ReplayScope() noexcept { flag = false; }
};

} // namespace

VsmShadowMemo::VsmShadowMemo() {
    pending_face.bound_ranges.reserve(64);
    pending_meta_tasks.reserve(32);
    for (auto& d : pending_face.draws) {
        d.vsharps.reserve(16);
        for (auto& st : d.stages) {
            st.user_data.reserve(16);
            st.flattened_ud_buf.reserve(48);
        }
    }
}

void VsmShadowMemo::NoteTrackedRange(VAddr base, u64 span) noexcept {
    if (!base || span == 0u) {
        return;
    }
    const VAddr end = (span > (~0ULL - base)) ? ~0ULL : (base + span);
    if (base < tracked_va_min) {
        tracked_va_min = base;
        g_tracked_va_min.store(tracked_va_min, std::memory_order_relaxed);
    }
    if (end > tracked_va_max) {
        tracked_va_max = end;
        g_tracked_va_max.store(tracked_va_max, std::memory_order_release);
    }
}

bool VsmShadowMemo::TryDeferMetaTask(Rasterizer& rasterizer, Rasterizer::OrderedTask task,
                                     const void* data, u32 size) {
    if (replaying || !HasPendingWork()) {
        return false;
    }
    const bool is_deferrable = task == &BbCp::Tasks::DirectVkReleaseLabelsBatchTask ||
                               task == &BbCp::Tasks::DirectVkReleaseU32LabelsBatchTask ||
                               task == &BbCp::Tasks::DirectVkTimestampQueryTask ||
                               task == &BbCp::Tasks::EventWriteEopTask ||
                               task == &Rasterizer::SubmitForSignalsTask;
    if (!is_deferrable) {
        return false;
    }
    if (!data || size > sizeof(DeferredMetaTask::payload) || pending_meta_tasks.size() >= 128u) {
        FlushAll(rasterizer, "meta_overflow");
        return false;
    }
    DeferredMetaTask entry{};
    entry.task = task;
    entry.size = size;
    if (size != 0u) {
        std::memcpy(entry.payload.data(), data, size);
    }
    pending_meta_tasks.push_back(entry);
    return true;
}

void VsmShadowMemo::DrainPendingMetaTasks(Rasterizer& rasterizer) {
    if (pending_meta_tasks.empty()) {
        return;
    }
    // Move out before replaying in strict FIFO order so nested calls see an empty queue.
    std::vector<DeferredMetaTask> local;
    local.swap(pending_meta_tasks);
    ReplayScope scope{replaying};
    for (const auto& entry : local) {
        if (entry.task) {
            rasterizer.RunInOrder(entry.task, entry.payload.data(), entry.size,
                                  BbToggle::PipelinedTasks, false);
        }
    }
}

bool VsmShadowMemo::Enabled() noexcept {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_VSM_SHADOW_MEMO");
        return !env || (env[0] != '\0' && env[0] != '0');
    }();
    return enabled;
}

void VsmShadowMemo::NoteBufferWriteGlobal(VAddr addr, u64 byte_size) noexcept {
    if (!addr || byte_size == 0u) {
        return;
    }
    const VAddr end = (byte_size > (~0ULL - addr)) ? ~0ULL : (addr + byte_size);
    const bool is_fine = (byte_size <= kFine256MaxSpanBytes);
    if (is_fine) {
        const u64 g_lo = addr >> kFine256Shift;
        const u64 g_hi = (end - 1u) >> kFine256Shift;
        for (u64 g = g_lo; g <= g_hi; ++g) {
            g_fine256_write_epoch[Fine256Bucket(g)].fetch_add(1u, std::memory_order_relaxed);
        }
    }
    if (addr < kGpuSpaceEnd && end > kGpuSpaceBase) {
        const VAddr clamped_lo = std::max(addr, kGpuSpaceBase);
        const VAddr clamped_hi = std::min(end, kGpuSpaceEnd);
        if (clamped_hi > clamped_lo) {
            const size_t p_lo = static_cast<size_t>((clamped_lo - kGpuSpaceBase) >> kPage64kShift);
            const size_t p_hi =
                static_cast<size_t>((clamped_hi - 1u - kGpuSpaceBase) >> kPage64kShift);
            // Cap per-call sweep to 4096 pages (256 MiB) so pathological bulk unmaps remain O(1).
            if (p_hi >= p_lo && (p_hi - p_lo) <= 4096u) {
                for (size_t p = p_lo; p <= p_hi; ++p) {
                    g_page64k_write_epoch[p].fetch_add(1u, std::memory_order_relaxed);
                    if (!is_fine) {
                        g_page64k_bulk_write_epoch[p].fetch_add(1u, std::memory_order_relaxed);
                    }
                }
                if (!is_fine && (addr < kGpuSpaceBase || end > kGpuSpaceEnd)) {
                    g_fallback_bulk_write_epoch.fetch_add(1u, std::memory_order_relaxed);
                }
                return;
            }
        }
    }
    g_fallback_write_epoch.fetch_add(1u, std::memory_order_relaxed);
    if (!is_fine) {
        g_fallback_bulk_write_epoch.fetch_add(1u, std::memory_order_relaxed);
    }
}

u64 VsmShadowMemo::QueryPage64kWriteDigest(VAddr addr, u64 byte_size) noexcept {
    if (!addr || byte_size == 0u) {
        return 0ULL;
    }
    const VAddr end = (byte_size > (~0ULL - addr)) ? ~0ULL : (addr + byte_size);
    if (addr >= kGpuSpaceBase && end <= kGpuSpaceEnd && end > addr) {
        const size_t p_lo = static_cast<size_t>((addr - kGpuSpaceBase) >> kPage64kShift);
        const size_t p_hi = static_cast<size_t>((end - 1u - kGpuSpaceBase) >> kPage64kShift);
        if ((p_hi - p_lo) <= 1024u) { // up to 64 MiB single VB/IB
            u64 h = MixU64(0x504736344b5f4550ULL, p_hi - p_lo + 1u);
            for (size_t p = p_lo; p <= p_hi; ++p) {
                const u32 ep = g_page64k_write_epoch[p].load(std::memory_order_relaxed);
                h = MixU64(h, (static_cast<u64>(p) << 32) | ep);
            }
            return h;
        }
    }
    return MixU64(0x46414c4c4241434bULL,
                  g_fallback_write_epoch.load(std::memory_order_relaxed));
}

u64 VsmShadowMemo::QueryMutableWriteDigest(VAddr addr, u64 byte_size) noexcept {
    if (!addr || byte_size == 0u) {
        return 0ULL;
    }
    if (byte_size > kFine256MaxSpanBytes) {
        return QueryPage64kWriteDigest(addr, byte_size);
    }
    const VAddr end = (byte_size > (~0ULL - addr)) ? ~0ULL : (addr + byte_size);
    const u64 g_lo = addr >> kFine256Shift;
    const u64 g_hi = (end - 1u) >> kFine256Shift;
    u64 h = MixU64(0x46494e4532353645ULL, g_hi - g_lo + 1u);
    for (u64 g = g_lo; g <= g_hi; ++g) {
        const u32 ep = g_fine256_write_epoch[Fine256Bucket(g)].load(std::memory_order_relaxed);
        h = MixU64(h, (g << 32) ^ ep);
    }
    if (addr >= kGpuSpaceBase && end <= kGpuSpaceEnd && end > addr) {
        const size_t p_lo = static_cast<size_t>((addr - kGpuSpaceBase) >> kPage64kShift);
        const size_t p_hi = static_cast<size_t>((end - 1u - kGpuSpaceBase) >> kPage64kShift);
        for (size_t p = p_lo; p <= p_hi; ++p) {
            const u32 bep = g_page64k_bulk_write_epoch[p].load(std::memory_order_relaxed);
            h = MixU64(h, (static_cast<u64>(p) << 32) | bep);
        }
    }
    return MixU64(h, g_fallback_bulk_write_epoch.load(std::memory_order_relaxed));
}

void VsmShadowMemo::NoteBufferRetireGlobal(VAddr addr, u64 byte_size) noexcept {
    if (!addr || byte_size == 0u) {
        return;
    }
    g_retire_global_gen.fetch_add(1ULL, std::memory_order_release);
    const VAddr end = (byte_size > (~0ULL - addr)) ? ~0ULL : (addr + byte_size);
    if (addr < kGpuSpaceEnd && end > kGpuSpaceBase) {
        const VAddr clamped_lo = std::max(addr, kGpuSpaceBase);
        const VAddr clamped_hi = std::min(end, kGpuSpaceEnd);
        if (clamped_hi > clamped_lo) {
            const size_t p_lo = static_cast<size_t>((clamped_lo - kGpuSpaceBase) >> kPage64kShift);
            const size_t p_hi =
                static_cast<size_t>((clamped_hi - 1u - kGpuSpaceBase) >> kPage64kShift);
            if (p_hi >= p_lo && (p_hi - p_lo) <= 4096u) {
                for (size_t p = p_lo; p <= p_hi; ++p) {
                    g_page64k_retire_epoch[p].fetch_add(1u, std::memory_order_relaxed);
                }
                return;
            }
        }
    }
    g_fallback_retire_epoch.fetch_add(1u, std::memory_order_relaxed);
}

u64 VsmShadowMemo::QueryPage64kRetireDigest(VAddr addr, u64 byte_size) noexcept {
    if (!addr || byte_size == 0u) {
        return 0ULL;
    }
    const VAddr end = (byte_size > (~0ULL - addr)) ? ~0ULL : (addr + byte_size);
    if (addr >= kGpuSpaceBase && end <= kGpuSpaceEnd && end > addr) {
        const size_t p_lo = static_cast<size_t>((addr - kGpuSpaceBase) >> kPage64kShift);
        const size_t p_hi = static_cast<size_t>((end - 1u - kGpuSpaceBase) >> kPage64kShift);
        if ((p_hi - p_lo) <= 1024u) {
            u64 h = MixU64(0x52455436344b5f45ULL, p_hi - p_lo + 1u);
            for (size_t p = p_lo; p <= p_hi; ++p) {
                const u32 ep = g_page64k_retire_epoch[p].load(std::memory_order_relaxed);
                h = MixU64(h, (static_cast<u64>(p) << 32) | ep);
            }
            return h;
        }
    }
    return MixU64(0x52455446414c4c42ULL,
                  g_fallback_retire_epoch.load(std::memory_order_relaxed));
}

void VsmShadowMemo::LookupNativeImmutAndRetire(VAddr addr, u64 byte_size, bool& out_is_immut,
                                               u64& out_retire_digest) noexcept {
    const u64 cur_immut_gen = VideoCore::DirectBuffers::CpuImmutableGen();
    const u64 cur_retire_gen = g_retire_global_gen.load(std::memory_order_acquire);
    const size_t idx =
        static_cast<size_t>(((addr >> 6) ^ (addr >> 15) ^ (byte_size >> 6)) & (kImmutCacheSize - 1u));
    auto& slot = immut_cache[idx];
    if (slot.addr == addr && slot.size == byte_size && slot.immut_gen == cur_immut_gen &&
        cur_immut_gen != 0u) [[likely]] {
        out_is_immut = slot.is_immut;
        if (slot.is_immut) {
            if (slot.retire_gen == cur_retire_gen && cur_retire_gen != 0u) [[likely]] {
                out_retire_digest = slot.retire_digest;
                return;
            }
            const u64 d = QueryPage64kRetireDigest(addr, byte_size);
            if (g_retire_global_gen.load(std::memory_order_acquire) == cur_retire_gen) {
                slot.retire_digest = d;
                slot.retire_gen = cur_retire_gen;
            }
            out_retire_digest = d;
        }
        return;
    }
    const bool is_immut = VideoCore::DirectBuffers::IsCpuReadableImmutableRange(addr, byte_size);
    const u64 d = is_immut ? QueryPage64kRetireDigest(addr, byte_size) : 0ULL;
    const u64 after_immut_gen = VideoCore::DirectBuffers::CpuImmutableGen();
    const u64 after_retire_gen = g_retire_global_gen.load(std::memory_order_acquire);
    if (after_immut_gen == cur_immut_gen) {
        slot.addr = addr;
        slot.size = byte_size;
        slot.immut_gen = cur_immut_gen;
        slot.is_immut = is_immut;
        if (is_immut && after_retire_gen == cur_retire_gen) {
            slot.retire_digest = d;
            slot.retire_gen = cur_retire_gen;
        } else {
            slot.retire_gen = 0u;
        }
    }
    out_is_immut = is_immut;
    out_retire_digest = d;
}

void VsmShadowMemo::NoteRetiredTextureRangeGlobal(VAddr addr, u64 byte_size) noexcept {
    if (!addr || byte_size == 0u) {
        return;
    }
    // Fast-filter out the 99.999% of transient non-VSM frees before touching `g_retire_ring`,
    // preventing ring overflow / mid-store invalidations of cached shadow faces.
    const VAddr hi = g_tracked_va_max.load(std::memory_order_acquire);
    if (hi == 0u || addr >= hi) {
        return;
    }
    const VAddr end = (byte_size > (~0ULL - addr)) ? ~0ULL : (addr + byte_size);
    const VAddr lo = g_tracked_va_min.load(std::memory_order_relaxed);
    if (end <= lo) {
        return;
    }
    const u64 ticket = g_retire_write_seq.fetch_add(1u, std::memory_order_relaxed) + 1u;
    auto& slot = g_retire_ring[ticket & (kRetireRingSize - 1u)];
    slot.seq.store(0u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    slot.addr = addr;
    slot.size = byte_size;
    slot.seq.store(ticket, std::memory_order_release);
}

void VsmShadowMemo::DrainRetiredRanges() noexcept {
    const u64 head = g_retire_write_seq.load(std::memory_order_acquire);
    if (head == last_seen_retire_seq) {
        return;
    }
    if (head - last_seen_retire_seq > kRetireRingSize) {
        // Ring wrapped before Stage A drained it: conservatively invalidate all cached faces/links.
        ++stat_inv_retire_wrap;
        for (auto& f : faces) {
            f.valid = false;
            f.skip_blur_chain = false;
            f.was_blurred = false;
        }
        for (auto& s : scratch_links) {
            s.valid = false;
        }
        last_seen_retire_seq = head;
        return;
    }
    for (u64 seq = last_seen_retire_seq + 1u; seq <= head; ++seq) {
        const auto& slot = g_retire_ring[seq & (kRetireRingSize - 1u)];
        u64 seen = slot.seq.load(std::memory_order_acquire);
        for (u32 spin = 0; seen != seq && spin < 64u; ++spin) {
            std::atomic_signal_fence(std::memory_order_seq_cst);
            seen = slot.seq.load(std::memory_order_acquire);
        }
        if (seen == seq) {
            InvalidateOverlappingMemory(slot.addr, slot.size);
        } else {
            // Concurrent writer still mid-store: invalidate conservatively so no stale hit occurs.
            ++stat_inv_retire_race;
            for (auto& f : faces) {
                f.valid = false;
                f.skip_blur_chain = false;
            }
            break;
        }
    }
    last_seen_retire_seq = head;
}

void VsmShadowMemo::InvalidateOverlappingMemory(VAddr addr, u64 byte_size) noexcept {
    if (!addr || byte_size == 0u || tracked_va_max == 0u) {
        return;
    }
    const VAddr end = (byte_size > (~0ULL - addr)) ? ~0ULL : (addr + byte_size);
    if (end <= tracked_va_min || addr >= tracked_va_max) {
        return;
    }
    auto overlaps = [&](VAddr base, u64 span) noexcept {
        if (!base || span == 0u) {
            return false;
        }
        const VAddr b_end = (span > (~0ULL - base)) ? ~0ULL : (base + span);
        return addr < b_end && base < end;
    };
    for (auto& f : faces) {
        if (!f.allocated) {
            continue;
        }
        const u64 span = f.slice_bytes ? f.slice_bytes : (u64(f.dim) * u64(f.dim) * 4ULL);
        const u64 base_span = span * u64(f.slice + 1u);
        if (overlaps(f.slice_va, span) || overlaps(f.base_va, base_span)) {
            if (f.valid) {
                ++stat_inv_mem;
            }
            f.valid = false;
            f.last_scene_cb_digest = 0u;
            f.was_blurred = false;
            f.saw_blur_after_face = false;
            f.skip_blur_chain = false;
        }
    }
    for (auto& s : scratch_links) {
        if (!s.valid) {
            continue;
        }
        const u64 span = u64(s.dim) * u64(s.dim) * 4ULL;
        if (overlaps(s.slice_va, span) || overlaps(s.base_va, span * u64(s.slice + 1u))) {
            s.valid = false;
        }
    }
    for (auto& kb : known_vsm_bases) {
        if (kb >= addr && kb < end) {
            kb = 0;
        }
    }
}

void VsmShadowMemo::MarkKnownVsmBase(VAddr base_va) noexcept {
    if (!base_va) {
        return;
    }
    for (VAddr v : known_vsm_bases) {
        if (v == base_va) {
            break;
        }
    }
    bool found = false;
    for (VAddr v : known_vsm_bases) {
        if (v == base_va) {
            found = true;
            break;
        }
    }
    if (!found) {
        known_vsm_bases[known_vsm_cursor & (known_vsm_bases.size() - 1u)] = base_va;
        ++known_vsm_cursor;
        NoteTrackedRange(base_va, 4ULL);
    }
    for (auto& f : faces) {
        if (f.allocated && (f.base_va == base_va || f.slice_va == base_va)) {
            f.is_known_vsm = true;
        }
    }
}

bool VsmShadowMemo::IsKnownVsmBase(VAddr base_va) const noexcept {
    if (!base_va) {
        return false;
    }
    for (VAddr v : known_vsm_bases) {
        if (v == base_va) {
            return true;
        }
    }
    return false;
}

namespace {

bool ParseVsmImageSharp(const u64 raw_words[4], VAddr hint_slice_va, u32 hint_slice_bytes,
                        u32& out_dim, VAddr& out_base_va, u32& out_slice, VAddr& out_slice_va,
                        u32& out_slice_bytes) noexcept {
    Gcn::Image img{};
    std::memcpy(&img, raw_words, sizeof(img));
    reinterpret_cast<u32*>(&img)[7] = 0u; // strip DirectTextures::kSrvTagMagic
    if (!img.Valid() || img.IsMsaa() || img.base_level != 0u) {
        return false;
    }
    if (img.GetDataFmt() != Gcn::DataFormat::Format16_16 ||
        img.GetNumberFmt() != Gcn::NumberFormat::Float) {
        return false;
    }
    const u32 w = static_cast<u32>(img.width) + 1u;
    const u32 h = static_cast<u32>(img.height) + 1u;
    if (w != h || !IsVsmDim(w)) {
        return false;
    }
    const VAddr base_va = img.Address();
    if (!base_va) {
        return false;
    }
    const u32 slice = static_cast<u32>(img.base_array);
    const u32 min_bytes = w * h * 4u;
    out_dim = w;
    out_base_va = base_va;
    out_slice = slice;
    out_slice_bytes = (hint_slice_bytes >= min_bytes) ? hint_slice_bytes : min_bytes;
    if (hint_slice_va != 0u &&
        ((slice == 0u && hint_slice_va == base_va) || (slice > 0u && hint_slice_va > base_va))) {
        out_slice_va = hint_slice_va;
    } else if (slice == 0u) {
        out_slice_va = base_va;
    } else {
        out_slice_va = 0u;
    }
    return true;
}

bool ResolveColorRtvTarget(const Gcn::Regs& regs, Gcn::CbDbExtent cb_extent, u16 cb_uid,
                           u32& out_dim, VAddr& out_base_va, u32& out_slice, VAddr& out_slice_va,
                           u32& out_slice_bytes) noexcept {
    const auto& col_buf = regs.color_buffers[0];
    if (!col_buf || col_buf.NumSamples() != 1u || col_buf.NumSlices() < 1u) {
        return false;
    }
    if (col_buf.GetDataFmt() != Gcn::DataFormat::Format16_16 ||
        col_buf.GetNumberFmt() != Gcn::NumberFormat::Float) {
        return false;
    }
    const u32 w = cb_extent.Valid() ? u32(cb_extent.width) : col_buf.Pitch();
    const u32 h = cb_extent.Valid() ? u32(cb_extent.height) : col_buf.Height();
    if (w != h || !IsVsmDim(w)) {
        return false;
    }
    const u32 slice_bytes = col_buf.GetColorSliceSize();
    const VAddr rtv_addr = col_buf.Address();
    const u32 rtv_slice = col_buf.BaseSlice();
    if (!rtv_addr || slice_bytes == 0u) {
        return false;
    }
    // Single-slice target requirement (`view.slice_max == view.slice_start`).
    if (!col_buf.info.linear_general && col_buf.view.slice_max != col_buf.view.slice_start) {
        return false;
    }

    VAddr base_va = rtv_addr;
    u32 slice = rtv_slice;
    VAddr slice_va = rtv_addr + u64(rtv_slice) * u64(slice_bytes);

    if (cb_uid != 0u && cb_uid < DirectTargets::kMaxTargets) {
        DirectTargets::TargetSnapshot snap{};
        if (DirectTargets::ReadTargetSlot(cb_uid, snap) && !snap.is_depth) {
            if (snap.mip_level != 0u || snap.slice_count != 1u) {
                return false;
            }
            if (snap.has_parent_tsharp) {
                Gcn::Image parent_img{};
                std::memcpy(&parent_img, snap.parent_tsharp.data(), sizeof(parent_img));
                reinterpret_cast<u32*>(&parent_img)[7] = 0u;
                if (parent_img.Valid() && parent_img.Address() != 0u) {
                    const VAddr parent_base = parent_img.Address();
                    if (rtv_slice == 0u && snap.first_slice > 0u && rtv_addr >= parent_base) {
                        base_va = parent_base;
                        slice = snap.first_slice;
                        slice_va = rtv_addr;
                    } else if (rtv_addr == parent_base) {
                        base_va = parent_base;
                        slice = rtv_slice;
                        slice_va = parent_base + u64(slice) * u64(slice_bytes);
                    }
                }
            }
        }
    }

    out_dim = w;
    out_base_va = base_va;
    out_slice = slice;
    out_slice_va = slice_va;
    out_slice_bytes = slice_bytes;
    return true;
}

} // namespace

s32 VsmShadowMemo::FindFaceIndex(const VsmTargetKey& key) const noexcept {
    if (!key.valid) {
        return -1;
    }
    for (size_t i = 0; i < kMaxFaces; ++i) {
        const auto& f = faces[i];
        if (!f.allocated || f.dim != key.dim) {
            continue;
        }
        if (f.base_va == key.base_va && f.slice == key.slice) {
            return static_cast<s32>(i);
        }
        if (f.slice_va != 0u && key.slice_va != 0u && f.slice_va == key.slice_va) {
            return static_cast<s32>(i);
        }
    }
    return -1;
}

void VsmShadowMemo::EnrichFaceKey(FaceEntry& f, const VsmTargetKey& key) noexcept {
    if (key.slice_va != 0u && f.slice_va == 0u) {
        f.slice_va = key.slice_va;
    }
    if (key.slice_bytes > f.slice_bytes) {
        f.slice_bytes = key.slice_bytes;
    }
    // Prefer canonical parent `(base_va, slice)` when `f` was initially allocated from a
    // slice-offset RTV `(slice_va, 0)`.
    if (key.base_va != 0u && key.slice > 0u && f.slice == 0u && f.base_va == f.slice_va) {
        f.base_va = key.base_va;
        f.slice = key.slice;
    }
    if (!f.is_known_vsm && f.base_va != 0u) {
        for (VAddr kb : known_vsm_bases) {
            if (kb != 0u && kb == f.base_va) {
                f.is_known_vsm = true;
                break;
            }
        }
    }
    const u64 span = f.slice_bytes ? f.slice_bytes : (u64(f.dim) * u64(f.dim) * 4ULL);
    NoteTrackedRange(f.slice_va, span);
    NoteTrackedRange(f.base_va, span * u64(f.slice + 1u));
}

u32 VsmShadowMemo::GetOrAllocateFaceIndex(const VsmTargetKey& key, u64 cur_frame) noexcept {
    last_non_vsm_cb0_addr = 0;
    if (const s32 existing = FindFaceIndex(key); existing >= 0) {
        EnrichFaceKey(faces[static_cast<size_t>(existing)], key);
        faces[static_cast<size_t>(existing)].last_seen_frame = cur_frame;
        return static_cast<u32>(existing);
    }
    size_t victim = 0u;
    bool found_free = false;
    for (size_t i = 0; i < kMaxFaces; ++i) {
        if (!faces[i].allocated) {
            victim = i;
            found_free = true;
            break;
        }
    }
    if (!found_free) {
        for (size_t i = 0; i < kMaxFaces; ++i) {
            if (faces[i].has_deferred_clear ||
                (pending_face.active && pending_face.face_idx == i)) {
                continue;
            }
            if (faces[victim].has_deferred_clear ||
                (pending_face.active && pending_face.face_idx == victim) ||
                faces[i].last_seen_frame < faces[victim].last_seen_frame) {
                victim = i;
            }
        }
    }
    auto& f = faces[victim];
    f = FaceEntry{};
    f.allocated = true;
    f.base_va = key.base_va;
    f.slice = key.slice;
    f.slice_va = key.slice_va;
    f.slice_bytes = key.slice_bytes;
    f.dim = key.dim;
    f.last_seen_frame = cur_frame;
    EnrichFaceKey(f, key);
    return static_cast<u32>(victim);
}

void VsmShadowMemo::SetScratchLink(const VsmTargetKey& scratch_key, u32 face_idx, bool skip,
                                   bool from_blur, u64 cur_frame) noexcept {
    last_non_vsm_cb0_addr = 0;
    size_t slot_idx = 0u;
    bool matched = false;
    for (size_t i = 0; i < kMaxScratchLinks; ++i) {
        const auto& s = scratch_links[i];
        if (s.valid && s.dim == scratch_key.dim &&
            ((s.base_va == scratch_key.base_va && s.slice == scratch_key.slice) ||
             (s.slice_va != 0u && scratch_key.slice_va != 0u &&
              s.slice_va == scratch_key.slice_va))) {
            slot_idx = i;
            matched = true;
            break;
        }
    }
    if (!matched) {
        for (size_t i = 0; i < kMaxScratchLinks; ++i) {
            if (!scratch_links[i].valid) {
                slot_idx = i;
                matched = true;
                break;
            }
            if (scratch_links[i].last_frame < scratch_links[slot_idx].last_frame) {
                slot_idx = i;
            }
        }
    }
    auto& dst = scratch_links[slot_idx];
    dst.valid = true;
    dst.skip = skip;
    dst.from_blur = from_blur;
    dst.face_idx = face_idx;
    dst.base_va = scratch_key.base_va;
    dst.slice = scratch_key.slice;
    dst.slice_va = scratch_key.slice_va;
    dst.dim = scratch_key.dim;
    dst.last_frame = cur_frame;
    const u64 span = u64(dst.dim) * u64(dst.dim) * 4ULL;
    NoteTrackedRange(dst.slice_va, span);
    NoteTrackedRange(dst.base_va, span * u64(dst.slice + 1u));
}

const VsmShadowMemo::ScratchLink* VsmShadowMemo::FindScratchLink(
    const VsmTargetKey& key) const noexcept {
    if (!key.valid) {
        return nullptr;
    }
    for (const auto& s : scratch_links) {
        if (!s.valid || s.dim != key.dim) {
            continue;
        }
        if ((s.base_va == key.base_va && s.slice == key.slice) ||
            (s.slice_va != 0u && key.slice_va != 0u && s.slice_va == key.slice_va)) {
            return &s;
        }
    }
    return nullptr;
}

void VsmShadowMemo::EmitClearColorNow(Rasterizer& rasterizer,
                                      const Rasterizer::DirectClearColorArgs& args) {
    ReplayScope scope{replaying};
    if (rasterizer.RunInOrder(&BbCp::Tasks::DirectVkClearColorTask, &args, sizeof(args),
                              BbToggle::PipelinedMemoryWrites, false)) {
        if (args.dst_va && args.byte_size) {
            rasterizer.NotePendingGpuWrite(args.dst_va, args.byte_size, false);
        }
    }
}

void VsmShadowMemo::EmitClearDepthNow(Rasterizer& rasterizer,
                                      const Rasterizer::DirectClearDepthStencilArgs& args) {
    ReplayScope scope{replaying};
    if (rasterizer.RunInOrder(&BbCp::Tasks::DirectVkClearDepthStencilTask, &args, sizeof(args),
                              BbToggle::PipelinedMemoryWrites, false)) {
        if (args.dst_va && args.dst_byte_size) {
            rasterizer.NotePendingGpuWrite(args.dst_va, args.dst_byte_size, false);
        }
    }
}

void VsmShadowMemo::FlushPendingDepthClear(Rasterizer& rasterizer) {
    if (!has_pending_depth_clear) {
        return;
    }
    const auto args = pending_depth_clear_args;
    has_pending_depth_clear = false;
    EmitClearDepthNow(rasterizer, args);
}

void VsmShadowMemo::FinalizeDeferredClear(Rasterizer& rasterizer, u32 face_idx) {
    if (face_idx >= kMaxFaces) {
        return;
    }
    auto& f = faces[face_idx];
    if (!f.has_deferred_clear) {
        return;
    }
    const auto clear_args = f.deferred_clear_args;
    f.has_deferred_clear = false;
    if (num_deferred_clears > 0u) {
        --num_deferred_clears;
    }

    // Only memoize 0-draw empty clears on targets proven to belong to a VSM shadow map/cubemap.
    if (!f.is_known_vsm) {
        f.valid = false;
        f.skip_blur_chain = false;
        EmitClearColorNow(rasterizer, clear_args);
        return;
    }

    const u64 cur_frame = BbStats::frame_number.load(std::memory_order_relaxed);
    const u64 empty_digest = ComputeEmptyFaceDigest(clear_args.clear_rgba, f.dim);
    const bool blur_consistent = (f.was_blurred == f.saw_blur_after_face);
    const bool aged_out =
        (cur_frame > f.last_render_frame) &&
        ((cur_frame - f.last_render_frame) >= kMaxPeriodicRefreshFrames) &&
        (last_periodic_refresh_frame != cur_frame);

    ++stat_faces_evaluated;
    if (f.valid && f.num_last_draws == 0u && blur_consistent && !aged_out &&
        f.geom_digest == empty_digest) {
        // 0-draw empty frustum face HIT: skip ClearColor (and subsequent Blur/Copy if blurred).
        f.skip_blur_chain = f.was_blurred;
        f.saw_blur_after_face = false;
        ++stat_face_hits;
        ++stat_empty_hits;
        ++stat_clears_saved;
        MaybeLogTelemetry();
        return;
    }

    if (aged_out) {
        last_periodic_refresh_frame = cur_frame;
    }
    EmitClearColorNow(rasterizer, clear_args);
    f.valid = true;
    f.num_last_draws = 0u;
    f.geom_digest = empty_digest;
    f.was_blurred = false;
    f.saw_blur_after_face = false;
    f.skip_blur_chain = false;
    f.last_render_frame = cur_frame;
    ++stat_face_misses;
    MaybeLogTelemetry();
}

void VsmShadowMemo::FlushAllDeferredClears(Rasterizer& rasterizer) {
    if (num_deferred_clears == 0u) {
        return;
    }
    for (u32 i = 0; i < kMaxFaces && num_deferred_clears != 0u; ++i) {
        if (faces[i].allocated && faces[i].has_deferred_clear) {
            FinalizeDeferredClear(rasterizer, i);
        }
    }
    num_deferred_clears = 0u;
}

void VsmShadowMemo::FlushAll(Rasterizer& rasterizer, const char* reason) {
    if (replaying) {
        return;
    }
    passthrough_target = {};
    if (pending_face.active) {
        FinishPendingFace(rasterizer, false, reason);
    }
    if (has_pending_depth_clear) {
        FlushPendingDepthClear(rasterizer);
    }
    if (num_deferred_clears != 0u) {
        FlushAllDeferredClears(rasterizer);
    }
    if (!pending_meta_tasks.empty()) {
        DrainPendingMetaTasks(rasterizer);
    }
}

void VsmShadowMemo::SyncDynamicShadowMode() noexcept {
    const int cur_mode = BbSettings::EffectiveDynamicShadowsMode();
    if (last_dyn_shadow_mode < 0) {
        last_dyn_shadow_mode = cur_mode;
        return;
    }
    const bool prev_enh = (last_dyn_shadow_mode >= 2);
    const bool cur_enh = (cur_mode >= 2);
    if (prev_enh == cur_enh) {
        last_dyn_shadow_mode = cur_mode;
        return;
    }
    last_dyn_shadow_mode = cur_mode;
    for (auto& f : faces) {
        if (f.allocated) {
            f.valid = false;
            f.last_scene_cb_digest = 0u;
            f.was_blurred = false;
            f.saw_blur_after_face = false;
            f.skip_blur_chain = false;
            f.miss_streak = 0u;
            f.cooldown_until_frame = 0u;
        }
    }
    for (auto& s : scratch_links) {
        s.valid = false;
    }
}

bool VsmShadowMemo::TryInterceptClearColor(Rasterizer& rasterizer,
                                           const Rasterizer::DirectClearColorArgs& args) {
    if (!Enabled() || replaying) {
        return false;
    }
    SyncDynamicShadowMode();
    DrainRetiredRanges();

    if (args.num_bits != 32u || !args.dst_va || args.byte_size == 0u) {
        FlushAll(rasterizer, "clear_nonvsm");
        InvalidateOverlappingMemory(args.dst_va, args.byte_size);
        return false;
    }

    VsmTargetKey key{};
    if (!ParseVsmImageSharp(args.tsharp, args.dst_va, args.byte_size, key.dim, key.base_va,
                            key.slice, key.slice_va, key.slice_bytes)) {
        FlushAll(rasterizer, "clear_nonvsm_fmt");
        InvalidateOverlappingMemory(args.dst_va, args.byte_size);
        return false;
    }
    key.valid = true;
    passthrough_target = {};
    MarkKnownVsmBase(key.base_va);

    // Step C: In Enhanced mode with Split Static/Dynamic Local Shadow Cubemaps enabled,
    // bypass whole-face Stage-A clear deferral & draw buffering (0.00 ms CPU 2 overhead)
    // so LocalShadowStaticOp (LoadStatic / BeginBuild / SaveStatic) runs directly in order
    // while VsmShadowMemo still skips cubemap CopyTextureRegion + Sample13Weight blur.
    if (Runtime::LocalShadowStaticCacheAllowed()) {
        FlushAll(rasterizer, "local_static_clear_color");
        return false;
    }

    if (pending_face.active) {
        FinishPendingFace(rasterizer, false, "next_clear_color");
    }
    if (has_pending_depth_clear) {
        FlushPendingDepthClear(rasterizer);
    }

    const u64 cur_frame = BbStats::frame_number.load(std::memory_order_relaxed);
    const u32 idx = GetOrAllocateFaceIndex(key, cur_frame);
    auto& f = faces[idx];
    if (f.has_deferred_clear) {
        FinalizeDeferredClear(rasterizer, idx);
    }
    f.deferred_clear_args = args;
    f.has_deferred_clear = true;
    ++num_deferred_clears;
    return true;
}

bool VsmShadowMemo::TryInterceptClearDepth(Rasterizer& rasterizer,
                                           const Rasterizer::DirectClearDepthStencilArgs& args) {
    if (!Enabled() || replaying) {
        return false;
    }
    DrainRetiredRanges();

    Gcn::CbDbExtent ext{};
    ext.raw = args.cb_db_extent;
    const u32 w = ext.Valid() ? u32(ext.width) : 0u;
    const u32 h = ext.Valid() ? u32(ext.height) : 0u;
    if (!args.dst_va || args.dst_byte_size == 0u || args.slice_count != 1u || w != h ||
        !IsVsmDim(w)) {
        FlushAll(rasterizer, "clear_depth_nonvsm");
        return false;
    }
    if (Runtime::LocalShadowStaticCacheAllowed()) {
        FlushAll(rasterizer, "local_static_clear_depth");
        return false;
    }

    if (pending_face.active) {
        FinishPendingFace(rasterizer, false, "next_clear_depth");
    }
    if (has_pending_depth_clear) {
        FlushPendingDepthClear(rasterizer);
    }
    pending_depth_clear_args = args;
    has_pending_depth_clear = true;
    passthrough_target = {};
    return true;
}

void VsmShadowMemo::NotifyBeforeCopyBatch(Rasterizer& rasterizer, const u32* raw_regions,
                                          u32 count) {
    if (!Enabled() || replaying || !pending_face.active || pending_face.num_draws == 0u ||
        !raw_regions || count == 0u) {
        return;
    }
    for (u32 i = 0; i < count; ++i) {
        Rasterizer::DirectCopyRegion reg{};
        std::memcpy(&reg, raw_regions + i * 6u, sizeof(reg));
        if (!reg.dst_va || reg.byte_size == 0u) {
            continue;
        }
        const VAddr c_end = reg.dst_va + reg.byte_size;
        for (const auto& br : pending_face.bound_ranges) {
            if (reg.dst_va < (br.addr + br.size) && br.addr < c_end) {
                // Same buffer overwritten mid-face: flush buffered draws before this copy runs!
                if (MemoLogEnabled() && copy_overlap_logged < 4u &&
                    BbSettings::EffectiveDynamicShadowsMode() >= 2) {
                    ++copy_overlap_logged;
                    std::printf("[VsmShadowMemo] CopyOverlap #%u face=%u(%ux%u sl=%u) draws=%u "
                                "copy=[%#llx+%llu] bound=[%#llx+%llu]\n",
                                copy_overlap_logged, pending_face.face_idx, pending_face.target.dim,
                                pending_face.target.dim, pending_face.target.slice,
                                pending_face.num_draws, static_cast<unsigned long long>(reg.dst_va),
                                static_cast<unsigned long long>(reg.byte_size),
                                static_cast<unsigned long long>(br.addr),
                                static_cast<unsigned long long>(br.size));
                    std::fflush(stdout);
                }
                FinishPendingFace(rasterizer, /*force_miss=*/true, "copy_overlap");
                return;
            }
        }
    }
}

void VsmShadowMemo::InvalidateTargetRangeOnStageA(Rasterizer& rasterizer, VAddr dst_va,
                                                  u64 byte_size) {
    if (replaying) {
        return;
    }
    FlushAll(rasterizer);
    InvalidateOverlappingMemory(dst_va, byte_size);
}

bool VsmShadowMemo::TryInterceptCopyTextureRegion(
    Rasterizer& rasterizer, const Rasterizer::DirectCopyTextureRegionArgs& args) {
    if (!Enabled() || replaying) {
        return false;
    }
    SyncDynamicShadowMode();
    DrainRetiredRanges();
    passthrough_target = {};

    if (pending_face.active) {
        FinishPendingFace(rasterizer, false, "copy_tex_region");
    }
    if (has_pending_depth_clear) {
        FlushPendingDepthClear(rasterizer);
    }

    VsmTargetKey src_key{};
    VsmTargetKey dst_key{};
    // `CopyTextureRegionArgs` passes whole-resource `src_va/dst_va` (`slice 0` base) and total
    // `src_byte_size/dst_byte_size` (`6 * slice_bytes` for cubemaps), so pass `0u, 0u` hints here.
    const bool src_ok = ParseVsmImageSharp(args.srv_tsharp, 0u, 0u, src_key.dim, src_key.base_va,
                                           src_key.slice, src_key.slice_va, src_key.slice_bytes);
    const bool dst_ok = ParseVsmImageSharp(args.uav_tsharp, 0u, 0u, dst_key.dim, dst_key.base_va,
                                           dst_key.slice, dst_key.slice_va, dst_key.slice_bytes);
    src_key.valid = src_ok;
    dst_key.valid = dst_ok;

    if (src_ok && dst_ok && src_key.dim == dst_key.dim && args.src_x == 0u && args.src_y == 0u &&
        args.dst_x == 0u && args.dst_y == 0u && args.copy_w == src_key.dim &&
        args.copy_h == src_key.dim && args.copy_d == 1u) {
        const u64 cur_frame = BbStats::frame_number.load(std::memory_order_relaxed);
        const s32 src_face_idx = FindFaceIndex(src_key);
        const s32 dst_face_idx = FindFaceIndex(dst_key);

        // Step C / Depth-PCSS direct cubemap copy bypass (when TryInterceptClearColor bypassed
        // whole-face deferral so src_face_idx may be -1): still skip Copy(F -> S) and tag dst
        // scratch with sentinel face_idx = 0xFFFFu so Sample13Weight skips cleanly at 0.00 ms.
        const bool is_cubemap_copy_direct =
            (args.src_byte_size >= 6ULL * u64(src_key.slice_bytes)) || (src_key.slice > 0u);
        if (src_face_idx < 0 && is_cubemap_copy_direct &&
            BbSettings::EffectiveDynamicShadowsMode() >= 2) {
            MarkKnownVsmBase(src_key.base_va);
            SetScratchLink(dst_key, 0xFFFFu, /*skip=*/true, /*from_blur=*/false, cur_frame);
            ++stat_copies_saved;
            if (!depth_pcss_skip_logged) {
                depth_pcss_skip_logged = true;
                std::printf("[DynShadow] Depth-PCSS active: bypassing cubemap VSM copy + "
                            "13-tap blur (raw linear depth -> 12-tap Vogel PCSS)\n");
            }
            return true;
        }

        // Topology 1 (`Copy(F -> S)` for Cubemap In-Place blur):
        if (src_face_idx >= 0 && src_face_idx != dst_face_idx) {
            auto& f = faces[static_cast<size_t>(src_face_idx)];
            EnrichFaceKey(f, src_key);
            if (f.has_deferred_clear) {
                FinalizeDeferredClear(rasterizer, static_cast<u32>(src_face_idx));
            }
            f.saw_blur_after_face = true;
            const bool is_cubemap_copy =
                (args.src_byte_size >= 6ULL * u64(src_key.slice_bytes)) || (src_key.slice > 0u);
            const bool depth_pcss_skip =
                is_cubemap_copy && (BbSettings::EffectiveDynamicShadowsMode() >= 2);
            const bool skip_now = f.skip_blur_chain || depth_pcss_skip;
            SetScratchLink(dst_key, static_cast<u32>(src_face_idx), skip_now,
                           /*from_blur=*/false, cur_frame);
            if (skip_now) {
                ++stat_copies_saved;
                if (depth_pcss_skip && !depth_pcss_skip_logged) {
                    depth_pcss_skip_logged = true;
                    std::printf("[DynShadow] Depth-PCSS active: bypassing cubemap VSM copy + "
                                "13-tap blur (raw linear depth -> 12-tap Vogel PCSS)\n");
                }
                return true;
            }
            return false;
        }

        // Topology 2 (`Copy(S -> F)` for Spot Copy-Back blur):
        if (const ScratchLink* link = FindScratchLink(src_key);
            link && link->from_blur && link->face_idx < kMaxFaces) {
            auto& f = faces[link->face_idx];
            if (f.allocated && f.dim == dst_key.dim &&
                ((f.base_va == dst_key.base_va && f.slice == dst_key.slice) ||
                 (f.slice_va != 0u && dst_key.slice_va != 0u && f.slice_va == dst_key.slice_va))) {
                EnrichFaceKey(f, dst_key);
                if (f.has_deferred_clear) {
                    f.has_deferred_clear = false;
                    if (num_deferred_clears > 0u) {
                        --num_deferred_clears;
                    }
                }
                MarkKnownVsmBase(f.base_va);
                f.is_known_vsm = true;
                f.saw_blur_after_face = true;
                if (link->skip && f.skip_blur_chain) {
                    ++stat_copies_saved;
                    return true;
                }
                f.was_blurred = true;
                return false;
            }
        }
    }

    FlushAllDeferredClears(rasterizer);
    InvalidateOverlappingMemory(args.dst_va, args.dst_byte_size);
    return false;
}

bool VsmShadowMemo::TryHandleDraw(Rasterizer& rasterizer, const GraphicsPipeline* pipeline,
                                  const PreparedDraw* used_prepared, bool is_indexed,
                                  u32 index_offset) {
    if (!Enabled() || replaying || !pipeline ||
        !(rasterizer.UseDrawPipe() || rasterizer.UseUnifiedPipe()) || !rasterizer.liverpool ||
        FrameCapture::Active() || (rasterizer.occlusion && rasterizer.occlusion->Events() != 0u)) {
        FlushAll(rasterizer);
        return false;
    }

    // Fast-reject non-VSM draws (G-Buffer, LightAcc, SSR, Yebis2, UI: ~85%+ of frame draws)
    // before DrainRetiredRanges(), stage loops, GetColorSliceSize(), or linear face scans.
    auto& lp = *rasterizer.liverpool;
    const auto& regs = lp.regs;
    if (!pending_face.active && !has_pending_depth_clear && num_deferred_clears == 0u &&
        !passthrough_target.valid) {
        const auto& col0 = regs.color_buffers[0];
        const bool maybe_vsm = col0 && col0.GetDataFmt() == Gcn::DataFormat::Format16_16 &&
                               col0.GetNumberFmt() == Gcn::NumberFormat::Float;
        if (!maybe_vsm) [[likely]] {
            if (!col0) {
                return false;
            }
            const VAddr cb_addr = col0.Address();
            const u32 cb_info = col0.info.raw;
            if (cb_addr != last_non_vsm_cb0_addr || cb_info != last_non_vsm_cb0_info) {
                if (tracked_va_min < tracked_va_max) {
                    InvalidateOverlappingMemory(cb_addr, col0.GetColorSliceSize());
                }
                last_non_vsm_cb0_addr = cb_addr;
                last_non_vsm_cb0_info = cb_info;
            }
            return false;
        }
    }

    SyncDynamicShadowMode();
    DrainRetiredRanges();

    const auto stages = pipeline->GetStages();
    const auto* vs = stages[static_cast<size_t>(Shader::SwStage::Vertex)];
    const auto* ps = stages[static_cast<size_t>(Shader::SwStage::Fragment)];
    bool has_extra_stages = false;
    for (size_t s = 0; s < stages.size(); ++s) {
        if (s != static_cast<size_t>(Shader::SwStage::Vertex) &&
            s != static_cast<size_t>(Shader::SwStage::Fragment) && stages[s] != nullptr) {
            has_extra_stages = true;
            break;
        }
    }

    const auto& gkey = pipeline->GetGraphicsKey();

    // -------------------------------------------------------------------------
    // Branch 1: `Sample13Weight.ppo` (`vs 0x0b0acf50 + ps 0x0f61fd27`) VSM Blur
    // -------------------------------------------------------------------------
    if (!has_extra_stages && vs && ps && vs->pgm_hash == kSample13BlurVsHash &&
        ps->pgm_hash == kSample13BlurPsHash) {
        passthrough_target = {};
        if (pending_face.active) {
            FinishPendingFace(rasterizer, false, "blur_pass");
        }
        if (has_pending_depth_clear) {
            FlushPendingDepthClear(rasterizer);
        }

        VsmTargetKey dst_key{};
        const bool dst_ok =
            gkey.mrt_mask == 1u && !regs.blend_control[0].enable &&
            ResolveColorRtvTarget(regs, lp.last_cb_extent[0], lp.last_cb_uid[0], dst_key.dim,
                                  dst_key.base_va, dst_key.slice, dst_key.slice_va,
                                  dst_key.slice_bytes);
        dst_key.valid = dst_ok;

        VsmTargetKey src_key{};
        bool src_ok = false;
        if (dst_ok && ps->images.size() == 1u) {
            Gcn::Image src_img = ps->images[0].GetSharp(*ps);
            u64 raw_words[4]{};
            std::memcpy(raw_words, &src_img, sizeof(raw_words));
            src_ok = ParseVsmImageSharp(raw_words, 0u, 0u, src_key.dim, src_key.base_va,
                                        src_key.slice, src_key.slice_va, src_key.slice_bytes);
            src_key.valid = src_ok;
        }

        if (dst_ok && src_ok && dst_key.dim == src_key.dim) {
            const u64 cur_frame = BbStats::frame_number.load(std::memory_order_relaxed);
            const s32 src_face_idx = FindFaceIndex(src_key);
            const s32 dst_face_idx = FindFaceIndex(dst_key);

            // Pass H (`Blur(F -> S)` for Spot Copy-Back or Spot Ping-Pong):
            if (src_face_idx >= 0 && src_face_idx != dst_face_idx) {
                auto& f = faces[static_cast<size_t>(src_face_idx)];
                EnrichFaceKey(f, src_key);
                MarkKnownVsmBase(f.base_va);
                f.is_known_vsm = true;
                if (f.has_deferred_clear) {
                    FinalizeDeferredClear(rasterizer, static_cast<u32>(src_face_idx));
                }
                f.saw_blur_after_face = true;
                SetScratchLink(dst_key, static_cast<u32>(src_face_idx), f.skip_blur_chain,
                               /*from_blur=*/true, cur_frame);
                if (f.skip_blur_chain) {
                    ++stat_blur_draws_saved;
                    BbStats::draws.fetch_sub(1, std::memory_order_relaxed);
                    return true;
                }
                return false;
            }

            // Pass H/V (`Blur(S -> F)` or intermediate `Blur(S1 -> S2)` ping-pong):
            if (const ScratchLink* link = FindScratchLink(src_key);
                link && link->face_idx == 0xFFFFu && !link->from_blur && link->skip &&
                BbSettings::EffectiveDynamicShadowsMode() >= 2) {
                MarkKnownVsmBase(dst_key.base_va);
                ++stat_blur_draws_saved;
                BbStats::draws.fetch_sub(1, std::memory_order_relaxed);
                return true;
            }
            if (const ScratchLink* link = FindScratchLink(src_key);
                link && link->face_idx < kMaxFaces) {
                const u32 linked_face_idx = link->face_idx;
                const bool linked_skip = link->skip;
                auto& f = faces[linked_face_idx];
                if (f.allocated && f.dim == dst_key.dim &&
                    ((f.base_va == dst_key.base_va && f.slice == dst_key.slice) ||
                     (f.slice_va != 0u && dst_key.slice_va != 0u &&
                      f.slice_va == dst_key.slice_va))) {
                    EnrichFaceKey(f, dst_key);
                    if (f.has_deferred_clear) {
                        f.has_deferred_clear = false;
                        if (num_deferred_clears > 0u) {
                            --num_deferred_clears;
                        }
                    }
                    MarkKnownVsmBase(f.base_va);
                    f.is_known_vsm = true;
                    f.saw_blur_after_face = true;
                    const bool depth_pcss_skip =
                        !link->from_blur && (BbSettings::EffectiveDynamicShadowsMode() >= 2);
                    if (linked_skip && (f.skip_blur_chain || depth_pcss_skip)) {
                        if (depth_pcss_skip) {
                            // Keep blur_consistent == true so static Depth-PCSS faces memoize at 0.00 ms.
                            f.was_blurred = true;
                        }
                        ++stat_blur_draws_saved;
                        BbStats::draws.fetch_sub(1, std::memory_order_relaxed);
                        return true;
                    }
                    f.was_blurred = true;
                    return false;
                }
                if (f.allocated && dst_face_idx < 0 &&
                    !(src_key.base_va == dst_key.base_va && src_key.slice == dst_key.slice)) {
                    f.saw_blur_after_face = true;
                    const bool skip_now = linked_skip && f.skip_blur_chain;
                    SetScratchLink(dst_key, linked_face_idx, skip_now, /*from_blur=*/true,
                                   cur_frame);
                    if (skip_now) {
                        ++stat_blur_draws_saved;
                        BbStats::draws.fetch_sub(1, std::memory_order_relaxed);
                        return true;
                    }
                    return false;
                }
            }
        }

        FlushAllDeferredClears(rasterizer);
        if (dst_ok) {
            InvalidateOverlappingMemory(dst_key.slice_va ? dst_key.slice_va : dst_key.base_va,
                                        dst_key.slice_bytes);
        }
        return false;
    }

    // -------------------------------------------------------------------------
    // Branch 2: 3D Local VSM Moment Geometry Draw (`R16G16Sfloat` + Depth)
    // -------------------------------------------------------------------------
    VsmTargetKey target{};
    const bool rtv_is_vsm =
        ResolveColorRtvTarget(regs, lp.last_cb_extent[0], lp.last_cb_uid[0], target.dim,
                              target.base_va, target.slice, target.slice_va, target.slice_bytes);
    const bool is_vsm_geom_cand =
        !has_extra_stages && vs && ps && ps->pgm_hash != kSample13BlurPsHash &&
        !vs->has_storage_images && !ps->has_storage_images && !vs->uses_dma && !ps->uses_dma &&
        gkey.mrt_mask == 1u && u32(gkey.write_masks[0]) != 0u && !regs.blend_control[0].enable &&
        regs.color_control.mode == Gcn::ColorControl::OperationMode::Normal &&
        regs.depth_control.depth_enable && regs.depth_control.depth_write_enable &&
        regs.depth_buffer.DepthAddress() != 0u && rtv_is_vsm;
    target.valid = is_vsm_geom_cand;

    if (!is_vsm_geom_cand) {
        // Safety belt for Enhanced Dynamic Shadows (expanded bit-0 casters): if a stray blended,
        // tessellated, or no-depth-write submesh (e.g. translucent glass/cobweb/VFX) targets an
        // active R16G16Sfloat shadow cubemap face, drop it cleanly without corrupting linear depth
        // or flushing/invalidating VsmShadowMemo.
        if (BbSettings::EffectiveDynamicShadowsMode() >= 2 && rtv_is_vsm &&
            (!ps || ps->pgm_hash != kSample13BlurPsHash)) {
            const bool matches_known_vsm =
                IsKnownVsmBase(target.base_va) ||
                (pending_face.active && pending_face.target.dim == target.dim &&
                 ((pending_face.target.base_va == target.base_va &&
                   pending_face.target.slice == target.slice) ||
                  (pending_face.target.slice_va != 0u && target.slice_va != 0u &&
                   pending_face.target.slice_va == target.slice_va)));
            const bool clearly_non_vsm =
                has_extra_stages || regs.blend_control[0].enable ||
                !regs.depth_control.depth_enable || !regs.depth_control.depth_write_enable ||
                gkey.mrt_mask != 1u || u32(gkey.write_masks[0]) == 0u;
            if (matches_known_vsm && clearly_non_vsm) {
                static bool stray_logged = false;
                if (!stray_logged) {
                    stray_logged = true;
                    std::printf("[DynShadow] Filtered stray non-VSM draw on %ux%u shadow face "
                                "(ps=%#llx blend=%u depth=%u/%u extra=%u mrt=%u)\n",
                                target.dim, target.dim,
                                static_cast<unsigned long long>(ps ? ps->pgm_hash : 0ull),
                                unsigned(bool(regs.blend_control[0].enable)),
                                unsigned(bool(regs.depth_control.depth_enable)),
                                unsigned(bool(regs.depth_control.depth_write_enable)),
                                unsigned(has_extra_stages), unsigned(gkey.mrt_mask));
                }
                BbStats::draws.fetch_sub(1, std::memory_order_relaxed);
                return true;
            }
        }
        FlushAll(rasterizer, "non_vsm_draw");
        if (regs.color_buffers[0]) {
            InvalidateOverlappingMemory(regs.color_buffers[0].Address(),
                                        regs.color_buffers[0].GetColorSliceSize());
        }
        return false;
    }

    // Flush open light-tile / VFX-UI batches before starting/appending a VSM shadow pass.
    if (rasterizer.HasPendingLightTiles()) {
        rasterizer.FlushLightTileBatches();
    }
    if (rasterizer.HasPendingVfxUiBatches()) {
        rasterizer.FlushVfxUiBatches();
    }

    const u64 cur_frame = BbStats::frame_number.load(std::memory_order_relaxed);
    const VAddr db_addr = regs.depth_buffer.DepthAddress();
    const u32 db_slice = regs.depth_view.slice_start;

    // If a different face is open (or a fresh depth clear arrived between faces), finish it first.
    if (pending_face.active) {
        const bool same_target =
            pending_face.target.dim == target.dim &&
            ((pending_face.target.base_va == target.base_va &&
              pending_face.target.slice == target.slice) ||
             (pending_face.target.slice_va != 0u && target.slice_va != 0u &&
              pending_face.target.slice_va == target.slice_va)) &&
            pending_face.db_addr == db_addr && pending_face.db_slice == db_slice &&
            !has_pending_depth_clear && !regs.depth_render_control.depth_clear_enable;
        if (!same_target) {
            FinishPendingFace(rasterizer, false, "target_change");
        }
    }

    if (Runtime::LocalShadowStaticCacheAllowed()) {
        return false;
    }

    const u32 face_idx = GetOrAllocateFaceIndex(target, cur_frame);
    MarkKnownVsmBase(faces[face_idx].base_va);
    faces[face_idx].is_known_vsm = true;

    if (BbSettings::EffectiveDynamicShadowsMode() >= 2 && ps->pgm_hash != 0x000000001ae03d75ULL &&
        ps->pgm_hash != 0x0000000012483d6dULL) {
        static u64 seen_extra_ps[8]{};
        bool known = false;
        for (u64& s : seen_extra_ps) {
            if (s == ps->pgm_hash) {
                known = true;
                break;
            }
            if (s == 0u) {
                s = ps->pgm_hash;
                std::printf("[DynShadow] Extra VSM shadow shader on %ux%u face: vs=%#llx ps=%#llx\n",
                            target.dim, target.dim,
                            static_cast<unsigned long long>(vs ? vs->pgm_hash : 0ull),
                            static_cast<unsigned long long>(ps->pgm_hash));
                known = true;
                break;
            }
        }
        (void)known;
    }

    if (passthrough_target.valid) {
        const bool same_pt =
            passthrough_target.dim == target.dim &&
            ((passthrough_target.base_va == target.base_va &&
              passthrough_target.slice == target.slice) ||
             (passthrough_target.slice_va != 0u && target.slice_va != 0u &&
              passthrough_target.slice_va == target.slice_va)) &&
            !has_pending_depth_clear && !regs.depth_render_control.depth_clear_enable &&
            !faces[face_idx].has_deferred_clear;
        if (same_pt) {
            faces[face_idx].valid = false;
            faces[face_idx].skip_blur_chain = false;
            return false;
        }
        passthrough_target = {};
    }

    if (!pending_face.active && BbSettings::EffectiveDynamicShadowsMode() >= 2 &&
        cur_frame < faces[face_idx].cooldown_until_frame) {
        // Adaptive miss cooldown: dynamic/animated Enhanced faces that missed >= 2 consecutive
        // frames bypass buffering/hashing/replay at ~0.00 ms CPU 2 overhead for 90 frames, while
        // Depth-PCSS copy+blur skipping remains active on CopyTextureRegion / Sample13Weight.
        auto& f = faces[face_idx];
        if (f.has_deferred_clear) {
            const auto clr = f.deferred_clear_args;
            f.has_deferred_clear = false;
            if (num_deferred_clears > 0u) {
                --num_deferred_clears;
            }
            EmitClearColorNow(rasterizer, clr);
        }
        if (has_pending_depth_clear) {
            FlushPendingDepthClear(rasterizer);
        }
        if (!pending_meta_tasks.empty()) {
            DrainPendingMetaTasks(rasterizer);
        }
        passthrough_target = target;
        f.valid = false;
        f.was_blurred = false;
        f.saw_blur_after_face = false;
        f.skip_blur_chain = false;
        f.last_render_frame = cur_frame;
        return false;
    }

    if (!pending_face.active) {
        pending_face.active = true;
        pending_face.unmemoizable = false;
        pending_face.unmemo_reason = nullptr;
        pending_face.has_depth_clear = false;
        pending_face.face_idx = face_idx;
        pending_face.target = target;
        pending_face.db_addr = db_addr;
        pending_face.db_slice = db_slice;
        pending_face.face_sum_digest = 0u;
        pending_face.face_xor_digest = 0u;
        pending_face.num_draws = 0u;
        pending_face.bound_ranges.clear();

        if (has_pending_depth_clear) {
            if (pending_depth_clear_args.dst_va == db_addr) {
                pending_face.has_depth_clear = true;
                pending_face.depth_clear_args = pending_depth_clear_args;
                has_pending_depth_clear = false;
            } else {
                FlushPendingDepthClear(rasterizer);
            }
        }
    }

    if (pending_face.num_draws >= kMaxDrawsPerFace) {
        ++stat_miss_maxdraws;
        FinishPendingFace(rasterizer, /*force_miss=*/true, "max_draws");
        return false;
    }

    // Hash this draw's pipeline, raster/depth/viewport state, CBs, T#/S#, VBs, and IB
    // independently from a fixed per-draw seed so parallel `GXWorker` draw reordering across an
    // opaque Z-buffered shadow face produces the exact same commutative multiset face digest!
    u32 vtx_off = regs.index_offset;
    u32 inst_off = 0u;
    if (const auto& fetch_sh = pipeline->GetFetchShader(); fetch_sh) {
        if (vtx_off == 0u && fetch_sh->vertex_offset_sgpr != -1) {
            vtx_off = vs->UserData()[fetch_sh->vertex_offset_sgpr];
        }
        if (fetch_sh->instance_offset_sgpr != -1) {
            inst_off = vs->UserData()[fetch_sh->instance_offset_sgpr];
        }
    }
    const u32 num_inst = std::max(1u, regs.num_instances.NumInstances());
    u64 dh = 0x56534d5f44524157ULL; // "VSM_DRAW"
    dh = MixU64(dh, reinterpret_cast<uintptr_t>(pipeline));
    dh = MixU64(dh, vs->pgm_hash);
    dh = MixU64(dh, ps->pgm_hash);
    dh = MixU64(dh, (u64(is_indexed) << 63) | (u64(num_inst) << 32) | u64(regs.num_indices));
    dh = MixU64(dh, (u64(vtx_off) << 32) | u64(inst_off));
    dh = MixU64(dh, regs.draw_initiator);
    dh = MixU64(dh, std::bit_cast<u32>(regs.depth_control));
    dh = MixU64(dh, std::bit_cast<u32>(regs.depth_render_control));
    dh = MixU64(dh, std::bit_cast<u32>(regs.polygon_control));
    dh = MixU64(dh, std::bit_cast<u32>(regs.clipper_control));
    dh = MixU64(dh, std::bit_cast<u32>(regs.viewport_control));
    dh = XXH3_64bits_withSeed(&regs.viewports[0], sizeof(regs.viewports[0]), dh);
    dh = XXH3_64bits_withSeed(&regs.screen_scissor, sizeof(regs.screen_scissor), dh);
    dh = XXH3_64bits_withSeed(&regs.viewport_scissors[0], sizeof(regs.viewport_scissors[0]), dh);

    const bool enhanced_mode = (BbSettings::EffectiveDynamicShadowsMode() >= 2);
    const bool capture_scene_diag = (pending_face.num_draws == 0u) && enhanced_mode;
    u64 draw_scene_cb_digest = 0u;
    SceneCbDiag cur_scene_diag{};
    DrawBrief& brief = pending_face.draw_briefs[pending_face.num_draws];
    brief = DrawBrief{};
    brief.hdr_h = dh;
    brief.vs_hash = vs->pgm_hash;
    brief.ps_hash = ps->pgm_hash;
    brief.num_inst = num_inst;
    brief.num_idx = regs.num_indices;

    const bool vs_single_inst_cb0 = IsSingleInstCb0Dword20Vs(vs->pgm_hash);
    const bool vs_multi_inst_cb0 = IsMultiInstCb0Dword20Vs(vs->pgm_hash);
    const bool vs_aux_cb2 = IsAuxCb2Dword20Vs(vs->pgm_hash);
    const bool ps_alpha_cb1 = IsAlphaTestPsCb1Dword20_21(ps->pgm_hash);

    // Per-draw multi-instance matrix index range discovered from `VS_CB[0]` (`cbPerInstance`) and
    // consumed by `VS_CB[1]` (`cbWorldMatrix`, 48 B per 3x4 world matrix) for commutative hashing.
    bool multi_inst_uniform = false;
    u32 multi_inst_base0 = 0u;
    u32 multi_inst_stride = 0u;

    auto hash_cb_cpu_bytes = [&](bool is_vs, u32 bi, u64& slot_h, const u8* ptr, u64 sz) noexcept {
        if (sz == 864u) {
            const u64 sh = HashCbSceneParam(0x43425f5343454e45ULL, ptr);
            slot_h = MixU64(slot_h, sh);
            if (draw_scene_cb_digest == 0u) {
                draw_scene_cb_digest = sh;
            }
            if (capture_scene_diag && !cur_scene_diag.valid) {
                cur_scene_diag.valid = true;
                std::memcpy(cur_scene_diag.head.data(), ptr, 32u);
                std::memcpy(cur_scene_diag.tail.data(), ptr + 720u, 144u);
            }
            return;
        }
        if (is_vs && bi == 0u && vs_single_inst_cb0 && sz >= 84u && (sz % 208u) == 0u) {
            u32 base_idx = 0u;
            std::memcpy(&base_idx, ptr + 80u, sizeof(base_idx));
            slot_h = MixU64(slot_h, 0x4342305f44573230ULL ^ u64(base_idx));
            return;
        }
        if (is_vs && vs_aux_cb2) {
            if (bi == 0u && sz >= 132u) {
                u32 dw32 = 0u;
                std::memcpy(&dw32, ptr + 128u, sizeof(dw32));
                slot_h = MixU64(slot_h, 0x4342305f44573332ULL ^ u64(dw32));
                return;
            }
            if (bi == 2u && sz >= 84u && (sz % 208u) == 0u) {
                u32 base_idx = 0u;
                std::memcpy(&base_idx, ptr + 80u, sizeof(base_idx));
                slot_h = MixU64(slot_h, 0x4342325f44573230ULL ^ u64(base_idx));
                return;
            }
        }
        if (is_vs && bi == 0u && vs_multi_inst_cb0 && sz >= 84u && (sz % 208u) == 0u &&
            (u64(inst_off) + u64(num_inst)) * 208u <= sz) {
            u64 ih = MixU64(0x4342305f4d554c54ULL, num_inst);
            bool uniform = (num_inst >= 2u);
            u32 b0 = 0u;
            u32 stride = 0u;
            for (u32 k = 0; k < num_inst; ++k) {
                u32 bidx = 0u;
                std::memcpy(&bidx, ptr + (u64(inst_off) + u64(k)) * 208u + 80u, sizeof(bidx));
                ih = MixU64(ih, bidx);
                if (k == 0u) {
                    b0 = bidx;
                } else if (k == 1u) {
                    if (bidx > b0 && (bidx - b0) <= 64u) {
                        stride = bidx - b0;
                    } else {
                        uniform = false;
                    }
                } else if (uniform && bidx != b0 + k * stride) {
                    uniform = false;
                }
            }
            if (uniform) {
                multi_inst_uniform = true;
                multi_inst_base0 = b0;
                multi_inst_stride = stride;
            }
            slot_h = MixU64(slot_h, ih);
            return;
        }
        if (is_vs && bi == 1u && vs_multi_inst_cb0 && multi_inst_uniform) {
            const u64 mat_end =
                (u64(multi_inst_base0) + u64(num_inst) * u64(multi_inst_stride)) * 48u;
            if (mat_end <= sz) {
                // Commutative multiset hash over the `num_inst` active world-matrix blocks only:
                // ignores uninitialized trailing power-of-2 `cueHeap` bucket slots AND is
                // invariant when parallel `GXWorker` threads permute instances inside a batch!
                const u64 blk_bytes = u64(multi_inst_stride) * 48u;
                u64 mat_sum = 0u;
                u64 mat_xor = 0u;
                for (u32 k = 0; k < num_inst; ++k) {
                    const u64 off = (u64(multi_inst_base0) + u64(k) * u64(multi_inst_stride)) * 48u;
                    const u64 mh = XXH3_64bits_withSeed(
                        ptr + off, static_cast<size_t>(blk_bytes), 0x4d41545f424c4b30ULL);
                    mat_sum += MixU64(0x9e3779b97f4a7c15ULL, mh);
                    mat_xor ^= MixU64(0xc2b2ae3d27d4eb4fULL, mh);
                }
                slot_h = MixU64(slot_h, u64(num_inst) | (u64(multi_inst_stride) << 32));
                slot_h = MixU64(slot_h, mat_sum);
                slot_h = MixU64(slot_h, mat_xor);
                return;
            }
        }
        if (!is_vs && ps_alpha_cb1) {
            // Verified across all `_0.spv`/`_1.spv` permutations of `0x8e251142`, `0xff841760`,
            // `0x95391146`, `0x7d803a20`:
            // - `PS_CB[0]` reads ONLY `dwords 0..3` (`bytes [0..16)`, UV scale/offset)
            // - `PS_CB[1]` reads ONLY `dwords 20..21` (`bytes [80..88)`, alpha threshold/fade)
            // - `PS_CB[2]` reads ONLY `dword 1` (`bytes [4..8)`, `1.0f / far`)
            if (bi == 0u && sz >= 16u) {
                std::memcpy(brief.ps0_dw.data(), ptr, 16u);
                slot_h = XXH3_64bits_withSeed(ptr, 16u, slot_h);
                return;
            }
            if (bi == 1u && sz >= 88u) {
                slot_h = XXH3_64bits_withSeed(ptr + 80u, 8u, slot_h);
                return;
            }
            if (bi == 2u && sz >= 8u) {
                slot_h = XXH3_64bits_withSeed(ptr + 4u, 4u, slot_h);
                return;
            }
        }
        slot_h = MixU64(slot_h, sz);
        slot_h = XXH3_64bits_withSeed(ptr, static_cast<size_t>(sz), slot_h);
    };

    const bool cue_gpu_modified = VideoCore::DirectBuffers::IsCueHeapEverGpuModified();
    VAddr cue_base = 0;
    VAddr cue_end = 0;
    VideoCore::DirectBuffers::GetTransientCueHeapBounds(cue_base, cue_end);

    auto hash_stage_resources = [&](const Shader::Info& st, bool is_vs) {
        for (u32 bi = 0; bi < st.buffers.size(); ++bi) {
            const auto& desc = st.buffers[bi];
            if (desc.IsSpecial()) {
                continue;
            }
            if (desc.is_written) {
                pending_face.unmemoizable = true;
                pending_face.unmemo_reason = "buf_written";
                return;
            }
            const Gcn::Buffer sharp = desc.GetSharp(st);
            const VAddr addr = sharp.base_address;
            u64 raw_sz = sharp.GetSize();
            u8 buf_tier = 0u;
            u8 buf_immut = 0u;
            // Independent per-slot hash; mix slot & format metadata ONLY (never transient `addr`).
            u64 slot_h = MixU64(0x534c4f545f434230ULL,
                                (u64(bi) << 48) ^ u64(sharp.GetStride()) ^
                                    (u64(sharp.data_format) << 16) ^ (u64(sharp.num_format) << 24));
            if (!addr || raw_sz == 0u) {
                dh = MixU64(dh, slot_h);
                continue;
            }
            const bool in_cue = (addr >= cue_base && addr < cue_end);
            if (in_cue) {
                raw_sz = (raw_sz > 65536u)
                             ? VideoCore::DirectBuffers::ClampTransientCueReadSize(addr, raw_sz)
                             : std::min<u64>(raw_sz, cue_end - addr);
            } else if (VideoCore::DirectBuffers::IsNativeOwnedAddress(addr)) {
                raw_sz = VideoCore::DirectBuffers::ClampNativeGpuReadSize(addr, raw_sz);
            }
            if (raw_sz == 0u) {
                dh = MixU64(dh, slot_h);
                continue;
            }
            const u64 bounded_track_sz = std::min<u64>(raw_sz, 64ULL << 20);
            pending_face.bound_ranges.push_back({addr, bounded_track_sz});

            auto finish_buf_slot = [&]() noexcept {
                dh = MixU64(dh, slot_h);
                if (is_vs && bi < brief.vs_cb_sz.size()) {
                    brief.vs_cb_sz[bi] = raw_sz;
                    brief.vs_cb_tier[bi] = buf_tier;
                    brief.vs_cb_immut[bi] = buf_immut;
                    brief.vs_cb_addr[bi] = addr;
                    brief.vs_cb_h[bi] = slot_h;
                } else if (!is_vs) {
                    if (bi < brief.ps_cb_sz.size()) {
                        brief.ps_cb_sz[bi] = raw_sz;
                        brief.ps_cb_tier[bi] = buf_tier;
                        brief.ps_cb_immut[bi] = buf_immut;
                        brief.ps_cb_addr[bi] = addr;
                        brief.ps_cb_h[bi] = slot_h;
                    }
                    brief.ps_cb_all_h = MixU64(brief.ps_cb_all_h, slot_h);
                }
            };

            // Tier 1: Stage-A CPU shadow (`<= 2048 B` `CopyBufferBatch` dynamic CBs).
            if (rasterizer.light_tile_batcher && raw_sz <= LightTileBatcher::kMaxShadowBytes) {
                u32 shadow_rem = 0u;
                if (const u8* sh = rasterizer.light_tile_batcher->LookupCpuShadow(
                        addr, 4u, &shadow_rem)) {
                    const u64 use_sz = std::min<u64>(raw_sz, shadow_rem);
                    if (use_sz >= 4u) {
                        buf_tier = 1u;
                        hash_cb_cpu_bytes(is_vs, bi, slot_h, sh, use_sz);
                        finish_buf_slot();
                        continue;
                    }
                }
            }

            // Tier 2: Transient `cueHeap` or `auxCpuRing` CPU-written constant/matrix buffers.
            if ((!cue_gpu_modified && in_cue) ||
                VideoCore::DirectBuffers::IsTransientAuxCpuRing(addr,
                                                                std::min<u64>(raw_sz, 16u))) {
                if (raw_sz <= 131072u) {
                    buf_tier = 2u;
                    hash_cb_cpu_bytes(is_vs, bi, slot_h, reinterpret_cast<const u8*>(addr), raw_sz);
                    finish_buf_slot();
                    continue;
                }
                pending_face.unmemoizable = true;
                pending_face.unmemo_reason = "cue_large";
                return;
            }

            // Tier 3: Settled native `GXGnmBuffer`. Immutable static buffers use cached O(1)
            // `LookupNativeImmutAndRetire` (zero per-draw bitmap scan and zero 64 KiB false
            // sharing); mutable buffers use 256-byte `QueryMutableWriteDigest`.
            if (VideoCore::DirectBuffers::IsNativeOwnedAddress(addr)) {
                bool is_immut = false;
                u64 retire_digest = 0ULL;
                LookupNativeImmutAndRetire(addr, bounded_track_sz, is_immut, retire_digest);
                if (!is_immut && rasterizer.PendingWriteOverlaps(addr, bounded_track_sz)) {
                    pending_face.unmemoizable = true;
                    pending_face.unmemo_reason = "native_cb_pending";
                    return;
                }
                buf_tier = 3u;
                buf_immut = is_immut ? 1u : 0u;
                slot_h = MixU64(slot_h, addr);
                slot_h = MixU64(slot_h, bounded_track_sz);
                slot_h = MixU64(slot_h, is_immut
                                            ? retire_digest
                                            : QueryMutableWriteDigest(addr, bounded_track_sz));
                finish_buf_slot();
                continue;
            }

            // Tier 4: Mapped read-only guest RAM not modified by GPU.
            uintptr_t mapped_end = 0;
            if (raw_sz <= 8192u && BbLookupMappedEnd(addr, mapped_end) &&
                raw_sz <= (mapped_end - addr) && !rasterizer.PendingWriteOverlaps(addr, raw_sz) &&
                !rasterizer.buffer_cache.IsRegionGpuModified(addr, raw_sz)) {
                buf_tier = 4u;
                hash_cb_cpu_bytes(is_vs, bi, slot_h, reinterpret_cast<const u8*>(addr), raw_sz);
                finish_buf_slot();
                continue;
            }

            pending_face.unmemoizable = true;
            pending_face.unmemo_reason = "ram_cb_unmapped_or_gpu";
            return;
        }

        u64 imgs_h = 0x494d47535f483030ULL;
        for (u32 ti = 0; ti < st.images.size(); ++ti) {
            if (st.images[ti].is_written) {
                pending_face.unmemoizable = true;
                pending_face.unmemo_reason = "img_written";
                return;
            }
            Gcn::Image img = st.images[ti].GetSharp(st);
            reinterpret_cast<u32*>(&img)[7] = 0u;
            imgs_h = XXH3_64bits_withSeed(&img, sizeof(img), imgs_h);
        }
        dh = MixU64(dh, imgs_h);
        brief.imgs_h = MixU64(brief.imgs_h, imgs_h);
        u64 smps_h = 0x534d50535f483030ULL;
        for (u32 si = 0; si < st.samplers.size(); ++si) {
            Gcn::Sampler smp = st.samplers[si].GetSharp(st);
            (void)VideoCore::DirectTextures::UnpackAndCleanSampler(smp);
            smps_h = XXH3_64bits_withSeed(&smp, sizeof(smp), smps_h);
        }
        dh = MixU64(dh, smps_h);
        brief.imgs_h = MixU64(brief.imgs_h, smps_h);
    };

    hash_stage_resources(*vs, /*is_vs=*/true);
    if (!pending_face.unmemoizable) {
        hash_stage_resources(*ps, /*is_vs=*/false);
    }

    // Snapshot `BufferedDraw` & hash VBs + IB:
    BufferedDraw& bd = pending_face.draws[pending_face.num_draws];
    bd.pipeline = pipeline;
    bd.is_indexed = is_indexed;
    bd.index_offset = index_offset;
    bd.num_stages = 0u;
    for (const auto* st : stages) {
        if (!st) {
            continue;
        }
        auto& dst_st = bd.stages[bd.num_stages++];
        dst_st.pgm_base = st->pgm_base;
        dst_st.user_data.assign(st->user_data.begin(), st->user_data.end());
        dst_st.flattened_ud_buf = st->flattened_ud_buf;
    }

    bd.vsharps.clear();
    if (const auto& fetch = pipeline->GetFetchShader(); fetch) {
        const auto* fast_vs = rasterizer.pipeline_cache.PeekFastVsharps(pipeline);
        if (fast_vs && fast_vs->size() == fetch->attributes.size()) {
            bd.vsharps.assign(fast_vs->begin(), fast_vs->end());
        } else {
            const auto vs_ud = vs->UserData();
            for (const auto& attrib : fetch->attributes) {
                bd.vsharps.push_back(attrib.GetSharpDirect(vs_ud));
            }
        }
    }

    if (!pending_face.unmemoizable) {
        for (u32 vi = 0; vi < bd.vsharps.size(); ++vi) {
            const auto& vb = bd.vsharps[vi];
            u64 vb_h = 0x56425f4830303030ULL ^ u64(vi);
            u8 vb_tier = 0u;
            if (!vb.base_address || vb.GetSize() == 0u) {
                vb_h = MixU64(vb_h, 0x56425f4e554c4c30ULL);
                dh = MixU64(dh, vb_h);
                if (vi == 0u) {
                    brief.vb0_h = vb_h;
                }
                continue;
            }
            u64 vb_sz = vb.GetSize();
            const bool vb_in_cue = (vb.base_address >= cue_base && vb.base_address < cue_end);
            if ((!cue_gpu_modified && vb_in_cue) ||
                VideoCore::DirectBuffers::IsTransientAuxCpuRing(vb.base_address,
                                                                std::min<u64>(vb_sz, 16u))) {
                if (vb_in_cue) {
                    vb_sz = (vb_sz > 65536u) ? VideoCore::DirectBuffers::ClampTransientCueReadSize(
                                                   vb.base_address, vb_sz)
                                             : std::min<u64>(vb_sz, cue_end - vb.base_address);
                }
                pending_face.bound_ranges.push_back({vb.base_address, vb_sz});
                // Strip transient ring `base_address` from `V#` metadata (e.g. `vs_167daba6`
                // per-instance `vs_in_attr1` stream in `cueHeap`) and hash CPU bytes directly!
                Gcn::Buffer vb_clean = vb;
                vb_clean.base_address = 0u;
                vb_h = XXH3_64bits_withSeed(&vb_clean, sizeof(vb_clean), vb_h);
                vb_h = MixU64(vb_h, vb_sz);
                if (vb_sz <= 65536u) {
                    vb_tier = 2u;
                    vb_h = XXH3_64bits_withSeed(reinterpret_cast<const void*>(vb.base_address),
                                                static_cast<size_t>(vb_sz), vb_h);
                } else {
                    pending_face.unmemoizable = true;
                    pending_face.unmemo_reason = "vb_cue_large";
                    break;
                }
            } else if (rasterizer.light_tile_batcher && vb_sz <= LightTileBatcher::kMaxShadowBytes) {
                u32 shadow_rem = 0u;
                if (const u8* sh = rasterizer.light_tile_batcher->LookupCpuShadow(
                        vb.base_address, 4u, &shadow_rem)) {
                    const u64 use_sz = std::min<u64>(vb_sz, shadow_rem);
                    if (use_sz >= 4u) {
                        vb_tier = 1u;
                        pending_face.bound_ranges.push_back({vb.base_address, use_sz});
                        Gcn::Buffer vb_clean = vb;
                        vb_clean.base_address = 0u;
                        vb_h = XXH3_64bits_withSeed(&vb_clean, sizeof(vb_clean), vb_h);
                        vb_h = MixU64(vb_h, use_sz);
                        vb_h = XXH3_64bits_withSeed(sh, static_cast<size_t>(use_sz), vb_h);
                        dh = MixU64(dh, vb_h);
                        if (vi == 0u) {
                            brief.vb0_h = vb_h;
                            brief.vb0_sz = use_sz;
                            brief.vb0_tier = vb_tier;
                        }
                        continue;
                    }
                }
                goto vb_native_or_ram;
            } else {
            vb_native_or_ram:
                if (VideoCore::DirectBuffers::IsNativeOwnedAddress(vb.base_address)) {
                    vb_h = XXH3_64bits_withSeed(&vb, sizeof(vb), vb_h);
                    vb_sz = VideoCore::DirectBuffers::ClampNativeGpuReadSize(vb.base_address, vb_sz);
                    const u64 bounded_vb = std::min<u64>(vb_sz, 64ULL << 20);
                    pending_face.bound_ranges.push_back({vb.base_address, bounded_vb});
                    bool is_immut = false;
                    u64 retire_digest = 0ULL;
                    LookupNativeImmutAndRetire(vb.base_address, bounded_vb, is_immut,
                                               retire_digest);
                    if (!is_immut && rasterizer.PendingWriteOverlaps(vb.base_address, bounded_vb)) {
                        // Dynamic / cloth VB updated this frame via CopyBufferBatch: force 0-lag MISS!
                        pending_face.unmemoizable = true;
                        pending_face.unmemo_reason = "vb_native_pending";
                        break;
                    }
                    vb_tier = 3u;
                    vb_h = MixU64(vb_h, is_immut
                                            ? retire_digest
                                            : QueryMutableWriteDigest(vb.base_address, bounded_vb));
                } else {
                    vb_h = XXH3_64bits_withSeed(&vb, sizeof(vb), vb_h);
                    const u64 bounded_vb = std::min<u64>(vb_sz, 64ULL << 20);
                    if (rasterizer.PendingWriteOverlaps(vb.base_address, bounded_vb) ||
                        rasterizer.buffer_cache.IsRegionGpuModified(vb.base_address, bounded_vb)) {
                        pending_face.unmemoizable = true;
                        pending_face.unmemo_reason = "vb_gpu_modified";
                        break;
                    }
                    vb_tier = 4u;
                    vb_h = MixU64(vb_h, QueryMutableWriteDigest(vb.base_address, bounded_vb));
                }
            }
            dh = MixU64(dh, vb_h);
            if (vi == 0u) {
                brief.vb0_h = vb_h;
                brief.vb0_sz = vb_sz;
                brief.vb0_tier = vb_tier;
            } else {
                brief.vb_rest_h = MixU64(brief.vb_rest_h, vb_h);
            }
        }
    }

    if (!pending_face.unmemoizable && is_indexed) {
        u64 ib_h = 0x49425f4830303030ULL;
        const u32 idx_elem =
            (regs.index_buffer_type.index_type == Gcn::IndexType::Index16) ? 2u : 4u;
        const VAddr ib_addr =
            regs.index_base_address.Address<VAddr>() + u64(index_offset) * idx_elem;
        const u64 ib_bytes = u64(regs.num_indices) * idx_elem;
        ib_h = MixU64(ib_h, (u64(idx_elem) << 56) | ib_bytes);
        if (ib_addr && ib_bytes != 0u) {
            pending_face.bound_ranges.push_back({ib_addr, ib_bytes});
            const bool ib_in_cue = (ib_addr >= cue_base && (cue_end - ib_addr) >= ib_bytes);
            if ((!cue_gpu_modified && ib_in_cue) ||
                VideoCore::DirectBuffers::IsTransientAuxCpuRing(ib_addr, ib_bytes)) {
                if (ib_bytes <= 65536u) {
                    ib_h = XXH3_64bits_withSeed(reinterpret_cast<const void*>(ib_addr),
                                                static_cast<size_t>(ib_bytes), ib_h);
                } else {
                    pending_face.unmemoizable = true;
                    pending_face.unmemo_reason = "ib_cue_large";
                }
            } else if (VideoCore::DirectBuffers::IsNativeOwnedAddress(ib_addr)) {
                ib_h = MixU64(ib_h, ib_addr);
                bool is_immut = false;
                u64 retire_digest = 0ULL;
                LookupNativeImmutAndRetire(ib_addr, ib_bytes, is_immut, retire_digest);
                if (!is_immut && rasterizer.PendingWriteOverlaps(ib_addr, ib_bytes)) {
                    pending_face.unmemoizable = true;
                    pending_face.unmemo_reason = "ib_native_pending";
                } else {
                    ib_h = MixU64(ib_h, is_immut ? retire_digest
                                                 : QueryMutableWriteDigest(ib_addr, ib_bytes));
                }
            } else if (rasterizer.PendingWriteOverlaps(ib_addr, ib_bytes) ||
                       rasterizer.buffer_cache.IsRegionGpuModified(ib_addr, ib_bytes)) {
                pending_face.unmemoizable = true;
                pending_face.unmemo_reason = "ib_gpu_modified";
            } else {
                ib_h = MixU64(ib_h, ib_addr);
                ib_h = MixU64(ib_h, QueryMutableWriteDigest(ib_addr, ib_bytes));
            }
        }
        dh = MixU64(dh, ib_h);
        brief.ib_h = ib_h;
    }
    brief.draw_dh = dh;

    // Fast-bypass guaranteed misses BEFORE copying StageBChunks or buffering remaining draws:
    // 1) The light's own `cbSceneParam` shadow frustum (`864 B`) changed on Draw #0 (moving Torch
    //    or enemy light): mathematically impossible for this face to hit, so bypass immediately!
    //    Do NOT abort when Draw #0 swaps meshes on a stationary light — commutative multiset
    //    digest in `FinishPendingFace` handles parallel `GXWorker` draw reordering cleanly!
    // 2) A draw turned `unmemoizable`: immediately flush & passthrough remaining draws.
    if (pending_face.num_draws == 0u) {
        auto& f = faces[face_idx];
        const bool scene_changed = (f.last_scene_cb_digest != 0u && draw_scene_cb_digest != 0u &&
                                    draw_scene_cb_digest != f.last_scene_cb_digest);
        if (pending_face.unmemoizable || scene_changed) {
            if (MemoLogEnabled() && capture_scene_diag && !pending_face.unmemoizable &&
                scene_changed && f.last_scene_diag.valid && cur_scene_diag.valid &&
                stat_nonempty_faces >= 120u && scene_diff_logged < 6u) {
                ++scene_diff_logged;
                std::printf("[VsmShadowMemo] SceneDiff #%u face=%u(%ux%u sl=%u):",
                            scene_diff_logged, face_idx, target.dim, target.dim, target.slice);
                int diff_shown = 0;
                for (u32 k = 0; k < 8u && diff_shown < 4; ++k) {
                    if (f.last_scene_diag.head[k] != cur_scene_diag.head[k]) {
                        std::printf(" dw%u:%#x->%#x", k, f.last_scene_diag.head[k],
                                    cur_scene_diag.head[k]);
                        ++diff_shown;
                    }
                }
                for (u32 k = 0; k < 36u && diff_shown < 8; ++k) {
                    if (f.last_scene_diag.tail[k] != cur_scene_diag.tail[k]) {
                        const float pf = std::bit_cast<float>(f.last_scene_diag.tail[k]);
                        const float cf = std::bit_cast<float>(cur_scene_diag.tail[k]);
                        std::printf(" dw%u:%.4f->%.4f", 180u + k, pf, cf);
                        ++diff_shown;
                    }
                }
                std::printf("\n");
                std::fflush(stdout);
            }
            f.last_scene_cb_digest = pending_face.unmemoizable ? 0u : draw_scene_cb_digest;
            f.last_scene_diag = pending_face.unmemoizable ? SceneCbDiag{} : cur_scene_diag;
            pending_face.active = false;
            pending_face.num_draws = 0u;
            pending_face.bound_ranges.clear();
            if (f.has_deferred_clear) {
                const auto clr = f.deferred_clear_args;
                f.has_deferred_clear = false;
                if (num_deferred_clears > 0u) {
                    --num_deferred_clears;
                }
                EmitClearColorNow(rasterizer, clr);
            }
            if (pending_face.has_depth_clear) {
                pending_face.has_depth_clear = false;
                EmitClearDepthNow(rasterizer, pending_face.depth_clear_args);
            }
            if (!pending_meta_tasks.empty()) {
                DrainPendingMetaTasks(rasterizer);
            }
            passthrough_target = target;
            f.valid = false;
            f.was_blurred = false;
            f.saw_blur_after_face = false;
            f.skip_blur_chain = false;
            f.last_render_frame = cur_frame;
            if (enhanced_mode) {
                if (f.miss_streak < 255u) {
                    ++f.miss_streak;
                }
                if (f.miss_streak >= 2u) {
                    f.cooldown_until_frame = cur_frame + 90u;
                    f.miss_streak = 0u;
                }
            }
            ++stat_faces_evaluated;
            ++stat_nonempty_faces;
            ++stat_face_misses;
            if (pending_face.unmemoizable) {
                ++stat_unmemoizable;
                if (unmemo_samples_logged < unmemo_logged_keys.size() && enhanced_mode) {
                    const u64 k = MixU64(vs->pgm_hash, ps->pgm_hash);
                    bool seen = false;
                    for (u32 ui = 0; ui < unmemo_samples_logged; ++ui) {
                        if (unmemo_logged_keys[ui] == k) {
                            seen = true;
                            break;
                        }
                    }
                    if (!seen) {
                        unmemo_logged_keys[unmemo_samples_logged++] = k;
                        std::printf("[VsmShadowMemo] Unmemoizable draw#0 on %ux%u face: "
                                    "vs=%#llx ps=%#llx reason=%s\n",
                                    target.dim, target.dim,
                                    static_cast<unsigned long long>(vs->pgm_hash),
                                    static_cast<unsigned long long>(ps->pgm_hash),
                                    pending_face.unmemo_reason ? pending_face.unmemo_reason
                                                               : "unknown");
                    }
                }
            } else {
                ++stat_miss_draw0;
            }
            MaybeLogTelemetry();
            return false;
        }
        if (draw_scene_cb_digest != 0u) {
            f.last_scene_cb_digest = draw_scene_cb_digest;
            if (capture_scene_diag) {
                f.last_scene_diag = cur_scene_diag;
            }
        }
    } else if (pending_face.unmemoizable) {
        if (unmemo_samples_logged < unmemo_logged_keys.size() && enhanced_mode) {
            const u64 k = MixU64(vs->pgm_hash, ps->pgm_hash);
            bool seen = false;
            for (u32 ui = 0; ui < unmemo_samples_logged; ++ui) {
                if (unmemo_logged_keys[ui] == k) {
                    seen = true;
                    break;
                }
            }
            if (!seen) {
                unmemo_logged_keys[unmemo_samples_logged++] = k;
                std::printf("[VsmShadowMemo] Unmemoizable mid-face draw#%u on %ux%u face: "
                            "vs=%#llx ps=%#llx reason=%s\n",
                            pending_face.num_draws, target.dim, target.dim,
                            static_cast<unsigned long long>(vs->pgm_hash),
                            static_cast<unsigned long long>(ps->pgm_hash),
                            pending_face.unmemo_reason ? pending_face.unmemo_reason : "unknown");
            }
        }
        FinishPendingFace(rasterizer, /*force_miss=*/true);
        return false;
    }

    CaptureStageBChunks(regs, bd.regs_chunks);
    bd.cb_extent = lp.last_cb_extent;
    bd.db_extent = lp.last_db_extent;
    bd.cb_uid = lp.last_cb_uid;
    bd.db_uid = lp.last_db_uid;

    pending_face.face_sum_digest += MixU64(0x9e3779b97f4a7c15ULL, dh);
    pending_face.face_xor_digest ^= MixU64(0xc2b2ae3d27d4eb4fULL, dh);
    ++pending_face.num_draws;
    BbStats::draws.fetch_sub(1, std::memory_order_relaxed);
    return true;
}

void VsmShadowMemo::FinishPendingFace(Rasterizer& rasterizer, bool force_miss,
                                      const char* reason) {
    if (!pending_face.active) {
        return;
    }
    pending_face.active = false;

    const u32 face_idx = pending_face.face_idx;
    auto& f = faces[face_idx];
    const u64 cur_frame = BbStats::frame_number.load(std::memory_order_relaxed);

    u64 final_digest = MixU64(0x56534d5f46414345ULL, pending_face.target.dim);
    final_digest = MixU64(final_digest, pending_face.face_sum_digest);
    final_digest = MixU64(final_digest, pending_face.face_xor_digest);
    final_digest = MixU64(final_digest, pending_face.num_draws);
    if (f.has_deferred_clear) {
        final_digest = XXH3_64bits_withSeed(f.deferred_clear_args.clear_rgba, sizeof(u32) * 4u,
                                            final_digest);
    } else {
        final_digest = MixU64(final_digest, 0x4e4f5f434c523030ULL);
    }
    if (pending_face.has_depth_clear) {
        final_digest = MixU64(final_digest,
                              std::bit_cast<u32>(pending_face.depth_clear_args.depth_clear));
        final_digest = MixU64(final_digest, pending_face.depth_clear_args.stencil_and_flags);
    }

    const bool blur_consistent = (f.was_blurred == f.saw_blur_after_face);
    const bool aged_out =
        (cur_frame > f.last_render_frame) &&
        ((cur_frame - f.last_render_frame) >= kMaxPeriodicRefreshFrames) &&
        (last_periodic_refresh_frame != cur_frame);

    const bool can_hit = !force_miss && !pending_face.unmemoizable && f.valid &&
                         f.num_last_draws == pending_face.num_draws && blur_consistent &&
                         !aged_out && f.geom_digest == final_digest;

    ++stat_faces_evaluated;
    if (pending_face.num_draws > 0u) {
        ++stat_nonempty_faces;
    }
    if (pending_face.unmemoizable) {
        ++stat_unmemoizable;
    } else if (!can_hit) {
        if (!f.valid) {
            ++stat_miss_first;
        } else if (!blur_consistent) {
            ++stat_miss_blur;
        } else if (aged_out) {
            ++stat_miss_aged;
        } else if (!force_miss) {
            ++stat_miss_digest;
            if (MemoLogEnabled() && BbSettings::EffectiveDynamicShadowsMode() >= 2 &&
                stat_nonempty_faces >= 120u && digest_diff_logged < 8u) {
                ++digest_diff_logged;
                u32 unmatched = 0u;
                const DrawBrief* first_diff = nullptr;
                for (u32 i = 0; i < pending_face.num_draws; ++i) {
                    const u64 h = pending_face.draw_briefs[i].draw_dh;
                    bool found = false;
                    for (const auto& prev_b : f.last_draw_briefs) {
                        if (prev_b.draw_dh == h) {
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        ++unmatched;
                        if (!first_diff) {
                            first_diff = &pending_face.draw_briefs[i];
                        }
                    }
                }
                std::printf("[VsmShadowMemo] DigestDiff #%u face=%u(%ux%u sl=%u) flush=%s "
                            "draws=%u->%u unmatched=%u",
                            digest_diff_logged, face_idx, pending_face.target.dim,
                            pending_face.target.dim, pending_face.target.slice,
                            reason ? reason : "?", f.num_last_draws,
                            pending_face.num_draws, unmatched);
                if (first_diff) {
                    std::printf(" first(vs=%#llx ps=%#llx inst=%u idx=%u cb0=t%u:%llu "
                                "cb1=t%u:%llu cb2=t%u:%llu cb3=t%u:%llu ps0=t%u:%llu ps1=t%u:%llu "
                                "ps2=t%u:%llu vb0=t%u:%llu)",
                                static_cast<unsigned long long>(first_diff->vs_hash),
                                static_cast<unsigned long long>(first_diff->ps_hash),
                                first_diff->num_inst, first_diff->num_idx,
                                unsigned(first_diff->vs_cb_tier[0]),
                                static_cast<unsigned long long>(first_diff->vs_cb_sz[0]),
                                unsigned(first_diff->vs_cb_tier[1]),
                                static_cast<unsigned long long>(first_diff->vs_cb_sz[1]),
                                unsigned(first_diff->vs_cb_tier[2]),
                                static_cast<unsigned long long>(first_diff->vs_cb_sz[2]),
                                unsigned(first_diff->vs_cb_tier[3]),
                                static_cast<unsigned long long>(first_diff->vs_cb_sz[3]),
                                unsigned(first_diff->ps_cb_tier[0]),
                                static_cast<unsigned long long>(first_diff->ps_cb_sz[0]),
                                unsigned(first_diff->ps_cb_tier[1]),
                                static_cast<unsigned long long>(first_diff->ps_cb_sz[1]),
                                unsigned(first_diff->ps_cb_tier[2]),
                                static_cast<unsigned long long>(first_diff->ps_cb_sz[2]),
                                unsigned(first_diff->vb0_tier),
                                static_cast<unsigned long long>(first_diff->vb0_sz));
                    // Find closest previous draw with same (vs, ps, idx, inst) to pinpoint exact diff!
                    const DrawBrief* best_pb = nullptr;
                    int best_score = -1;
                    for (const auto& pb : f.last_draw_briefs) {
                        if (pb.vs_hash != first_diff->vs_hash ||
                            pb.ps_hash != first_diff->ps_hash ||
                            pb.num_idx != first_diff->num_idx ||
                            pb.num_inst != first_diff->num_inst) {
                            continue;
                        }
                        int sc = 0;
                        if (pb.vb0_h == first_diff->vb0_h) sc += 4;
                        if (pb.ib_h == first_diff->ib_h) sc += 4;
                        if (pb.vs_cb_addr[1] == first_diff->vs_cb_addr[1]) sc += 2;
                        if (pb.imgs_h == first_diff->imgs_h) sc += 1;
                        if (sc > best_score) {
                            best_score = sc;
                            best_pb = &pb;
                        }
                    }
                    if (best_pb) {
                        const auto& pb = *best_pb;
                        std::printf(" diff[");
                        if (pb.hdr_h != first_diff->hdr_h) std::printf(" HDR");
                        for (u32 bi = 0; bi < 4u; ++bi) {
                            if (pb.vs_cb_h[bi] != first_diff->vs_cb_h[bi]) {
                                std::printf(" CB%u(%s,im=%u)", bi,
                                            (pb.vs_cb_addr[bi] != first_diff->vs_cb_addr[bi])
                                                ? "addr"
                                                : "val",
                                            unsigned(first_diff->vs_cb_immut[bi]));
                            }
                        }
                        if (pb.ps_cb_all_h != first_diff->ps_cb_all_h) {
                            for (u32 bi = 0; bi < 3u; ++bi) {
                                if (pb.ps_cb_h[bi] != first_diff->ps_cb_h[bi]) {
                                    std::printf(
                                        " PS_CB%u(%s,im=%u)", bi,
                                        (pb.ps_cb_addr[bi] != first_diff->ps_cb_addr[bi])
                                            ? "addr"
                                            : "val",
                                        unsigned(first_diff->ps_cb_immut[bi]));
                                    if (bi == 0u) {
                                        std::printf("{%08x,%08x,%08x,%08x->%08x,%08x,%08x,%08x}",
                                                    pb.ps0_dw[0], pb.ps0_dw[1], pb.ps0_dw[2],
                                                    pb.ps0_dw[3], first_diff->ps0_dw[0],
                                                    first_diff->ps0_dw[1], first_diff->ps0_dw[2],
                                                    first_diff->ps0_dw[3]);
                                    }
                                }
                            }
                        }
                        if (pb.imgs_h != first_diff->imgs_h) std::printf(" IMGS");
                        if (pb.vb0_h != first_diff->vb0_h) std::printf(" VB0");
                        if (pb.vb_rest_h != first_diff->vb_rest_h) std::printf(" VB+");
                        if (pb.ib_h != first_diff->ib_h) std::printf(" IB");
                        std::printf(" ]");
                    }
                }
                std::printf("\n");
                std::fflush(stdout);
            }
        }
    }

    if (can_hit) {
        // HIT: discard deferred clears and buffered geometry draws; arm blur-chain skip if blurred!
        if (f.has_deferred_clear) {
            f.has_deferred_clear = false;
            if (num_deferred_clears > 0u) {
                --num_deferred_clears;
            }
            ++stat_clears_saved;
        }
        if (pending_face.has_depth_clear) {
            pending_face.has_depth_clear = false;
            ++stat_clears_saved;
        }
        f.skip_blur_chain = f.was_blurred;
        f.saw_blur_after_face = false;
        f.miss_streak = 0u;
        f.cooldown_until_frame = 0u;
        stat_geom_draws_saved += pending_face.num_draws;
        if (pending_face.num_draws > 0u) {
            ++stat_nonempty_hits;
        }
        ++stat_face_hits;
        if (!first_active_logged && stat_geom_draws_saved >= 8u) {
            first_active_logged = true;
            std::printf("[VsmShadowMemo] Active: skipping unchanged local VSM shadow faces "
                        "(hits=%llu misses=%llu geom_draws_saved=%llu)\n",
                        static_cast<unsigned long long>(stat_face_hits),
                        static_cast<unsigned long long>(stat_face_misses),
                        static_cast<unsigned long long>(stat_geom_draws_saved));
            std::fflush(stdout);
        }
        MaybeLogTelemetry();
        pending_face.num_draws = 0u;
        pending_face.bound_ranges.clear();
        if (!pending_meta_tasks.empty()) {
            DrainPendingMetaTasks(rasterizer);
        }
        return;
    }

    // MISS: emit deferred clears and replay buffered geometry draws in exact stream order!
    if (aged_out && !force_miss && !pending_face.unmemoizable) {
        last_periodic_refresh_frame = cur_frame;
    }

    if (f.has_deferred_clear) {
        const auto clr = f.deferred_clear_args;
        f.has_deferred_clear = false;
        if (num_deferred_clears > 0u) {
            --num_deferred_clears;
        }
        EmitClearColorNow(rasterizer, clr);
    }
    if (pending_face.has_depth_clear) {
        pending_face.has_depth_clear = false;
        EmitClearDepthNow(rasterizer, pending_face.depth_clear_args);
    }

    {
        ReplayScope scope{replaying};
        auto& lp = *rasterizer.liverpool;
        StageBChunks caller_chunks{};
        CaptureStageBChunks(lp.regs, caller_chunks);
        const auto caller_cb_extent = lp.last_cb_extent;
        const auto caller_db_extent = lp.last_db_extent;
        const auto caller_cb_uid = lp.last_cb_uid;
        const auto caller_db_uid = lp.last_db_uid;
        const bool track_pipe_dirty = rasterizer.UseDrawPipe();

        const StageBChunks* prev_regs_chunks = &caller_chunks;
        bool any_emitted = false;
        std::array<BatchedLightStageOverride, Shader::MaxStageTypes> stage_ovrs{};

        for (u32 i = 0; i < pending_face.num_draws; ++i) {
            auto& d = pending_face.draws[i];
            RestoreStageBChunks(lp.regs, d.regs_chunks);
            ++lp.dyn_reg_epoch;
            lp.last_cb_extent = d.cb_extent;
            lp.last_db_extent = d.db_extent;
            lp.last_cb_uid = d.cb_uid;
            lp.last_db_uid = d.db_uid;

            if (track_pipe_dirty) {
                // Never clear `lp.pipe_dirty` here: `PostDraw` emits `NativeDraw` without syncing
                // Stage B's `pipe_regs` or clearing `lp.pipe_dirty`, whereas a legacy `DrawPacket`
                // syncs `pipe_regs` and clears `lp.pipe_dirty` itself. OR-ing the diff from
                // `*prev_regs_chunks` preserves `{c : lp.regs[c] != pipe_regs[c]} <= lp.pipe_dirty`
                // inductively across any mix of `NativeDraw` and legacy `DrawPacket` draws.
                MarkStageBDiffDirty(*prev_regs_chunks, d.regs_chunks, lp.pipe_dirty);
            }

            for (u32 s = 0; s < d.num_stages; ++s) {
                stage_ovrs[s] = BatchedLightStageOverride{
                    .pgm_base = d.stages[s].pgm_base,
                    .user_data = d.stages[s].user_data,
                    .flattened_ud_buf = d.stages[s].flattened_ud_buf,
                    .ring_bindings = {},
                    .collect_ring_bindings = true,
                };
            }
            const BatchedLightDrawOverride draw_ovr{
                .stages = std::span<const BatchedLightStageOverride>{stage_ovrs.data(),
                                                                     d.num_stages},
                .vsharps = d.vsharps,
                .note_guest_vb_ib_reads = true,
            };
            rasterizer.PostDraw(d.pipeline, nullptr, d.is_indexed, d.index_offset, nullptr,
                                nullptr, &draw_ovr);
            BbStats::draws.fetch_add(1, std::memory_order_relaxed);
            prev_regs_chunks = &d.regs_chunks;
            any_emitted = true;
        }

        RestoreStageBChunks(lp.regs, caller_chunks);
        ++lp.dyn_reg_epoch;
        lp.last_cb_extent = caller_cb_extent;
        lp.last_db_extent = caller_db_extent;
        lp.last_cb_uid = caller_cb_uid;
        lp.last_db_uid = caller_db_uid;
        if (track_pipe_dirty) {
            if (any_emitted) {
                MarkStageBDiffDirty(*prev_regs_chunks, caller_chunks, lp.pipe_dirty);
            }
        }
        lp.pipe_dirty.MarkAllBatchStageBDirty();
    }

    const bool enhanced_miss_eligible =
        (BbSettings::EffectiveDynamicShadowsMode() >= 2) && (pending_face.num_draws > 0u) &&
        (force_miss || pending_face.unmemoizable || (f.valid && blur_consistent && !aged_out));
    if (enhanced_miss_eligible) {
        if (f.miss_streak < 255u) {
            ++f.miss_streak;
        }
        if (f.miss_streak >= 2u) {
            f.cooldown_until_frame = cur_frame + 90u;
            f.miss_streak = 0u;
        }
    }
    if (force_miss || pending_face.unmemoizable) {
        if (force_miss) {
            passthrough_target = pending_face.target;
        }
        f.valid = false;
        f.was_blurred = false;
        f.saw_blur_after_face = false;
        f.skip_blur_chain = false;
    } else {
        f.valid = true;
        f.num_last_draws = pending_face.num_draws;
        f.geom_digest = final_digest;
        f.was_blurred = false;
        f.saw_blur_after_face = false;
        f.skip_blur_chain = false;
        f.last_render_frame = cur_frame;
        if (MemoLogEnabled() && digest_diff_logged < 8u &&
            BbSettings::EffectiveDynamicShadowsMode() >= 2) {
            f.last_draw_briefs.assign(pending_face.draw_briefs.begin(),
                                      pending_face.draw_briefs.begin() + pending_face.num_draws);
        } else if (!f.last_draw_briefs.empty()) {
            f.last_draw_briefs.clear();
        }
    }
    ++stat_face_misses;
    MaybeLogTelemetry();
    pending_face.num_draws = 0u;
    pending_face.bound_ranges.clear();
    if (!pending_meta_tasks.empty()) {
        DrainPendingMetaTasks(rasterizer);
    }
}

void VsmShadowMemo::MaybeLogTelemetry() noexcept {
    if (!summary_logged && stat_faces_evaluated >= 300u) {
        summary_logged = true;
        std::printf("[VsmShadowMemo] Summary(faces=%llu): hits=%llu misses=%llu empty_hits=%llu "
                    "unmemo=%llu geom_draws_saved=%llu blur_draws_saved=%llu copies_saved=%llu "
                    "clears_saved=%llu\n",
                    static_cast<unsigned long long>(stat_faces_evaluated),
                    static_cast<unsigned long long>(stat_face_hits),
                    static_cast<unsigned long long>(stat_face_misses),
                    static_cast<unsigned long long>(stat_empty_hits),
                    static_cast<unsigned long long>(stat_unmemoizable),
                    static_cast<unsigned long long>(stat_geom_draws_saved),
                    static_cast<unsigned long long>(stat_blur_draws_saved),
                    static_cast<unsigned long long>(stat_copies_saved),
                    static_cast<unsigned long long>(stat_clears_saved));
        std::fflush(stdout);
    }
    static constexpr u64 kGameplayCheckpoints[5] = {600u, 2400u, 6000u, 15000u, 30000u};
    if (gameplay_summary_stage < 5u &&
        stat_nonempty_faces >= kGameplayCheckpoints[gameplay_summary_stage]) {
        ++gameplay_summary_stage;
        const double hit_pct =
            stat_nonempty_faces ? (100.0 * double(stat_nonempty_hits) / double(stat_nonempty_faces))
                                : 0.0;
        std::printf("[VsmShadowMemo] GameplaySummary(nonempty=%llu, hits=%llu [%.1f%%], "
                    "misses=%llu [draw0=%llu unmemo=%llu digest=%llu blur=%llu maxdrw=%llu "
                    "first=%llu(wrap=%llu race=%llu inv=%llu) aged=%llu]) geom_saved=%llu "
                    "blur_saved=%llu\n",
                    static_cast<unsigned long long>(stat_nonempty_faces),
                    static_cast<unsigned long long>(stat_nonempty_hits), hit_pct,
                    static_cast<unsigned long long>(stat_face_misses),
                    static_cast<unsigned long long>(stat_miss_draw0),
                    static_cast<unsigned long long>(stat_unmemoizable),
                    static_cast<unsigned long long>(stat_miss_digest),
                    static_cast<unsigned long long>(stat_miss_blur),
                    static_cast<unsigned long long>(stat_miss_maxdraws),
                    static_cast<unsigned long long>(stat_miss_first),
                    static_cast<unsigned long long>(stat_inv_retire_wrap),
                    static_cast<unsigned long long>(stat_inv_retire_race),
                    static_cast<unsigned long long>(stat_inv_mem),
                    static_cast<unsigned long long>(stat_miss_aged),
                    static_cast<unsigned long long>(stat_geom_draws_saved),
                    static_cast<unsigned long long>(stat_blur_draws_saved));
        std::fflush(stdout);
    }

    if (MemoLogEnabled()) {
        static auto last_log = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - last_log >= std::chrono::seconds(5)) {
            last_log = now;
            std::printf("[VsmShadowMemo] 5s: hits=%llu misses=%llu empty_hits=%llu unmemo=%llu "
                        "geom_saved=%llu blur_saved=%llu copies_saved=%llu clears_saved=%llu\n",
                        static_cast<unsigned long long>(stat_face_hits),
                        static_cast<unsigned long long>(stat_face_misses),
                        static_cast<unsigned long long>(stat_empty_hits),
                        static_cast<unsigned long long>(stat_unmemoizable),
                        static_cast<unsigned long long>(stat_geom_draws_saved),
                        static_cast<unsigned long long>(stat_blur_draws_saved),
                        static_cast<unsigned long long>(stat_copies_saved),
                        static_cast<unsigned long long>(stat_clears_saved));
            std::fflush(stdout);
        }
    }
}

} // namespace Vulkan

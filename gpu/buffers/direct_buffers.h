// SPDX-License-Identifier: GPL-2.0-or-later
// V3.3: Direct DEVICE_LOCAL VkBuffer Lifecycle & 0-trap Allocator/Loader Bridge.
//
// Bridges C++20 CGGpuFreeListAllocatorGnm_AllocateAlignedInternal,
// GXGnmBuffer_{CreateAndInitialize,ReleaseMemoryAndNotifyContexts}, and shader binary loaders
// directly to VideoCore::BufferCache and dedicated DEVICE_LOCAL VkBuffers:
//   - Phase A (guest thread, synchronous):
//       * NoteFreshRange on recycled free-list blocks so stale CPU/GPU residency flags clear and
//         newly loaded blocks promote cleanly into DEVICE_LOCAL VRAM mirrors.
//       * Disarms WriteTraps::Mirror & WriteTraps::Image before CPU buffer/shader/swapchain/query
//         initialization (0 SIGSEGV page faults) and records loaded asset_bytes via
//         runtime_memory_note_write.
//   - Phase B (Stage B recording thread, stream order):
//       * Uploads immutable GXGnmBuffers (usageType == 1, cpuAccessFlags == 0, no UAV/SO —
//         including 100% of combined FLVER model vertex + index buffers) into dedicated VMA
//         DEVICE_LOCAL VkBuffers and resolves arbitrary VB/IB/CB/SRV sub-ranges in O(1) via a
//         4-slot MRU cache + 128 KiB 64K-page presence bitmap.
#pragma once

#include <array>
#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <shared_mutex>
#include <utility>
#include <vector>

#include "buffers/buffer.h"
#include "common/types.h"

namespace Core {
class MemoryManager;
}

namespace Vulkan {
class Instance;
class Runtime;
class Scheduler;
} // namespace Vulkan

namespace VideoCore {

class BufferCache;
class TextureCache;

namespace DirectBuffers {

enum class EventKind : u8 {
    RetireRange = 0,
    RegisterImmutable = 1,
    RegisterNative = 2,
};

struct Event {
    EventKind kind{EventKind::RetireRange};
    u8 usage_type{1};
    u8 has_initial_data{1};
    u16 pad0{0};
    u32 resource_id{0};
    u32 bind_flags{0};
    u32 raw_byte_size{0};
    u32 alloc_byte_size{0};
    VAddr addr{0};
    u64 byte_size{0};
};

struct NativeCopyRegion {
    VAddr dst_va{0};
    VAddr src_va{0};
    u32 byte_size{0};
    u32 flags{0};
};

/// Result of resolving a static FLVER VB/IB into its settled `DEVICE_LOCAL` `VkBuffer` + BDA.
enum class StaticDeviceBufResult : u8 {
    Resolved = 0,
    PendingWriteback = 1, ///< Initial bytes still in `stream_override_buf` / awaiting `FlushPendingWritebacks`
    Unavailable = 2,
};

struct StaticDeviceBufInfo {
    vk::Buffer handle{};
    vk::DeviceAddress device_address{0};
    u64 offset{0};
    u64 alloc_size{0};
    VAddr base_va{0};
    u32 resource_id{0};
};

struct SpilloverDecision {
    bool spill{false};
    const char* reason{nullptr};
};

/// Computes the default DeviceLocal VRAM cap for DirectBuffers given effective VRAM bytes.
/// - <= 4.5 GiB (e.g. 4 GB GTX 1050 Ti / GTX 1650): 1280 MiB (prevents premature PCIe spillover
///   of hot world geometry when Texture Quality is lowered, while bounding DirectBuffers below
///   WDDM's ~3.4 GiB budget so 4 GB high-texture scenes still spill safely before OOM).
/// - <= 6.5 GiB (e.g. 6 GB GTX 1660 SUPER): 1792 MiB.
/// - > 6.5 GiB: unlimited (`UINT64_MAX`).
[[nodiscard]] constexpr u64 ComputeDefaultVramCapBytes(bool is_low_vram,
                                                       u64 eff_vram_bytes) noexcept {
    constexpr u64 kLowVram45GiB = (4ULL << 30) + (512ULL << 20);
    constexpr u64 kMidVram65GiB = (6ULL << 30) + (512ULL << 20);
    if (is_low_vram || (eff_vram_bytes > 0ULL && eff_vram_bytes <= kLowVram45GiB)) {
        return 1280ULL << 20;
    }
    if (eff_vram_bytes > 0ULL && eff_vram_bytes <= kMidVram65GiB) {
        return 1792ULL << 20;
    }
    return UINT64_MAX;
}

/// Evaluates whether a new DirectBuffers allocation should spill to `HostUncached` system RAM.
/// Hot immutable world geometry (`usage_type == 1`: `DirectImmutableBuf` FLVER VB/IB/materials)
/// keeps fast DeviceLocal VRAM up to 80% of live OS VRAM budget (matching TextureCache pressure),
/// whereas transient/default/dynamic buffers (`usage_type != 1`) spill earlier at 72% budget.
[[nodiscard]] constexpr SpilloverDecision EvaluateSpillover(u64 cap_bytes,
                                                            u64 live_device_local,
                                                            u64 alloc_size, u8 usage_type,
                                                            u64 vram_usage,
                                                            u64 vram_budget) noexcept {
    if (cap_bytes == UINT64_MAX) {
        return {};
    }
    const bool over_cap = (cap_bytes == 0ULL) || (live_device_local + alloc_size > cap_bytes);
    if (over_cap) {
        return {true, "cap"};
    }
    const bool is_immutable_geom = (usage_type == 1u);
    const u64 pct = is_immutable_geom ? 80ULL : 72ULL;
    if (vram_budget > 0ULL && (vram_usage + alloc_size) * 100ULL >= vram_budget * pct) {
        return {true, is_immutable_geom ? "80%-budget" : "72%-budget"};
    }
    return {};
}

void SetActiveCaches(BufferCache* buf_cache, TextureCache* tex_cache) noexcept;
[[nodiscard]] bool HasPendingEvents() noexcept;
void DrainEvents(std::vector<Event>& out);

/// V6.1/V6.2/V7.1: Registers the transient GX resource cache (`cueHeap`, up to 512 MiB CPU->GPU
/// staging ring) so DirectCopyBuffers and BufferCache::ObtainBuffer stream host RAM directly
/// without creating a 512 MiB VRAM mirror or arming mprotect(PROT_READ) page traps on cueHeap.
void RegisterTransientCueHeap(VAddr addr, u64 byte_size) noexcept;
void GetTransientCueHeapBounds(VAddr& out_base, VAddr& out_end) noexcept;
[[nodiscard]] bool IsTransientCueHeap(VAddr addr, u64 byte_size) noexcept;
[[nodiscard]] bool OverlapsTransientCueHeap(VAddr addr, u64 byte_size) noexcept;
/// N2.5: Registers auxiliary transient CPU command/constant rings (`dcbRingBuffer`, `ccbRingBuffer`,
/// `CGGlobalRing` DCB/CCB & Yebis2 `g_GlobalCueHeap`) so inline command-buffer constants and
/// Yebis2 transient quad VBs/CBs stream directly into `stream_buffer` without allocating 64 MiB
/// `BufferCache` VRAM chunks, arming `mprotect` traps, or registering false `NatBuf` misses.
void RegisterTransientCpuRing(VAddr addr, u64 byte_size) noexcept;
[[nodiscard]] bool IsTransientAuxCpuRing(VAddr addr, u64 byte_size) noexcept;
[[nodiscard]] bool IsTransientCpuRingAddress(VAddr addr) noexcept;
void NoteTransientCueHeapGpuWrite(VAddr addr, u64 byte_size) noexcept;
[[nodiscard]] bool IsCueHeapEverGpuModified() noexcept;
void NoteTransientCueHeapAlloc(VAddr addr, u64 byte_size) noexcept;
void NoteTransientCueHeapFree(VAddr addr, u64 byte_size) noexcept;
/// V7.1: O(1) lock-free bounding of unbounded (0xFFFFFFFF) read-only V# descriptors inside cueHeap
/// to the end of their live CGGpuFreeListAllocatorGnm allocation block.
[[nodiscard]] u64 ClampTransientCueReadSize(VAddr addr, u64 requested_size) noexcept;
/// N1.3: O(1) lock-free recovery of the enclosing live `> 64 KiB` (`<= 4 MiB`) `MapDynamicBuffer_B`
/// `isDynamicRing` block `[out_block_base, out_block_base + out_block_size)` inside `cueHeap` so all
/// `NO_OVERWRITE` sub-draws share one single `stream_buffer` upload instead of re-copying 3..4 MiB.
[[nodiscard]] bool LookupTransientCueBlock(VAddr addr, u64 size, VAddr& out_block_base,
                                           u32& out_block_size) noexcept;
/// N2.4: Lock-free 64 KiB-granule write generation directory over cueHeap so 4/8-byte EoP /
/// WRITE_DATA status labels never falsely invalidate non-overlapping 4 MiB MapDynamicBuffer_B
/// dynamic vertex buffer uploads in g_tls_cue_memo.
void NoteTransientCueWrite(VAddr addr, u64 byte_size) noexcept;
[[nodiscard]] u64 ComputeTransientCueStamp(VAddr addr, u64 byte_size) noexcept;
namespace detail {
inline constexpr u64 kMaxCueHeapBytes = 512ULL << 20;
inline constexpr u32 kCueGranuleShift = 16u;
inline constexpr size_t kMaxCueGranules = static_cast<size_t>(kMaxCueHeapBytes >> kCueGranuleShift);
extern std::array<std::atomic<u32>, kMaxCueGranules> g_cue_granule_gen;
} // namespace detail
/// Point 9 (P9.4): Inline zero-acquire `cueHeap` granule stamp for hot CB rings after
/// `sceGnmSubmitCommandBuffers` has already synchronized CPU 1 writes.
[[gnu::always_inline]] inline u64 ComputeTransientCueStampFast(VAddr addr, u64 byte_size,
                                                               VAddr cue_base,
                                                               VAddr cue_end) noexcept {
    const VAddr max_end =
        (cue_end < cue_base + detail::kMaxCueHeapBytes) ? cue_end : (cue_base + detail::kMaxCueHeapBytes);
    if (byte_size == 0u || addr < cue_base || addr >= max_end || (max_end - addr) < byte_size)
        [[unlikely]] {
        return 0u;
    }
    const u64 rel_start = addr - cue_base;
    const size_t first_g = static_cast<size_t>(rel_start >> detail::kCueGranuleShift);
    const size_t last_g = static_cast<size_t>((rel_start + byte_size - 1ULL) >> detail::kCueGranuleShift);
    if (first_g == last_g) [[likely]] {
        return 1ULL + detail::g_cue_granule_gen[first_g].load(std::memory_order_relaxed);
    }
    u64 sum = 1ULL;
    for (size_t g = first_g; g <= last_g; ++g) {
        sum += detail::g_cue_granule_gen[g].load(std::memory_order_relaxed);
    }
    return sum;
}

/// N1.1 / N1.2 / N1.2c: Global 16 GiB lock-free NativeAllocDirectory ([0x1000000000, 0x1400000000)),
/// lossless 4-byte-granule NativeOwnedBitmap (0 collisions, 0 evictions, O(1) interior-offset hit),
/// and 262,144-slot Murmur3-avalanched ExactBufferTable tracking every live GXGnmBuffer (exact
/// requestedSize, allocSize, and native VkBuffer ownership) so unbounded 0xFFFFFFFF V# descriptors
/// clamp to the exact byte size of their GXGnmBuffer (zero 4 KiB neighbor overshoot) and Stage A /
/// DrawPrep workers skip ConstRing guest-RAM memcpy for 100% of native-owned buffers.
void NoteNativeGpuBlockAlloc(VAddr addr, u64 byte_size) noexcept;
void NoteNativeGpuBlockFree(VAddr addr, u64 byte_size) noexcept;
void MarkNativeOwnedRange(VAddr addr, u64 byte_size) noexcept;
void ClearNativeOwnedRange(VAddr addr, u64 byte_size) noexcept;
[[nodiscard]] bool IsNativeOwnedAddress(VAddr addr) noexcept;
[[nodiscard]] bool OverlapsNativeOwnedRange(VAddr addr, u64 byte_size) noexcept;
void MarkCpuImmutableRange(VAddr addr, u64 byte_size) noexcept;
void ClearCpuImmutableRange(VAddr addr, u64 byte_size) noexcept;
[[nodiscard]] bool IsCpuReadableImmutableRange(VAddr addr, u64 byte_size) noexcept;
[[nodiscard]] u64 CpuImmutableGen() noexcept;
void NoteExactNativeBuffer(VAddr addr, u32 req_size, u32 alloc_size, bool is_native_owned) noexcept;
void SetExactNativeBufferOwned(VAddr addr, bool is_native_owned) noexcept;
[[nodiscard]] bool IsExactNativeOwnedBuffer(VAddr addr) noexcept;
[[nodiscard]] VAddr LookupExactBufferEnd(VAddr addr) noexcept;
[[nodiscard]] u64 ClampNativeGpuReadSize(VAddr addr, u64 requested_size,
                                         bool for_write = false) noexcept;
[[nodiscard]] u64 ExactBufferTopologyGen() noexcept;

/// Phase 4.1: Value-returned lock-free buffer binding resolved for multi-threaded workers.
struct MtResolvedBuffer {
    VkBuffer handle{VK_NULL_HANDLE};
    VkBuffer vram_handle{VK_NULL_HANDLE};
    u64 offset{0};
    u64 vram_offset{0};
    u64 clamped_size{0};
    bool is_static_immutable{false};
    bool is_gpu_written{false};
    bool is_uav_or_ext_gpu{false};
    bool is_direct_vram{false};

    [[nodiscard]] explicit operator bool() const noexcept {
        return handle != VK_NULL_HANDLE;
    }
};

/// Phase 4.1: Heap-allocated per-worker 2-way MRU cache for lock-free DirectBuffers resolution
/// (+0 B static PT_TLS). Value-copies buffer handles and sizes so workers never touch `Entry*`
/// outside `Manager::entries_rw_mutex`.
struct MtReadMru {
    static constexpr size_t kSlots = 2048;

    struct Slot {
        VAddr base_addr{0};
        u64 raw_size{0};
        u64 alloc_size{0};
        VkBuffer vk_handle{VK_NULL_HANDLE};
        VkBuffer vram_handle{VK_NULL_HANDLE};
        u64 base_offset{0};
        u64 gen{0};
        bool is_static_immutable{false};
        bool is_gpu_written{false};
        bool is_uav_or_ext_gpu{false};
        bool is_direct_vram{false};
    };

    std::array<Slot, kSlots> slots{};

    [[nodiscard]] static constexpr size_t Hash(VAddr addr) noexcept {
        return static_cast<size_t>(((addr >> 6) ^ (addr >> 15) ^ (addr >> 23)) & (kSlots - 1));
    }

    void Clear() noexcept {
        slots.fill(Slot{});
    }
};

class Manager {
public:
    Manager(const Vulkan::Instance& instance, Vulkan::Scheduler& scheduler,
            Vulkan::Runtime& runtime);
    ~Manager();

    Manager(const Manager&) = delete;
    Manager& operator=(const Manager&) = delete;

    [[nodiscard]] bool NeedsProcessEvents(bool is_rendering) const noexcept {
        return HasPendingEvents() || (!is_rendering && !deferred_events.empty());
    }
    [[nodiscard]] bool HasPendingWritebacks() const noexcept {
        return !dirty_writeback_bases.empty();
    }
    [[nodiscard]] u64 EraseGeneration() const noexcept {
        return erase_generation;
    }

    /// Stage B: drains pending RegisterImmutable / RegisterNative / RetireRange events in exact
    /// stream order without breaking active RenderPasses, and reclaims retired buffers whose GPU
    /// tick has completed.
    void ProcessEvents(Core::MemoryManager* memory);

    /// N1.1 / N1.2 (~2 ns fast path): resolves a read-only [addr, addr + inout_size) binding
    /// inside a live native VkBuffer (or its active zero-break stream_buffer version), clamping
    /// oversized/0xFFFFFFFF V# sizes to the exact end of that GXGnmBuffer.
    [[nodiscard]] std::pair<const Buffer*, u64> TryResolveReadClamped(
        VAddr addr, u64& inout_size, bool* out_static_immutable = nullptr) noexcept;
    [[nodiscard]] std::pair<const Buffer*, u64> TryResolveRead(VAddr addr, u64 size) noexcept {
        return TryResolveReadClamped(addr, size);
    }

    /// L1-resident (16 KiB, 256 sets x 2 ways, 1 cache line per set) value-copied fast read
    /// cache for Stage B / UnifiedPipe read-only non-UAV native VkBuffers. Eliminates the 512 KiB
    /// `mru` + `Entry*` + `Buffer*` pointer-chase chain (~3 L2/L3 misses per CB bind).
    [[gnu::always_inline]] [[nodiscard]] bool TryResolveFastReadInline(
        VAddr addr, u64& inout_size, VkBuffer& out_handle, u64& out_offset) const noexcept {
        if (inout_size == 0u || addr >= kMaxGuestVa) [[unlikely]] {
            return false;
        }
        const size_t base_idx = FastReadSetHash(addr) << 1;
        const FastReadSlot* const pair = &fast_read_slots[base_idx];
        const u32 sgen = fast_static_gen;
        const u32 mgen = fast_mut_gen;
        for (u32 way = 0; way < 2u; ++way) {
            const FastReadSlot& slot = pair[way];
            const u32 g = slot.gen;
            if ((g == sgen || g == mgen) && addr >= slot.base_addr) {
                const u64 sub_off = addr - slot.base_addr;
                if (sub_off < slot.alloc_size) [[likely]] {
                    const u64 rem = static_cast<u64>(slot.alloc_size) - sub_off;
                    if (inout_size > rem) {
                        const u64 raw_rem = (slot.raw_size > sub_off)
                                                ? (static_cast<u64>(slot.raw_size) - sub_off)
                                                : rem;
                        inout_size = (raw_rem < rem) ? raw_rem : rem;
                    }
                    out_handle = slot.vk_handle;
                    out_offset = static_cast<u64>(slot.base_offset) + sub_off;
                    return true;
                }
            }
        }
        return false;
    }

    /// Phase 4.1/4.2: Thread-safe lock-free read-only resolution for `GXWorker:1..5` and Stage B.
    /// Hits `worker_mru` in O(1) without locking (`is_static_immutable` FLVER VB/IBs validate
    /// against `atomic_map_erase_gen`; mutable buffers validate against `atomic_override_gen`).
    /// Cold misses fall back to `std::shared_lock{entries_rw_mutex}`. Accumulates stats into
    /// caller-owned non-atomic worker counters (`out_hits` / `out_misses`) to avoid cross-CCD
    /// cache-line ping-pong.
    [[nodiscard]] MtResolvedBuffer TryResolveReadMt(VAddr addr, u64 requested_size,
                                                    MtReadMru& worker_mru,
                                                    u64* out_hits = nullptr,
                                                    u64* out_misses = nullptr) const noexcept;

    /// Phase 4.2: Thread-safe read-only copy of CPU mirror bytes (`cpu_shadow` or untouched
    /// initial guest RAM) into caller buffer `dst` under `entries_rw_mutex` shared reader lock.
    [[nodiscard]] bool TryCopyCpuMirrorMt(VAddr addr, void* dst, u64 size) const noexcept;

    /// Phase 5.2b: Thread-safe Stage-A lookup of settled `Entry::cpu_shadow` base pointers
    /// (backed by GPU-tick-retired `retired_shadows` quarantine so cached Stage-A MRU hits read
    /// settled static `DEFAULT` FLVER buffers in ~1.5 ns with 0 locks and 0 `memcpy`).
    [[nodiscard]] u64 ShadowDirEraseGen() const noexcept {
        return shadow_dir_erase_gen.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool TryLookupCpuShadowStageA(VAddr addr, u64 size, VAddr& out_base,
                                                u64& out_raw_size, const u8*& out_mirror_base,
                                                u64& out_erase_gen) const noexcept;

    /// N2.5: O(1) lookup of a valid CPU-side mirror pointer (`cpu_shadow` or untouched
    /// initial-data guest RAM) for `[addr, addr + size)` when scanning index buffers of dynamic
    /// `cueHeap` vertex draws; returns `nullptr` if the buffer was GPU-written without a shadow.
    [[nodiscard]] const u8* TryGetCpuMirrorPtr(VAddr addr, u64 size) noexcept;

    /// N1.2 / N1.3: Resolves a non-stream GPU write [addr, addr + size) directly into a native
    /// VkBuffer (flushing any active stream override first and arming WAR barrier tracking when
    /// `track_access` is true). If a write partially crosses buffer boundaries, retires the entry
    /// and returns {nullptr, 0}.
    [[nodiscard]] std::pair<const Buffer*, u64> TryResolveWrite(
        VAddr addr, u64 size, bool full_overwrite = false, bool track_access = true,
        const TextureCache* tex_cache = nullptr);

    /// N1.2b: Renames full-buffer CPU-source `DirectCopyBuffers` updates (`FlushBufferUpdates_A/B`)
    /// of native `DEFAULT` `GXGnmBuffer`s directly into `stream_buffer` without calling
    /// `EndRendering()` or `BufferCache::ObtainBuffer`, coalescing the final deduplicated writeback
    /// into the persistent native `VkBuffer` once per command submission (`Flush()` / `OnSubmit()`).
    /// Sets `out_handled[idx] = 1` for each handled region (supports arbitrary batch sizes).
    void StageNativeCpuCopyBatch(std::span<const NativeCopyRegion> regions,
                                 std::span<u8> out_handled,
                                 BufferCache& buf_cache,
                                 TextureCache& tex_cache,
                                 Core::MemoryManager* memory);

    /// N1.2b: Writes the latest deduplicated `stream_buffer` version of each dirty native buffer
    /// back into its persistent `DEVICE_LOCAL` `VkBuffer` once per submission outside RenderPasses.
    void FlushPendingWritebacks();

    /// Stage B: resolves a static immutable/initial-data FLVER VB or IB strictly into its settled
    /// permanent `DEVICE_LOCAL` `VkBuffer` (`eTransferSrc` + `eShaderDeviceAddress`). Returns
    /// `PendingWriteback` if `stream_override_buf` / `dirty_writeback` has not yet been flushed.
    [[nodiscard]] StaticDeviceBufResult TryResolveStaticDeviceBuffer(
        VAddr addr, u64 size, StaticDeviceBufInfo& out) const noexcept;

    /// Stage B: checks whether [addr, addr + size) overlaps any live Stage B native VkBuffer entry.
    [[nodiscard]] bool OverlapsLiveEntry(VAddr addr, u64 size) const noexcept;

    /// Stage B: invalidates any native VkBuffer overlapping an external/UAV GPU write.
    void OnGpuWrite(VAddr addr, u64 size) noexcept;

    static constexpr u64 kMaxGuestVa = 1ULL << 40; // 1 TiB (40-bit PS4 VA space, matches BbMem::AddressBits = 40)
    static constexpr u32 kPageShift64K = 16u;
    static constexpr size_t kBitmapWords =
        static_cast<size_t>((kMaxGuestVa >> kPageShift64K) / 64ULL); // 262144 u64s = 2 MiB

private:

    struct Entry {
        u32 resource_id{0};
        u32 bind_flags{0};
        u8 usage_type{1};
        bool dirty_writeback{false};
        bool needs_zero_init{false};
        bool has_cpu_shadow{false};
        bool zero_known{false};
        bool gpu_written_without_shadow{false};
        bool noted_ext_gpu_mod{false};
        u64 raw_size{0};
        u64 alloc_size{0};
        u64 verified_no_tex_gen{0};
        const Buffer* stream_override_buf{nullptr};
        u64 stream_override_off{0};
        std::unique_ptr<u8[]> cpu_shadow{};
        std::unique_ptr<Buffer> buffer;
    };

    struct alignas(32) FastReadSlot {
        VAddr base_addr{0};
        VkBuffer vk_handle{VK_NULL_HANDLE};
        u32 base_offset{0};
        u32 alloc_size{0};
        u32 raw_size{0};
        u32 gen{0};
    };
    static_assert(sizeof(FastReadSlot) == 32);
    static constexpr size_t kFastReadSets = 256;
    static constexpr size_t kFastReadSlots = kFastReadSets * 2;

    [[nodiscard]] static constexpr size_t FastReadSetHash(VAddr addr) noexcept {
        return static_cast<size_t>(((addr >> 6) ^ (addr >> 14) ^ (addr >> 22)) &
                                   (kFastReadSets - 1));
    }

    void BumpFastMutGen() noexcept {
        fast_mut_gen += 2u;
        if (fast_mut_gen == 0u) [[unlikely]] {
            fast_read_slots.fill(FastReadSlot{});
            fast_mut_gen = 2u;
        }
    }

    void BumpFastAllGen() noexcept {
        fast_static_gen += 2u;
        fast_mut_gen += 2u;
        if (fast_static_gen <= 1u || fast_mut_gen == 0u) [[unlikely]] {
            fast_read_slots.fill(FastReadSlot{});
            fast_static_gen = 1u;
            fast_mut_gen = 2u;
        }
    }

    void InsertFastRead(VAddr query_addr, VAddr base_addr, const Entry& e, const Buffer* active_buf,
                        u64 active_off) noexcept {
        if (!active_buf || active_buf->uav_written || (e.buffer && e.buffer->uav_written) ||
            e.gpu_written_without_shadow) {
            return;
        }
        const VkBuffer handle = active_buf->Handle();
        if (handle == VK_NULL_HANDLE || active_off > 0xFFFFFFFFULL ||
            e.alloc_size == 0ULL || e.alloc_size > 0xFFFFFFFFULL || e.raw_size > 0xFFFFFFFFULL ||
            active_off + e.alloc_size > active_buf->SizeBytes()) {
            return;
        }
        const bool is_static = (e.usage_type == 1u && !e.stream_override_buf &&
                                !e.needs_zero_init && !e.dirty_writeback && !e.noted_ext_gpu_mod &&
                                !e.gpu_written_without_shadow && !e.zero_known);
        const u32 g = is_static ? fast_static_gen : fast_mut_gen;
        const size_t base_idx = FastReadSetHash(query_addr) << 1;
        FastReadSlot& s0 = fast_read_slots[base_idx];
        FastReadSlot& s1 = fast_read_slots[base_idx + 1u];
        if (s0.base_addr != base_addr || (s0.gen != fast_static_gen && s0.gen != fast_mut_gen)) {
            s1 = s0;
        }
        s0 = FastReadSlot{
            .base_addr = base_addr,
            .vk_handle = handle,
            .base_offset = static_cast<u32>(active_off),
            .alloc_size = static_cast<u32>(e.alloc_size),
            .raw_size = static_cast<u32>(e.raw_size),
            .gen = g,
        };
    }

    struct MruSlot {
        VAddr base_addr{0};
        u64 alloc_size{0};
        u64 erase_gen{0};
        Entry* entry{nullptr};
    };

    [[nodiscard]] static constexpr size_t MruHash(VAddr addr) noexcept {
        return static_cast<size_t>(((addr >> 6) ^ (addr >> 15) ^ (addr >> 23)) & (kMruSlots - 1));
    }
    void InsertMru(VAddr query_addr, VAddr base_addr, u64 alloc_size, Entry* entry) noexcept {
        const size_t h0 = MruHash(query_addr);
        const size_t h1 = (h0 + 1u) & (kMruSlots - 1);
        if (mru[h0].base_addr != base_addr || mru[h0].erase_gen != map_erase_generation) {
            mru[h1] = mru[h0];
        }
        mru[h0] = MruSlot{base_addr, alloc_size, map_erase_generation, entry};
    }

    void SetBitmapRange(VAddr start, VAddr end) noexcept;
    void RebuildBitmapAroundErase(VAddr erased_start, VAddr erased_end) noexcept;
    [[nodiscard]] bool AnyBitmap64k(VAddr addr, u64 size) const noexcept;
    void RetireOverlapping(VAddr addr, u64 size, bool clear_global_owned = true);
    void ReclaimCompleted() noexcept;
    [[nodiscard]] std::unique_ptr<Buffer> CreateManagedBuffer(
        VAddr addr, u64 vk_alloc_size, u8 usage_type, std::string_view debug_name,
        u64& batch_vram_usage, u64 batch_vram_budget);
    void ClearMruFor(const Buffer* buf) noexcept;
    void UpdateMruEntry(VAddr base_addr, u64 alloc_size, const Buffer* buf,
                        u64 base_offset) noexcept;
    void PublishShadowDirEntry(VAddr base_addr, u64 raw_size, u64 alloc_size,
                               const u8* shadow_ptr) noexcept;
    void UnpublishShadowDirEntry(VAddr base_addr, std::unique_ptr<u8[]>&& shadow_buf,
                                 u64 retire_tick) noexcept;

    struct SettledShadowInfo {
        u64 raw_size{0};
        u64 alloc_size{0};
        const u8* ptr{nullptr};
    };

    const Vulkan::Instance& instance;
    Vulkan::Scheduler& scheduler;
    Vulkan::Runtime& runtime;

    static constexpr size_t kMruSlots = 16384;
    static constexpr u64 kSharedZeroBytes = 1ULL << 20; // 1 MiB shared zero-filled VkBuffer
    std::unique_ptr<Buffer> zero_buffer;
    std::map<VAddr, Entry> entries_by_base;
    std::vector<VAddr> dirty_writeback_bases;
    std::vector<Event> deferred_events;
    std::deque<std::pair<u64, std::unique_ptr<Buffer>>> retired;
    std::deque<std::pair<u64, std::unique_ptr<u8[]>>> retired_shadows;
    mutable std::shared_mutex shadow_dir_mutex;
    std::map<VAddr, SettledShadowInfo> shadow_dir;
    std::atomic<u64> shadow_dir_erase_gen{1};
    std::vector<u64> bitmap_64k;
    std::vector<MruSlot> mru;
    alignas(64) std::array<FastReadSlot, kFastReadSlots> fast_read_slots{};
    u32 fast_static_gen{1};
    u32 fast_mut_gen{2};
    u64 erase_generation{1};
    u64 map_erase_generation{1};
    u32 mru_hand{0};
    mutable std::shared_mutex entries_rw_mutex;
    bool mt_lock_enabled{false};
    u64 device_local_cap_bytes{UINT64_MAX};
    u64 live_device_local_bytes{0};
    bool logged_low_vram_spillover{false};
    std::atomic<u64> atomic_map_erase_gen{1};
    std::atomic<u64> atomic_override_gen{1};
    std::atomic<u32> atomic_live_count{0};
};

} // namespace DirectBuffers
} // namespace VideoCore

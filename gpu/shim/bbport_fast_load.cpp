// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// bb_vulkan: Fast Location & Respawn Loading Subsystem (BB_FAST_LOAD)
// File: gpu/shim/bbport_fast_load.cpp
// ============================================================================
#include "bbport_fast_load.h"

#include "bb_env.h"
#include "bb_world_state.h"
#include "bbport_crash_blackbox.h"
#include "bbport_frame_rate.h"
#include "bbport_guest_code_hooks.h"
#include "bbport_settings.h"
#include "common/types.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <new>
#include <sys/mman.h>
#include <unistd.h>

extern "C" {
int runtime_memory_is_mapped(std::uintptr_t address, std::uint64_t size);
void runtime_memory_prepare_cpu_write(std::uintptr_t address, std::uint64_t size);
void runtime_memory_note_cpu_write(std::uintptr_t address, std::uint64_t size);
}

namespace BbFastLoad {
namespace {

constexpr std::uint64_t kHostZlibBridgeMagic = 0x42425A4C42524447ull; // "BBZLBRDG"
constexpr std::uint64_t kBurstActiveWindowNs = 250'000'000ull;        // 250 ms post-inflate hold
constexpr std::uint64_t kMaxLoadingScreenDraws = 160ull;              // 3D gameplay is 450..1500+
constexpr std::uint64_t kMaxNowLoadingDraws = 320ull;                 // sanity guard while MenuMan NowLoading is active
constexpr std::uint64_t kMaxBootBurstDurationNs = 10'000'000'000ull;  // hard 10s safety cap for cold-boot 500 Hz burst

// Zero thread_local variables (strictly preserves PT_TLS <= 73.00 KiB ceiling).
std::atomic<unsigned char*> g_image_base{nullptr};
std::atomic<std::uint64_t> g_image_size{0};
std::atomic<bool> g_tips_timer_site_verified{false};
std::atomic<std::uint64_t> g_last_inflate_ns{0};
std::atomic<std::uint64_t> g_inflated_bytes{0};
std::atomic<std::uint64_t> g_inflate_calls{0};
std::atomic<bool> g_loading_burst_active{false};
std::atomic<bool> g_title_menu_reached{false};
std::atomic<std::uint64_t> g_boot_start_ns{0};
// Live loading-screen cadence controls read directly by guest stubs in sub_15934d0 / sub_1565450.
std::atomic<std::int32_t> g_map_parts_budget{MapParts::kInPlay};
std::atomic<float> g_area_wait_floor{AreaWait::kInPlay};
static_assert(sizeof(g_map_parts_budget) == 4 && decltype(g_map_parts_budget)::is_always_lock_free);
static_assert(sizeof(g_area_wait_floor) == 4 && decltype(g_area_wait_floor)::is_always_lock_free);

bool EncodeRel32(std::uint64_t from_end, std::uint64_t to, std::uint8_t* out) noexcept {
    const std::int64_t d = static_cast<std::int64_t>(to) - static_cast<std::int64_t>(from_end);
    if (d < -(1ll << 31) || d >= (1ll << 31)) {
        return false;
    }
    const auto v = static_cast<std::int32_t>(d);
    std::memcpy(out, &v, 4u);
    return true;
}

void PS4_SYSV_ABI HostZlibBridgeFree(void* opaque, void* address) noexcept {
    (void)opaque;
    if (!address) {
        return;
    }
    auto* bridge = static_cast<HostZlibBridgeState*>(address);
    if (bridge->magic == kHostZlibBridgeMagic) {
        if (bridge->host_strm.total_out >= 65536u) {
            BbCrashBlackBox::RecordEventFmt("DCX", "inflated %lu KiB -> %lu KiB",
                                            static_cast<unsigned long>(bridge->host_strm.total_in >> 10),
                                            static_cast<unsigned long>(bridge->host_strm.total_out >> 10));
        }
        bridge->magic = 0;
        ::inflateEnd(&bridge->host_strm);
        delete bridge;
    }
}

int PS4_SYSV_ABI HostInflateInit2_(GuestZStream* strm, int window_bits, const char* version,
                                   int stream_size) noexcept {
    if (!strm || !version || version[0] != '1' ||
        stream_size != static_cast<int>(sizeof(GuestZStream))) {
        return Z_VERSION_ERROR;
    }
    strm->msg = nullptr;
    auto* bridge = new (std::nothrow) HostZlibBridgeState{};
    if (!bridge) {
        return Z_MEM_ERROR;
    }
    bridge->magic = kHostZlibBridgeMagic;
    bridge->saved_guest_zfree = strm->zfree;
    bridge->window_bits = window_bits;
    bridge->fake_window_must_be_zero = 0;
    bridge->host_strm.zalloc = Z_NULL;
    bridge->host_strm.zfree = Z_NULL;
    bridge->host_strm.opaque = Z_NULL;
    bridge->host_strm.next_in = Z_NULL;
    bridge->host_strm.avail_in = 0;

    const int rc = inflateInit2(&bridge->host_strm, window_bits);
    if (rc != Z_OK) {
        bridge->magic = 0;
        delete bridge;
        strm->state = nullptr;
        return rc;
    }

    strm->state = bridge;
    strm->zfree = reinterpret_cast<void*>(&HostZlibBridgeFree);
    strm->total_in = 0;
    strm->total_out = 0;
    strm->data_type = 0;
    strm->adler = static_cast<std::uint64_t>(bridge->host_strm.adler);
    return Z_OK;
}

int PS4_SYSV_ABI HostInflateInit_(GuestZStream* strm, const char* version,
                                  int stream_size) noexcept {
    return HostInflateInit2_(strm, 15, version, stream_size);
}

int PS4_SYSV_ABI HostInflateReset(GuestZStream* strm) noexcept {
    if (!strm || !strm->state) {
        return Z_STREAM_ERROR;
    }
    auto* bridge = static_cast<HostZlibBridgeState*>(strm->state);
    if (bridge->magic != kHostZlibBridgeMagic) {
        return Z_STREAM_ERROR;
    }
    const int rc = ::inflateReset(&bridge->host_strm);
    if (rc == Z_OK) {
        strm->total_in = 0;
        strm->total_out = 0;
        strm->msg = nullptr;
        strm->data_type = 0;
        strm->adler = static_cast<std::uint64_t>(bridge->host_strm.adler);
    }
    return rc;
}

int PS4_SYSV_ABI HostInflateReset2(GuestZStream* strm, int window_bits) noexcept {
    if (!strm || !strm->state) {
        return Z_STREAM_ERROR;
    }
    auto* bridge = static_cast<HostZlibBridgeState*>(strm->state);
    if (bridge->magic != kHostZlibBridgeMagic) {
        return Z_STREAM_ERROR;
    }
    const int rc = ::inflateReset2(&bridge->host_strm, window_bits);
    if (rc == Z_OK) {
        bridge->window_bits = window_bits;
        strm->total_in = 0;
        strm->total_out = 0;
        strm->msg = nullptr;
        strm->data_type = 0;
        strm->adler = static_cast<std::uint64_t>(bridge->host_strm.adler);
    }
    return rc;
}

int PS4_SYSV_ABI HostInflate(GuestZStream* strm, int flush) noexcept {
    if (!strm || !strm->state) {
        return Z_STREAM_ERROR;
    }
    auto* bridge = static_cast<HostZlibBridgeState*>(strm->state);
    if (bridge->magic != kHostZlibBridgeMagic) {
        return Z_STREAM_ERROR;
    }

    const std::uint8_t* const in_before = strm->next_in;
    std::uint8_t* const out_before = strm->next_out;
    const std::uint32_t avail_in_before = strm->avail_in;
    const std::uint32_t avail_out_before = strm->avail_out;

    if (out_before && avail_out_before > 0) {
        runtime_memory_prepare_cpu_write(reinterpret_cast<std::uintptr_t>(out_before),
                                         avail_out_before);
    }

    bridge->host_strm.next_in = const_cast<Bytef*>(reinterpret_cast<const Bytef*>(in_before));
    bridge->host_strm.avail_in = avail_in_before;
    bridge->host_strm.next_out = reinterpret_cast<Bytef*>(out_before);
    bridge->host_strm.avail_out = avail_out_before;

    const int rc = ::inflate(&bridge->host_strm, flush);

    const std::uint64_t consumed = avail_in_before - bridge->host_strm.avail_in;
    const std::uint64_t produced = avail_out_before - bridge->host_strm.avail_out;

    strm->next_in = reinterpret_cast<const std::uint8_t*>(bridge->host_strm.next_in);
    strm->avail_in = bridge->host_strm.avail_in;
    strm->total_in += consumed;
    strm->next_out = reinterpret_cast<std::uint8_t*>(bridge->host_strm.next_out);
    strm->avail_out = bridge->host_strm.avail_out;
    strm->total_out += produced;
    strm->msg = nullptr; // Never store a 64-bit host .rodata pointer into guest z_stream
    strm->data_type = bridge->host_strm.data_type;
    strm->adler = static_cast<std::uint64_t>(bridge->host_strm.adler);

    if (out_before && produced > 0) {
        runtime_memory_note_cpu_write(reinterpret_cast<std::uintptr_t>(out_before), produced);
        g_inflated_bytes.fetch_add(produced, std::memory_order_relaxed);
        const std::uint64_t call_idx = g_inflate_calls.fetch_add(1, std::memory_order_relaxed);
        if ((call_idx & 7ull) == 0ull || rc == Z_STREAM_END) {
            g_last_inflate_ns.store(BbFrameRate::NowMonotonicNs(), std::memory_order_relaxed);
        }
    }
    return rc;
}

int PS4_SYSV_ABI HostInflateEnd(GuestZStream* strm) noexcept {
    if (!strm || !strm->state) {
        return Z_STREAM_ERROR;
    }
    auto* bridge = static_cast<HostZlibBridgeState*>(strm->state);
    if (bridge->magic != kHostZlibBridgeMagic) {
        return Z_STREAM_ERROR;
    }
    strm->zfree = bridge->saved_guest_zfree;
    strm->state = nullptr;
    strm->msg = nullptr;
    bridge->magic = 0;
    const int rc = ::inflateEnd(&bridge->host_strm);
    delete bridge;
    return rc;
}

std::uint8_t* MapStubPageNear(const std::uint8_t* image, std::size_t alloc_bytes) {
    const long gran = std::max<long>(::sysconf(_SC_PAGESIZE), 65536L);
    const auto base = reinterpret_cast<std::int64_t>(image);
    constexpr std::int64_t kReach = 0x7000'0000ll;
    for (std::int64_t step = 1; step * (32ll << 20) < kReach; ++step) {
        for (const std::int64_t sign : {-1ll, 1ll}) {
            const std::int64_t at = (base + sign * step * (32ll << 20)) & ~std::int64_t(gran - 1);
            if (at <= 0) {
                continue;
            }
            void* p = ::mmap(reinterpret_cast<void*>(at), alloc_bytes,
                             PROT_READ | PROT_WRITE | PROT_EXEC,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
            if (p != MAP_FAILED) {
                return static_cast<std::uint8_t*>(p);
            }
        }
    }
    return nullptr;
}

bool WriteVerifiedBytes(std::uint8_t* addr, const std::uint8_t* bytes, std::size_t len,
                        std::size_t page) {
    const auto begin = reinterpret_cast<std::uintptr_t>(addr) & ~(page - 1u);
    const auto end = (reinterpret_cast<std::uintptr_t>(addr) + len + page - 1u) & ~(page - 1u);
    if (::mprotect(reinterpret_cast<void*>(begin), end - begin,
                   PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
        return false;
    }
    if (len > 1) {
        std::memcpy(addr + 1, bytes + 1, len - 1);
    }
    __atomic_store_n(addr, bytes[0], __ATOMIC_SEQ_CST);
    ::mprotect(reinterpret_cast<void*>(begin), end - begin, Core::GuestCodeProtection());
    return true;
}

} // namespace

bool Enabled() noexcept {
    static const bool enabled = [] {
        return !bb_env_off("BB_FAST_LOAD");
    }();
    return enabled;
}

void PatchImage(unsigned char* image, std::uint64_t size) {
    g_image_size.store(size, std::memory_order_relaxed);
    g_image_base.store(image, std::memory_order_release);
    if (!Enabled()) {
        std::printf("[bb_vulkan] Fast Load: disabled (BB_FAST_LOAD=0)\n");
        return;
    }

    struct DetourSpec {
        std::uint64_t vma;
        std::array<std::uint8_t, 8> prologue;
        void* host_fn;
    };

    const DetourSpec specs[] = {
        // Copy #1: embedded zlib 1.2.7 (Scaleform .gfx, PNG, DLZlibReader)
        {Vma::Z127_InflateReset,
         {0xb8, 0xfe, 0xff, 0xff, 0xff, 0x48, 0x85, 0xff},
         reinterpret_cast<void*>(&HostInflateReset)},
        {Vma::Z127_InflateReset2,
         {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56},
         reinterpret_cast<void*>(&HostInflateReset2)},
        {Vma::Z127_InflateInit2_,
         {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56},
         reinterpret_cast<void*>(&HostInflateInit2_)},
        {Vma::Z127_InflateInit_,
         {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56},
         reinterpret_cast<void*>(&HostInflateInit_)},
        {Vma::Z127_Inflate,
         {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56},
         reinterpret_cast<void*>(&HostInflate)},
        {Vma::Z127_InflateEnd,
         {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x48, 0x89},
         reinterpret_cast<void*>(&HostInflateEnd)},

        // Copy #2: embedded zlib 1.2.3 (.dcx DCP\0DFLT & DCP\0EDGE archives)
        {Vma::Z123_InflateReset,
         {0xb8, 0xfe, 0xff, 0xff, 0xff, 0x48, 0x85, 0xff},
         reinterpret_cast<void*>(&HostInflateReset)},
        {Vma::Z123_InflateInit2_,
         {0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x41},
         reinterpret_cast<void*>(&HostInflateInit2_)},
        {Vma::Z123_InflateInit_,
         {0x89, 0xd0, 0x48, 0x89, 0xf1, 0xbe, 0x0f, 0x00},
         reinterpret_cast<void*>(&HostInflateInit_)},
        {Vma::Z123_Inflate,
         {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56},
         reinterpret_cast<void*>(&HostInflate)},
        {Vma::Z123_InflateEnd,
         {0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x48, 0x89},
         reinterpret_cast<void*>(&HostInflateEnd)},
    };

    const std::size_t page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    const std::size_t stub_alloc = std::max<std::size_t>(page, 4096u);
    std::uint8_t* stubs = MapStubPageNear(image, stub_alloc);
    if (!stubs) {
        std::fprintf(stderr, "[bb_vulkan] Fast Load: MapStubPageNear failed\n");
        return;
    }

    std::size_t installed = 0;
    constexpr std::size_t kSlotSize = 16;
    for (const auto& sp : specs) {
        if (sp.vma + sp.prologue.size() > size) {
            continue;
        }
        std::uint8_t* guest_fn = image + sp.vma;
        if (std::memcmp(guest_fn, sp.prologue.data(), sp.prologue.size()) != 0) {
            continue;
        }

        std::uint8_t* stub = stubs + installed * kSlotSize;
        stub[0] = 0xff;
        stub[1] = 0x25;
        stub[2] = 0x00;
        stub[3] = 0x00;
        stub[4] = 0x00;
        stub[5] = 0x00;
        const std::uint64_t target = reinterpret_cast<std::uint64_t>(sp.host_fn);
        std::memcpy(stub + 6, &target, 8);
        stub[14] = 0xcc;
        stub[15] = 0xcc;

        const std::int64_t rel =
            reinterpret_cast<std::int64_t>(stub) - reinterpret_cast<std::int64_t>(guest_fn + 5);
        if (rel < -(1ll << 31) || rel >= (1ll << 31)) {
            continue;
        }
        std::uint8_t jmp[5];
        jmp[0] = 0xe9;
        const auto rel32 = static_cast<std::int32_t>(rel);
        std::memcpy(jmp + 1, &rel32, 4);
        if (WriteVerifiedBytes(guest_fn, jmp, sizeof(jmp), page)) {
            ++installed;
        }
    }

    // Loading speedup #1: sub_15934d0 map-block part walk (20/frame in play -> all in 1 frame on load screens).
    bool loading_parts_ok = false;
    std::uint8_t* extra_stub = stubs + ((installed * kSlotSize + 15u) & ~std::size_t(15u));
    if (!bb_env_off("BB_FAST_LOAD_PARTS")) {
        static constexpr std::array<std::uint8_t, 6> kBudgetBytes = {
            0x41, 0xbe, 0x14, 0x00, 0x00, 0x00, // mov r14d, 20
        };
        static constexpr std::array<std::uint8_t, 17> kBudgetOnBytes = {
            0x44, 0x39, 0xe0, 0x0f, 0x83, 0x57, 0x03, 0x00, 0x00,
            0x41, 0xbe, 0x14, 0x00, 0x00, 0x00, 0xeb, 0x35,
        };
        static constexpr std::array<std::uint8_t, 6> kBudgetNop = {
            0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00,
        };
        if (Vma::MapParts_BudgetOn + kBudgetOnBytes.size() <= size &&
            std::memcmp(image + Vma::MapParts_Budget, kBudgetBytes.data(), kBudgetBytes.size()) == 0 &&
            std::memcmp(image + Vma::MapParts_BudgetOn, kBudgetOnBytes.data(), kBudgetOnBytes.size()) == 0) {
            constexpr std::size_t kPartsStubLen = 18u;
            const auto stub_at = reinterpret_cast<std::uint64_t>(extra_stub);
            const auto budget_ptr =
                static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&g_map_parts_budget));
            extra_stub[0] = 0x49;
            extra_stub[1] = 0xbe; // movabs r14, &g_map_parts_budget
            std::memcpy(extra_stub + 2, &budget_ptr, 8u);
            extra_stub[10] = 0x45;
            extra_stub[11] = 0x8b;
            extra_stub[12] = 0x36; // mov r14d, [r14]
            extra_stub[13] = 0xe9; // jmp MapParts_BudgetOn
            std::uint8_t jmp[6] = {0xe9, 0, 0, 0, 0, 0x90};
            if (EncodeRel32(stub_at + kPartsStubLen,
                            reinterpret_cast<std::uint64_t>(image + Vma::MapParts_BudgetOn),
                            extra_stub + 14) &&
                EncodeRel32(reinterpret_cast<std::uint64_t>(image + Vma::MapParts_Budget) + 5u,
                            stub_at, jmp + 1)) {
                const bool a = WriteVerifiedBytes(image + Vma::MapParts_Again, kBudgetNop.data(),
                                                  kBudgetNop.size(), page);
                const bool b = WriteVerifiedBytes(image + Vma::MapParts_Budget, jmp, sizeof(jmp), page);
                if (a && b) {
                    loading_parts_ok = true;
                    extra_stub += 32u;
                }
            }
        }
    }

    // Loading speedup #2: sub_1565450 inter-area 100 ms wait (3 frames @ 1/30 s floor on load screens).
    bool loading_wait_ok = false;
    if (!bb_env_off("BB_FAST_LOAD_WAIT")) {
        static constexpr std::array<std::uint8_t, 9> kWaitReadBytes = {
            0xc4, 0xc1, 0x7a, 0x10, 0x8e, 0x28, 0x2b, 0x00, 0x00, // vmovss xmm1, [r14+0x2b28]
        };
        static constexpr std::array<std::uint8_t, 29> kWaitOnBytes = {
            0xc5, 0xf2, 0x5c, 0xc0, 0xc5, 0xf0, 0x57, 0xc9, 0xc5, 0xf8, 0x2e, 0xc1, 0x41, 0x0f, 0x97,
            0xc7, 0xc5, 0xfa, 0x5f, 0xc1, 0xc4, 0xc1, 0x7a, 0x11, 0x86, 0x28, 0x2b, 0x00, 0x00,
        };
        if (Vma::AreaWait_ReadOn + kWaitOnBytes.size() <= size &&
            std::memcmp(image + Vma::AreaWait_Read, kWaitReadBytes.data(), kWaitReadBytes.size()) == 0 &&
            std::memcmp(image + Vma::AreaWait_ReadOn, kWaitOnBytes.data(), kWaitOnBytes.size()) == 0) {
            constexpr std::size_t kWaitStubLen = 32u;
            const auto stub_at = reinterpret_cast<std::uint64_t>(extra_stub);
            const auto floor_ptr =
                static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(&g_area_wait_floor));
            extra_stub[0] = 0x48;
            extra_stub[1] = 0xb8; // movabs rax, &g_area_wait_floor
            std::memcpy(extra_stub + 2, &floor_ptr, 8u);
            static constexpr std::uint8_t kMaxFloor[] = {
                0xc5, 0xfa, 0x10, 0x08, // vmovss xmm1, [rax]
                0xc5, 0xfa, 0x5f, 0xc1, // vmaxss xmm0, xmm0, xmm1
            };
            std::memcpy(extra_stub + 10, kMaxFloor, sizeof(kMaxFloor));
            std::memcpy(extra_stub + 18, kWaitReadBytes.data(), kWaitReadBytes.size());
            extra_stub[27] = 0xe9; // jmp AreaWait_ReadOn
            std::uint8_t jmp[9] = {0xe9, 0, 0, 0, 0, 0x90, 0x90, 0x90, 0x90};
            if (EncodeRel32(stub_at + kWaitStubLen,
                            reinterpret_cast<std::uint64_t>(image + Vma::AreaWait_ReadOn),
                            extra_stub + 28) &&
                EncodeRel32(reinterpret_cast<std::uint64_t>(image + Vma::AreaWait_Read) + 5u,
                            stub_at, jmp + 1)) {
                if (WriteVerifiedBytes(image + Vma::AreaWait_Read, jmp, sizeof(jmp), page)) {
                    loading_wait_ok = true;
                    extra_stub += 48u;
                }
            }
        }
    }
    ::mprotect(stubs, stub_alloc, PROT_READ | PROT_EXEC);

    // Upgrade DcxDfltDecompressor streaming chunk size from 16 KiB (0x4000) to 64 KiB (0x10000).
    bool chunk_64k = false;
    static constexpr std::array<std::uint8_t, 10> kExpectedDcxChunk = {
        0xb8, 0x00, 0x40, 0x00, 0x00, // mov eax, 0x4000
        0xb9, 0x00, 0x00, 0x01, 0x00, // mov ecx, 0x10000
    };
    if (Vma::DcxDflt_ChunkImm + kExpectedDcxChunk.size() <= size &&
        std::memcmp(image + Vma::DcxDflt_ChunkImm, kExpectedDcxChunk.data(),
                    kExpectedDcxChunk.size()) == 0) {
        static constexpr std::array<std::uint8_t, 5> kPatchedMov64k = {
            0xb8, 0x00, 0x00, 0x01, 0x00, // mov eax, 0x10000
        };
        chunk_64k = WriteVerifiedBytes(image + Vma::DcxDflt_ChunkImm, kPatchedMov64k.data(),
                                       kPatchedMov64k.size(), page);
    }

    // Verify StageFlow's 12.0s artificial item-tips reading timer site (0x01938b62):
    //   74 0a                   je  +10 (skip 12.0f -> 0.0f on Load Game)
    //   c5 fa 10 05 5c f5 fe 02 vmovss xmm0, [rip+0x2fef55c]  # 0x049280c8 = 12.0f
    static constexpr std::array<std::uint8_t, 10> kExpectedTipsTimerJe = {
        0x74, 0x0a, 0xc5, 0xfa, 0x10, 0x05, 0x5c, 0xf5, 0xfe, 0x02,
    };
    if (Vma::StageFlow_TipsTimerJe + kExpectedTipsTimerJe.size() <= size &&
        std::memcmp(image + Vma::StageFlow_TipsTimerJe, kExpectedTipsTimerJe.data(),
                    kExpectedTipsTimerJe.size()) == 0) {
        g_tips_timer_site_verified.store(true, std::memory_order_release);
        SyncLoadingTipsTimer(BbSettings::Get().loading_tips_timer.load(std::memory_order_relaxed));
    }

    // Fast Boot #1: Auto-enter Play Online at 0x01b39030 when BB_ONLINE=1 and network-choice skip
    // is enabled (symmetric 1-call counterpart to Skip Online/Offline Choice -> 0x01b49eb0 / 0x0533be80).
    bool auto_online_applied = false;
    const char* env_online = bb_env("BB_ONLINE");
    const char* env_skip_net = bb_env("BB_SKIP_NETWORK_CHOICE");
    const bool want_auto_online =
        (env_online && env_online[0] == '1' && env_online[1] == '\0') &&
        !(env_skip_net && env_skip_net[0] == '0' && env_skip_net[1] == '\0');
    static constexpr std::array<std::uint8_t, 13> kExpectedOnlineChoicePrologue = {
        0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53,
    };
    static constexpr std::array<std::uint8_t, 46> kAutoOnlineStub = {
        0x55, 0x48, 0x89, 0xe5, 0x53, 0x48, 0x83, 0xec, 0x18, 0x48, 0x89, 0xfb,
        0x48, 0x8d, 0x05, 0x3d, 0x2e, 0x80, 0x03, // lea rax, [rip+0x3802e3d] -> 0x533be80 (Play Online vt)
        0x48, 0x89, 0x04, 0x24,                   // mov [rsp], rax
        0x48, 0x89, 0x74, 0x24, 0x08,             // mov [rsp+8], rsi (title_ctx)
        0x48, 0x89, 0xe6,                         // mov rsi, rsp
        0xe8, 0x5c, 0x0e, 0x01, 0x00,             // call 0x1b49eb0 (Play Online functor)
        0x48, 0x89, 0xd8, 0x48, 0x83, 0xc4, 0x18, 0x5b, 0x5d, 0xc3,
    };
    if (want_auto_online && Vma::Title_OnlineChoiceFn + kAutoOnlineStub.size() <= size &&
        std::memcmp(image + Vma::Title_OnlineChoiceFn, kExpectedOnlineChoicePrologue.data(),
                    kExpectedOnlineChoicePrologue.size()) == 0) {
        auto_online_applied = WriteVerifiedBytes(image + Vma::Title_OnlineChoiceFn,
                                                 kAutoOnlineStub.data(), kAutoOnlineStub.size(), page);
    }

    // Fast Boot #2: Bypass Bloodborne's artificial 1.0s minimum display DelayMenuStep per online
    // login status banner ("Checking network status...", "Acquiring server info...", "Logging in...").
    bool online_delay_bypassed = false;
    static constexpr std::array<std::uint8_t, 6> kExpectedMinDelayJae = {
        0x0f, 0x83, 0xbd, 0x00, 0x00, 0x00, // jae 0x1c364a2
    };
    static constexpr std::array<std::uint8_t, 6> kPatchedMinDelayJmp = {
        0xe9, 0xbe, 0x00, 0x00, 0x00, 0x90, // jmp 0x1c364a2; nop
    };
    static constexpr std::array<std::uint8_t, 6> kExpectedBannerHoldJb = {
        0x0f, 0x82, 0xff, 0x00, 0x00, 0x00, // jb 0x1c366d7
    };
    static constexpr std::array<std::uint8_t, 6> kPatchedBannerHoldNop = {
        0x90, 0x90, 0x90, 0x90, 0x90, 0x90,
    };
    if (Vma::OnlineLogin_MinDelayJae + kExpectedMinDelayJae.size() <= size &&
        Vma::OnlineLogin_BannerHoldJb + kExpectedBannerHoldJb.size() <= size &&
        std::memcmp(image + Vma::OnlineLogin_MinDelayJae, kExpectedMinDelayJae.data(),
                    kExpectedMinDelayJae.size()) == 0 &&
        std::memcmp(image + Vma::OnlineLogin_BannerHoldJb, kExpectedBannerHoldJb.data(),
                    kExpectedBannerHoldJb.size()) == 0) {
        const bool a = WriteVerifiedBytes(image + Vma::OnlineLogin_MinDelayJae,
                                          kPatchedMinDelayJmp.data(), kPatchedMinDelayJmp.size(), page);
        const bool b = WriteVerifiedBytes(image + Vma::OnlineLogin_BannerHoldJb,
                                          kPatchedBannerHoldNop.data(), kPatchedBannerHoldNop.size(), page);
        online_delay_bypassed = a && b;
    }

    // Fast Boot #3: When Skip Intro zeroed Logo_Fromsoft (0x04999138), patch ONLY the 4 logo-gate
    // call sites inside LogoSequenceBuilder (0x01bb5060) to `xor eax, eax; nop; nop; nop` so
    // TitleStep State 1 never opens empty `menu/.gfx` files or runs dummy logo fade steps, while
    // leaving shared helper 0x01ae9a90 untouched for TitleScreen (0x01bb58c9) and System menus.
    bool logo_gates_skipped = false;
    const bool skip_intro_active =
        (Vma::LogoStr_Fromsoft + sizeof(std::uint32_t) <= size) &&
        (*reinterpret_cast<const std::uint32_t*>(image + Vma::LogoStr_Fromsoft) == 0u);
    struct LogoCallSite {
        std::uint64_t vma;
        std::array<std::uint8_t, 5> expected;
    };
    static constexpr std::array<LogoCallSite, 4> kLogoCallSites = {{
        {Vma::LogoCall_TgsEsrb, {0xe8, 0xea, 0x49, 0xf3, 0xff}},
        {Vma::LogoCall_Sce, {0xe8, 0x96, 0x49, 0xf3, 0xff}},
        {Vma::LogoCall_Jstudio, {0xe8, 0x4b, 0x49, 0xf3, 0xff}},
        {Vma::LogoCall_Fromsoft, {0xe8, 0x00, 0x49, 0xf3, 0xff}},
    }};
    static constexpr std::array<std::uint8_t, 5> kXorEaxNop3 = {
        0x31, 0xc0, 0x90, 0x90, 0x90, // xor eax, eax; nop; nop; nop
    };
    if (skip_intro_active) {
        bool all_match = true;
        for (const auto& site : kLogoCallSites) {
            if (site.vma + site.expected.size() > size ||
                std::memcmp(image + site.vma, site.expected.data(), site.expected.size()) != 0) {
                all_match = false;
                break;
            }
        }
        if (all_match) {
            bool ok = true;
            for (const auto& site : kLogoCallSites) {
                ok = WriteVerifiedBytes(image + site.vma, kXorEaxNop3.data(), kXorEaxNop3.size(),
                                        page) &&
                     ok;
            }
            logo_gates_skipped = ok;
        }
    }

    // Periodic main-thread hitch fix (M8-2): lower synchronous ENFL recording zlib level '9' -> '1'
    // (`0x0493a783`: "algorithm=deflate;level=9\0"), eliminating ~23 ms spikes every ~50s.
    bool deflate_level_1 = false;
    static constexpr char kExpectedDeflateStr[] = "algorithm=deflate;level=9";
    if (!bb_env_off("BB_DEFLATE_LEVEL_1") &&
        Vma::DeflateLevelStr + sizeof(kExpectedDeflateStr) <= size &&
        std::memcmp(image + Vma::DeflateLevelStr, kExpectedDeflateStr,
                    sizeof(kExpectedDeflateStr)) == 0) {
        const std::uint8_t level_one = static_cast<std::uint8_t>('1');
        std::uint8_t* target = image + Vma::DeflateLevelStr + 24u; // 0x0493a79b
        const auto begin = reinterpret_cast<std::uintptr_t>(target) & ~(page - 1u);
        const auto end = (reinterpret_cast<std::uintptr_t>(target) + 1u + page - 1u) & ~(page - 1u);
        if (::mprotect(reinterpret_cast<void*>(begin), end - begin, PROT_READ | PROT_WRITE) == 0) {
            __atomic_store_n(target, level_one, __ATOMIC_SEQ_CST);
            ::mprotect(reinterpret_cast<void*>(begin), end - begin, PROT_READ);
            deflate_level_1 = true;
        }
    }

    // Streaming decompression throughput fix (M8-3): keep all 3 Core.Res.PostProcessor threads
    // running in-world (`0x014281a8`: `mov dword ptr [rbx+0xe50], 0` -> `2`).
    bool postproc_3_ingame = false;
    static constexpr std::array<std::uint8_t, 10> kExpectedPostProcZero = {
        0xc7, 0x83, 0x50, 0x0e, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    if (!bb_env_off("BB_INGAME_POSTPROC") &&
        Vma::InGamePostProcessors + kExpectedPostProcZero.size() <= size &&
        std::memcmp(image + Vma::InGamePostProcessors, kExpectedPostProcZero.data(),
                    kExpectedPostProcZero.size()) == 0) {
        const std::uint8_t two = 2u;
        postproc_3_ingame = WriteVerifiedBytes(image + Vma::InGamePostProcessors + 6u, &two, 1u, page);
    }

    // D4 (M6-7): 16-bit RGBA16F velocity map (`0x1c` -> `0x0a` at `0x022c3e04`).
    bool velomap_16f = false;
    static constexpr std::array<std::uint8_t, 4> kExpectedVelomapFmt = {0x1c, 0x00, 0x00, 0x00};
    if (!bb_env_off("BB_VELOMAP_16F") &&
        Vma::VelomapFormatImm + kExpectedVelomapFmt.size() <= size &&
        std::memcmp(image + Vma::VelomapFormatImm, kExpectedVelomapFmt.data(),
                    kExpectedVelomapFmt.size()) == 0) {
        const std::uint8_t rgba16f = 0x0au;
        velomap_16f = WriteVerifiedBytes(image + Vma::VelomapFormatImm, &rgba16f, 1u, page);
    }

    // D4 (M6-7): Full-res WaterWaveTarget over full-res depth `+0x150` (`0x022c4f5a`).
    bool water_wave_full = false;
    static constexpr std::array<std::uint8_t, 11> kExpectedWaterWave = {
        0xd1, 0xee, 0xd1, 0xea, 0x4d, 0x8b, 0x85, 0x20, 0x25, 0x00, 0x00,
    };
    static constexpr std::array<std::uint8_t, 11> kPatchWaterWave = {
        0x66, 0x90, 0x66, 0x90, 0x4d, 0x8b, 0x85, 0x50, 0x01, 0x00, 0x00,
    };
    if (!bb_env_off("BB_WATER_WAVE_FULL") &&
        Vma::WaterWaveTargetPatch + kExpectedWaterWave.size() <= size &&
        std::memcmp(image + Vma::WaterWaveTargetPatch, kExpectedWaterWave.data(),
                    kExpectedWaterWave.size()) == 0) {
        water_wave_full = WriteVerifiedBytes(image + Vma::WaterWaveTargetPatch,
                                             kPatchWaterWave.data(), kPatchWaterWave.size(), page);
    }

    // D4 (M6-7): Require both width and height to match before reusing DefRenderTarget/DefDepthStencil.
    bool scene_both_sides = false;
    static constexpr std::array<std::uint8_t, 2> kExpectedColBoth = {0x74, 0x36};
    static constexpr std::array<std::uint8_t, 2> kPatchColBoth = {0x75, 0x11};
    static constexpr std::array<std::uint8_t, 2> kExpectedDepBoth = {0x74, 0x33};
    static constexpr std::array<std::uint8_t, 2> kPatchDepBoth = {0x75, 0x12};
    if (!bb_env_off("BB_SCENE_BOTH_SIDES") &&
        Vma::SceneBothSidesColor + 2u <= size && Vma::SceneBothSidesDepth + 2u <= size &&
        std::memcmp(image + Vma::SceneBothSidesColor, kExpectedColBoth.data(), 2u) == 0 &&
        std::memcmp(image + Vma::SceneBothSidesDepth, kExpectedDepBoth.data(), 2u) == 0) {
        const bool ok_col =
            WriteVerifiedBytes(image + Vma::SceneBothSidesColor, kPatchColBoth.data(), 2u, page);
        const bool ok_dep =
            WriteVerifiedBytes(image + Vma::SceneBothSidesDepth, kPatchDepBoth.data(), 2u, page);
        scene_both_sides = ok_col && ok_dep;
    }

    g_boot_start_ns.store(BbFrameRate::NowMonotonicNs(), std::memory_order_relaxed);
    g_title_menu_reached.store(false, std::memory_order_release);

    std::printf("[bb_vulkan] Fast Load: host SIMD zlib %s (%zu/11 hooks, libz %s), DcxDflt 64 KiB "
                "chunk %s, 500 Hz loading+boot pacer ON, load-parts=%s, area-wait=%s, "
                "12s tips timer %s, auto-online %s, login 1s delays %s, logo gates %s, "
                "deflate-lvl1 %s, postproc3 %s, velomap16f %s, waterwave-full %s, "
                "scene-both-sides %s\n",
                installed == 11 ? "ON" : "PARTIAL", installed, ::zlibVersion(),
                chunk_64k ? "ON" : "OFF",
                loading_parts_ok ? "ALL/frame" : "20/frame",
                loading_wait_ok ? "3-frame" : "100ms",
                g_tips_timer_site_verified.load(std::memory_order_relaxed)
                    ? (BbSettings::Get().loading_tips_timer.load(std::memory_order_relaxed)
                           ? "KEPT (menu=On)"
                           : "BYPASSED (menu=Off)")
                    : "UNAVAILABLE",
                auto_online_applied ? "ON" : "OFF",
                online_delay_bypassed ? "BYPASSED" : "UNCHANGED",
                logo_gates_skipped ? "SKIPPED" : "UNCHANGED",
                deflate_level_1 ? "ON" : "OFF",
                postproc_3_ingame ? "ON" : "OFF",
                velomap_16f ? "ON" : "OFF",
                water_wave_full ? "ON" : "OFF",
                scene_both_sides ? "ON" : "OFF");
}

void NotifyTitleMenuReached() noexcept {
    if (!g_title_menu_reached.exchange(true, std::memory_order_acq_rel)) {
        const std::uint64_t t0 = g_boot_start_ns.load(std::memory_order_relaxed);
        const std::uint64_t now = BbFrameRate::NowMonotonicNs();
        const double dur_s = (t0 != 0 && now >= t0) ? double(now - t0) * 1e-9 : 0.0;
        std::printf("[bb_vulkan] Fast Boot: Title Menu interactive (+%.2f s from guest boot)\n",
                    dur_s);
        std::fflush(stdout);
    }
}

void SyncLoadingTipsTimer(bool keep_tips_timer) noexcept {
    if (!g_tips_timer_site_verified.load(std::memory_order_acquire)) {
        return;
    }
    unsigned char* base = g_image_base.load(std::memory_order_acquire);
    if (!base) {
        return;
    }
    const std::size_t page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    const std::uint8_t opcode = keep_tips_timer ? 0x74u : 0xebu; // je (12s) vs jmp (0s)
    WriteVerifiedBytes(base + Vma::StageFlow_TipsTimerJe, &opcode, 1, page);
}

bool UpdateFrameAndCheckBurst(std::uint64_t now_ns, std::uint64_t frame_draws) noexcept {
    if (!Enabled()) {
        return false;
    }

    // 1. Exact engine ground-truth: read Bloodborne's MenuMan NowLoading state (+0x804) and
    //    NowLoadingOpenFlag (ImageBase + 0x0556286b).
    //    IMPORTANT: MenuManPtr lives in eboot.bin's ELF .bss (ALWAYS mapped in [base, base+size)),
    //    NOT in runtime_memory's direct/flexible vmas[] table — so check offset < g_image_size
    //    instead of runtime_memory_is_mapped() on the .bss pointer itself!
    bool engine_now_loading = false;
    bool have_menu_man = false;
    std::uint32_t observed_state = 0;
    float observed_timer_before = 0.0f;
    float observed_timer_after = 0.0f;
    const unsigned char* base = g_image_base.load(std::memory_order_acquire);
    const std::uint64_t img_size = g_image_size.load(std::memory_order_relaxed);
    // M6-8: SprjRemo cutscene guard (`0x05540058` -> `+8` -> `+0x168 & 1 || +0xf8 != 0`):
    // never activate 500 Hz loading burst, unlimited map parts, or 3-frame wait during a cutscene.
    constexpr std::uint64_t kSprjRemoPtrOff = 0x05540058ull;
    if (base && kSprjRemoPtrOff + sizeof(std::uint64_t) <= img_size) {
        const std::uint64_t remo =
            *reinterpret_cast<const std::uint64_t*>(base + kSprjRemoPtrOff);
        if (remo >= 0x10000ull &&
            runtime_memory_is_mapped(static_cast<std::uintptr_t>(remo + 8u), sizeof(std::uint64_t))) {
            const std::uint64_t inner = *reinterpret_cast<const std::uint64_t*>(remo + 8u);
            if (inner >= 0x10000ull &&
                runtime_memory_is_mapped(static_cast<std::uintptr_t>(inner + 0xf8u), 0x74u)) {
                const std::uint8_t playing = *reinterpret_cast<const std::uint8_t*>(inner + 0x168u);
                const std::uint32_t state = *reinterpret_cast<const std::uint32_t*>(inner + 0xf8u);
                if ((playing & 1u) != 0u || state != 0u) {
                    g_map_parts_budget.store(MapParts::kInPlay, std::memory_order_relaxed);
                    g_area_wait_floor.store(AreaWait::kInPlay, std::memory_order_relaxed);
                    g_loading_burst_active.store(false, std::memory_order_relaxed);
                    return false;
                }
            }
        }
    }
    bool in_game_helper = false;
    if (base && Vma::NowLoadingHelperPtr + sizeof(std::uint64_t) <= img_size) {
        std::uintptr_t helper = 0u;
        if (BbGuestMem::SafeReadPtr(reinterpret_cast<std::uintptr_t>(base) + Vma::NowLoadingHelperPtr,
                                    helper, reinterpret_cast<std::uintptr_t>(base),
                                    static_cast<std::size_t>(img_size))) {
            std::uint8_t f50 = 0u;
            std::uint8_t f51 = 0u;
            if (BbGuestMem::SafeReadAt(helper, 0x50u, f50, reinterpret_cast<std::uintptr_t>(base),
                                       static_cast<std::size_t>(img_size)) &&
                BbGuestMem::SafeReadAt(helper, 0x51u, f51, reinterpret_cast<std::uintptr_t>(base),
                                       static_cast<std::size_t>(img_size))) {
                in_game_helper = (f50 != 0u || f51 != 0u);
            }
        }
    }
    if (base && Vma::MenuManPtr + sizeof(std::uint64_t) <= img_size) {
        const std::uint8_t open_flag = *(base + Vma::NowLoadingOpenFlag);
        const std::uint64_t menu_man =
            *reinterpret_cast<const std::uint64_t*>(base + Vma::MenuManPtr);
        if (menu_man >= 0x10000ull &&
            BbGuestMem::SafeReadAt(static_cast<std::uintptr_t>(menu_man),
                                   static_cast<std::uintptr_t>(Vma::MenuMan_LoadingStateOff),
                                   observed_state, reinterpret_cast<std::uintptr_t>(base),
                                   static_cast<std::size_t>(img_size))) {
            have_menu_man = true;
            if (BbWorldState::IsLoadingScreenActive(true, open_flag, true, observed_state)) {
                engine_now_loading = true;
                const auto timer_addr =
                    static_cast<std::uintptr_t>(menu_man + Vma::MenuMan_MinTimerOff);
                if (BbGuestMem::IsReadableRange(timer_addr, sizeof(float),
                                                reinterpret_cast<std::uintptr_t>(base),
                                                static_cast<std::size_t>(img_size))) {
                    auto* min_timer = reinterpret_cast<float*>(timer_addr);
                    observed_timer_before = *min_timer;
                    if (!BbSettings::Get().loading_tips_timer.load(std::memory_order_relaxed) &&
                        *min_timer > 0.0f) {
                        *min_timer = 0.0f;
                    }
                    observed_timer_after = *min_timer;
                }
            }
        }
    }

    const bool loading_cadence = engine_now_loading && !in_game_helper;
    g_map_parts_budget.store(MapParts::ComputeBudget(loading_cadence, false),
                             std::memory_order_relaxed);
    g_area_wait_floor.store(AreaWait::ComputeFloor(loading_cadence, false),
                            std::memory_order_relaxed);

    // Track exact loading-screen transitions in the log for verification.
    static bool prev_engine_loading = false;
    static std::uint64_t loading_enter_ns = 0;
    static std::uint64_t loading_frames = 0;
    if (engine_now_loading) {
        if (!prev_engine_loading) {
            loading_enter_ns = now_ns;
            loading_frames = 0;
            std::printf("[bb_vulkan] Fast Load: NowLoading ENTER (state=%u, tips_timer=%.2fs -> %.2fs, draws=%llu)\n",
                        observed_state, double(observed_timer_before), double(observed_timer_after),
                        static_cast<unsigned long long>(frame_draws));
        }
        ++loading_frames;
    } else if (prev_engine_loading) {
        const double dur_s =
            (now_ns >= loading_enter_ns) ? double(now_ns - loading_enter_ns) * 1e-9 : 0.0;
        std::printf("[bb_vulkan] Fast Load: NowLoading EXIT (%.2f s, %llu frames, state=%u, draws=%llu)\n",
                    dur_s, static_cast<unsigned long long>(loading_frames), observed_state,
                    static_cast<unsigned long long>(frame_draws));
    }
    prev_engine_loading = engine_now_loading;

    // 2. Cold-boot 500 Hz burst until the first interactive Title Menu binds (capped at 10s &
    //    frame_draws < 160 so 3D gameplay can never trigger it), plus fallback inflate heuristic
    //    before MenuMan exists. Once Title Menu has appeared and MenuMan is mapped, trust
    //    engine_now_loading exclusively so background .dcx streaming during gameplay never fires.
    const std::uint64_t boot_t0 = g_boot_start_ns.load(std::memory_order_relaxed);
    const bool boot_burst =
        !g_title_menu_reached.load(std::memory_order_acquire) &&
        frame_draws < kMaxLoadingScreenDraws &&
        (boot_t0 == 0 || now_ns < boot_t0 || (now_ns - boot_t0) < kMaxBootBurstDurationNs);
    const std::uint64_t last_ns = g_last_inflate_ns.load(std::memory_order_relaxed);
    const bool recent_inflate =
        (last_ns != 0) && (now_ns >= last_ns ? (now_ns - last_ns <= kBurstActiveWindowNs) : true);
    const bool active =
        boot_burst ||
        (have_menu_man
             ? (engine_now_loading && frame_draws < kMaxNowLoadingDraws)
             : (recent_inflate && frame_draws < kMaxLoadingScreenDraws));
    g_loading_burst_active.store(active, std::memory_order_relaxed);
    return active;
}

bool IsLoadingBurstActive() noexcept {
    return g_loading_burst_active.load(std::memory_order_relaxed);
}

std::uint64_t DecompressedBytes() noexcept {
    return g_inflated_bytes.load(std::memory_order_relaxed);
}

} // namespace BbFastLoad

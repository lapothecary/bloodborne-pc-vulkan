// SPDX-License-Identifier: GPL-2.0-or-later
// ============================================================================
// bb_vulkan: Engine Correctness & Polish Fixes
// File: gpu/shim/bbport_engine_fixes.cpp
// ============================================================================
#include "bbport_engine_fixes.h"

#include "bb_env.h"
#include "bb_guest_mem.h"
#include "bbport_guest_code.h"
#include "bbport_guest_code_hooks.h"
#include "bbport_settings.h"
#include "common/types.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <unistd.h>

namespace BbEngineFixes {
namespace {

using BbGuestCode::Emitter;

std::atomic<unsigned char*> g_image_base{nullptr};
std::atomic<std::uint64_t> g_image_size{0ull};

// ---- NavFaces runtime state ----
NavFaces::OutgrownQueue g_nav_outgrown;
std::atomic<bool> g_nav_installed{false};
std::atomic<std::uint64_t> g_nav_kept_total{0ull};

void PS4_SYSV_ABI OnNavFacesGrow(std::uint64_t allocator, NavFaces::Table* table,
                                 std::int32_t elem_bytes) noexcept {
    if (!table || elem_bytes <= 0) {
        return;
    }
    if (g_nav_outgrown.Keep(allocator, *table, static_cast<std::uint32_t>(elem_bytes))) {
        g_nav_kept_total.fetch_add(1ull, std::memory_order_relaxed);
    }
}

void PS4_SYSV_ABI OnNavDataGrow(std::uint64_t allocator, NavFaces::Table* table,
                                std::int32_t /*req_cap*/, std::int32_t elem_bytes) noexcept {
    OnNavFacesGrow(allocator, table, elem_bytes);
}

void ReleaseNavBlock(const NavFaces::Block& b) noexcept {
    if (b.allocator < 0x10000ull || b.data < 0x10000ull || b.bytes == 0u) {
        return;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(g_image_base.load(std::memory_order_relaxed));
    const auto img_sz = static_cast<std::size_t>(g_image_size.load(std::memory_order_relaxed));
    std::uint64_t vtable = 0ull;
    if (!BbGuestMem::SafeRead(static_cast<std::uintptr_t>(b.allocator), vtable, base, img_sz) ||
        vtable < 0x10000ull) {
        return;
    }
    std::uint64_t free_addr = 0ull;
    if (!BbGuestMem::SafeReadAt(static_cast<std::uintptr_t>(vtable), NavFaces::kAllocFreeVtblOff,
                                free_addr, base, img_sz) ||
        free_addr < 0x10000ull) {
        return;
    }
    using GuestFreeFn = void (PS4_SYSV_ABI*)(std::uint64_t allocator, std::uint64_t ptr,
                                             std::int32_t bytes);
    auto fn = reinterpret_cast<GuestFreeFn>(static_cast<std::uintptr_t>(free_addr));
    fn(b.allocator, b.data, static_cast<std::int32_t>(b.bytes));
}

// ---- LightAngles runtime state ----
std::atomic<std::uint32_t> g_light_clamped{0u};
static_assert(sizeof(g_light_clamped) == 4u &&
              decltype(g_light_clamped)::is_always_lock_free);

// ---- DistantChr runtime state ----

std::uint32_t CountOtherPlayers(std::uintptr_t base, std::size_t img_sz) noexcept {
    std::uint32_t n = 0u;
    std::uintptr_t wcm = 0u;
    if (BbGuestMem::SafeReadPtr(base + DistantChr::kWorldChrManVma, wcm, base, img_sz)) {
        std::uintptr_t local_player = 0u;
        std::uint32_t cap = 0u;
        std::uintptr_t entries = 0u;
        if (BbGuestMem::SafeReadPtr(wcm + 0x60u, local_player, base, img_sz) &&
            BbGuestMem::SafeReadAt(wcm, 0x30u, cap, base, img_sz) && cap <= 16u &&
            BbGuestMem::SafeReadPtr(wcm + 0x38u, entries, base, img_sz)) {
            for (std::uint32_t k = 0u; k < cap; ++k) {
                std::uintptr_t ins = 0u;
                std::uint64_t vtbl = 0ull;
                if (BbGuestMem::SafeReadPtr(entries + static_cast<std::uintptr_t>(k) * 0x38u,
                                            ins, base, img_sz) &&
                    ins != local_player &&
                    BbGuestMem::SafeRead(ins, vtbl, base, img_sz) && vtbl != 0ull) {
                    ++n;
                }
            }
        }
    }
    std::uintptr_t sm = 0u;
    if (BbGuestMem::SafeReadPtr(base + DistantChr::kSprjSessionManagerVma, sm, base, img_sz)) {
        std::uint64_t begin = 0ull;
        std::uint64_t end = 0ull;
        if (BbGuestMem::SafeReadAt(sm, 0xf8u, begin, base, img_sz) &&
            BbGuestMem::SafeReadAt(sm, 0x100u, end, base, img_sz) &&
            begin >= 0x10000ull && end >= begin && ((end - begin) % 0x20ull) == 0ull &&
            (end - begin) <= 0x20ull * 16ull) {
            const auto routes = static_cast<std::uint32_t>((end - begin) / 0x20ull);
            if (routes > 1u) {
                n = std::max(n, routes - 1u);
            }
        }
    }
    return n;
}

void TickDistantCharacters() noexcept {
    unsigned char* img = g_image_base.load(std::memory_order_acquire);
    if (!img) {
        return;
    }
    const auto base = reinterpret_cast<std::uintptr_t>(img);
    const auto img_sz = static_cast<std::size_t>(g_image_size.load(std::memory_order_relaxed));

    std::uintptr_t wcm_dbg = 0u;
    if (!BbGuestMem::SafeReadPtr(base + DistantChr::kWorldChrManDbgVma, wcm_dbg, base, img_sz)) {
        return;
    }
    const bool setting =
        BbSettings::Get().distant_characters_smooth.load(std::memory_order_relaxed);

    static std::uint32_t poll_div = 0u;
    static std::uint32_t cached_others = 0u;
    if (setting && (poll_div++ & 15u) == 0u) {
        cached_others = CountOtherPlayers(base, img_sz);
    }

    const std::uintptr_t field_addr = wcm_dbg + static_cast<std::uintptr_t>(DistantChr::kNearestEveryFrameOff);
    std::int32_t current = 0;
    if (!BbGuestMem::SafeRead(field_addr, current, base, img_sz)) {
        return;
    }
    const bool want_every = DistantChr::WantEveryFrame(setting, cached_others);
    const std::int32_t want = DistantChr::ComputeNearestCount(current, want_every);
    if (want == current) {
        return;
    }
    *reinterpret_cast<std::int32_t*>(field_addr) = want;

    static int last_mode = -1;
    const int mode = (want == DistantChr::kEvery) ? 1 : (setting ? 2 : 0);
    if (last_mode != mode) {
        last_mode = mode;
        std::printf("[bb_vulkan] Distant characters: %s\n",
                    mode == 1 ? "Smooth (every frame in solo)"
                              : mode == 2 ? "Default (auto-restored for co-op/multiplayer)"
                                          : "Default (stock every-2nd-frame)");
    }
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
    if (len > 1u) {
        std::memcpy(addr + 1, bytes + 1, len - 1u);
    }
    __atomic_store_n(addr, bytes[0], __ATOMIC_SEQ_CST);
    ::mprotect(reinterpret_cast<void*>(begin), end - begin, Core::GuestCodeProtection());
    return true;
}

bool InstallNavCallHook(unsigned char* image, std::uint64_t image_size,
                        std::uint64_t call_vma, std::uint64_t target_vma,
                        const std::array<std::uint8_t, 5>& expected,
                        const void* host_fn, std::uint8_t*& stub_cur,
                        const std::uint8_t* stub_end, std::size_t page) {
    if (call_vma + expected.size() > image_size) {
        return false;
    }
    std::uint8_t* site = image + call_vma;
    if (std::memcmp(site, expected.data(), expected.size()) != 0) {
        return false;
    }
    Emitter e;
    e.SaveVolatile();
    e.SaveXmm();
    e.CallAbs(host_fn);
    e.RestoreXmm();
    e.RestoreVolatile();
    e.JmpAbs(reinterpret_cast<std::uint64_t>(image) + target_vma);
    if (e.overflow || stub_cur + e.size > stub_end) {
        return false;
    }
    std::uint8_t* stub_addr = stub_cur;
    std::memcpy(stub_addr, e.code.data(), e.size);
    stub_cur += (e.size + 15u) & ~std::size_t(15u);

    std::uint8_t patch[5] = {0xe8, 0, 0, 0, 0};
    if (!LightAngles::EncodeRel32(reinterpret_cast<std::uint64_t>(site) + 5u,
                                  reinterpret_cast<std::uint64_t>(stub_addr), patch + 1u)) {
        return false;
    }
    return WriteVerifiedBytes(site, patch, sizeof(patch), page);
}

} // namespace

void PatchImage(unsigned char* image, std::uint64_t size) {
    g_image_size.store(size, std::memory_order_relaxed);
    g_image_base.store(image, std::memory_order_release);

    if (!image || size < 0x2300000ull) {
        return;
    }

    const std::size_t page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
    const std::size_t stub_alloc = std::max<std::size_t>(page, 8192u);
    std::uint8_t* stubs = MapStubPageNear(image, stub_alloc);
    if (!stubs) {
        std::fprintf(stderr, "[bb_vulkan] EngineFixes: MapStubPageNear failed\n");
        return;
    }
    std::uint8_t* stub_cur = stubs;
    const std::uint8_t* stub_end = stubs + stub_alloc;

    // 1. Area Light Angles Intel/Xeon rsqrtps NaN/Inf clamp (17 sites) + writeback NOP
    int light_sites_ok = 0;
    bool light_wb_ok = false;
    if (!bb_env_off("BB_LIGHT_ANGLES_FIX")) {
        const auto keep_addr = reinterpret_cast<std::uint64_t>(stub_cur);
        std::memcpy(stub_cur, LightAngles::kKeepSignMask, sizeof(LightAngles::kKeepSignMask));
        stub_cur += 16u;

        for (const LightAngles::Site& s : LightAngles::kSites) {
            if (static_cast<std::uint64_t>(s.vma) + LightAngles::kSiteBytes > size ||
                stub_cur + 80u > stub_end) {
                continue;
            }
            std::uint8_t expected[LightAngles::kSiteBytes];
            LightAngles::SiteExpectedBytes(s.xmm, expected);
            std::uint8_t* site_ptr = image + s.vma;
            if (std::memcmp(site_ptr, expected, sizeof(expected)) != 0) {
                continue;
            }
            const auto site_addr = reinterpret_cast<std::uint64_t>(site_ptr);
            const auto stub_addr = reinterpret_cast<std::uint64_t>(stub_cur);
            if (LightAngles::EmitStub(stub_cur, stub_addr, s.xmm, keep_addr,
                                      site_addr + LightAngles::kSiteBytes,
                                      &g_light_clamped) != LightAngles::kStubBytes) {
                continue;
            }
            std::uint8_t jmp[LightAngles::kSiteBytes];
            if (!LightAngles::EmitJump(jmp, site_addr, stub_addr)) {
                continue;
            }
            if (WriteVerifiedBytes(site_ptr, jmp, sizeof(jmp), page)) {
                stub_cur += 80u;
                ++light_sites_ok;
            }
        }

        if (LightAngles::kWritebackVma + LightAngles::kExpectedWriteback.size() <= size &&
            std::memcmp(image + LightAngles::kWritebackVma,
                        LightAngles::kExpectedWriteback.data(),
                        LightAngles::kExpectedWriteback.size()) == 0) {
            light_wb_ok = WriteVerifiedBytes(image + LightAngles::kWritebackVma,
                                             LightAngles::kNopWriteback.data(),
                                             LightAngles::kNopWriteback.size(), page);
        }
    }

    // 2. Havok AI NavMesh changed-faces deferred free (sub_1dca7d0)
    bool nav_ok = false;
    if (!bb_env_off("BB_NAV_FACES_FIX")) {
        const bool c1 = InstallNavCallHook(image, size, NavFaces::kFacesCallVma,
                                           NavFaces::kDoubleFnVma, NavFaces::kExpectedFacesCall,
                                           reinterpret_cast<const void*>(&OnNavFacesGrow),
                                           stub_cur, stub_end, page);
        const bool c2 = InstallNavCallHook(image, size, NavFaces::kDataCallVma,
                                           NavFaces::kReserveFnVma, NavFaces::kExpectedDataCall,
                                           reinterpret_cast<const void*>(&OnNavDataGrow),
                                           stub_cur, stub_end, page);
        nav_ok = c1 && c2;
        g_nav_installed.store(nav_ok, std::memory_order_release);
    }

    ::mprotect(stubs, stub_alloc, PROT_READ | PROT_EXEC);

    const bool dist_want =
        BbSettings::Get().distant_characters_smooth.load(std::memory_order_relaxed);

    std::printf("[bb_vulkan] EngineFixes: nav_faces_uaf=%s, light_angles=%d/%zu (wb=%s), "
                "distant_characters=%s\n",
                nav_ok ? "ON" : (bb_env_off("BB_NAV_FACES_FIX") ? "OFF (env)" : "SKIP"),
                light_sites_ok, std::size(LightAngles::kSites),
                light_wb_ok ? "kept" : "unchanged",
                dist_want ? "Smooth (solo every-frame)" : "Default");
}

void OnFrameBoundary() noexcept {
    if (g_nav_installed.load(std::memory_order_relaxed) && g_nav_outgrown.HasPending()) {
        g_nav_outgrown.LetGo(&ReleaseNavBlock);
    }
    TickDistantCharacters();
}

bool NeedsFrameTick() noexcept {
    return g_image_base.load(std::memory_order_relaxed) != nullptr;
}

} // namespace BbEngineFixes
